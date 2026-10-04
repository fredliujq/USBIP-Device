/* vam_audio.c —— 虚拟麦克风（UAC1）在 VCamBus 虚拟 USB 总线上的实现
 *
 * 与摄像头库（Camera/vcam_camera.c）同构：
 *   1) VcamAttach 提交设备/配置描述符 + 字符串 → 驱动造 PDO，PnP 加载
 *      Windows 自带的 usbaudio.sys（UAC1 在 Win7/10/11 都内置）；
 *   2) 独立 hEvt 句柄 + EvtThread：应答主机的类请求（静音/音量/采样率），
 *      并监听 SET_INTERFACE 判断主机是否开流；
 *   3) 开流后按 1ms 节拍把 PCM 从等时 IN 端点（0x81）推给主机（PUSH 模式），
 *      或用 ISO_PROVIDE 应答驱动的索取（PULL 模式）。
 *
 * 【数据走等时，不是中断】USB 音频的录音数据与视频一样是等时 IN；UAC1 里
 * 的中断端点是可选的 AC 通知端点，这里没有声明。
 */
#include <windows.h>
#include <math.h>
#include <stdio.h>

#include "micdev.h"
#include "vcam_log.h"
#include "../common/vcam_app_api.h"
#include "uac_tables.h"
#include "uac_control.h"
#include "mic_source.h"

#pragma comment(lib, "winmm.lib")   /* timeBeginPeriod：1ms 定时精度 */

/* ---- 等时 IOCTL / 结构：驱动常量，与 Camera/vcam_camera.c 里那份一致。
 * TODO：若再出现第三类等时设备，应把这几个常量上提到 common/vcam_app_api.h，
 *       避免多处重复定义（目前只此两处）。 ---- */
#define IOCTL_MIC_APP_PUSH_ISO     0x00222094UL
#define IOCTL_MIC_GET_ISO_PKT_CAP  0x0022204CUL
#define IOCTL_MIC_APP_ISO_PROVIDE  0x00222098UL

typedef struct _MIC_ISO_PUSH_INPUT {
    ULONG Port; UCHAR EpAddr; UCHAR Reserved[3]; ULONG DataLen; UCHAR Data[1];
} MIC_ISO_PUSH_INPUT;

typedef struct _MIC_ISO_PKT_CAP { ULONG Port; ULONG PacketCap; } MIC_ISO_PKT_CAP;

typedef struct _MIC_ISO_PROVIDE_INPUT {
    ULONG Port; ULONG Seq; ULONG DataLen; UCHAR Data[1];
} MIC_ISO_PROVIDE_INPUT;

typedef struct _MIC_ISO_FETCH_DATA {
    ULONG Port; ULONG Seq; ULONG Capacity;
} MIC_ISO_FETCH_DATA;

#define MIC_MAX_SLOTS 16

typedef struct _MicSlot {
    int              used;
    ULONG            port;
    ULONG            hubType;
    ULONG            rate, ch, bits;
    ULONG            bytesPerMs;
    int              isoMode;
    int              toneHz;
    int              tonePercent;
    volatile LONG    volume;       /* 0..100，100 = 原始音量（VCamMicDevSetVolume） */
    /* PUSH 精确平均速率：44100 等 1ms 字节数不整除（44100*2*2/1000=176.4），
     * 固定送整数部分（176）会少送 0.23% —— 音频变调、播放头落后墙钟，
     * 以音频为时钟的视频帧率跟着少 0.2（实测 bug）。
     *
     * 【基准必须是墙钟，不是节拍计数】原先按"累计节拍 × 每秒字节 / 1000"算应送
     * 量，等于把节拍数当时间基准：waitable timer 的 1ms 有约 0.7% 开销（实测
     * ~993 拍/秒），这个误差会整体带进音频速率 → 每秒少送约 0.9% → 播放头落后
     * 墙钟（实测漂移 ~6ms/秒，90 秒后声音落后半秒）。改为按【真实经过时间
     * （QPC）】算应送总量，节拍快慢不再影响平均速率。
     * streaming 0->1 边沿重置：关流期间不送数据，不重置会把欠账一口气补上。 */
    ULONGLONG        pushTicks;      /* 仅诊断：实际节拍数 */
    ULONGLONG        pushBytes;      /* 已送字节（对账用） */
    LONGLONG         pushStartQpc;   /* 本次开流的墙钟起点 */
    LONGLONG         pushFreq;       /* QPC 频率 */
    int              pushWasStreaming;
    volatile LONG    streaming;
    volatile LONG    quit;
    double           phase;
    HANDLE           hBus;
    HANDLE           hEvt;
    HANDLE           hEvtTh;
    HANDLE           hPush;
    VCAM_MICDEV_STATE_CB cb;
    void            *cbCtx;
    MicSource       *src;        /* 文件音源；NULL = 用库内合成音 */
    VCAM_MICDEV_PCM_FN  pcmFn;      /* 外部 PCM 提供者（音视频同步用）；NULL = 用库内音源 */
    void            *pcmCtx;
    UAC_STATE        uac;
} MicSlot;

static MicSlot  g_Mics[MIC_MAX_SLOTS];
static CRITICAL_SECTION g_cs;
static int      g_csInit = 0;

static void MicLock(void)
{
    if (!g_csInit) { InitializeCriticalSection(&g_cs); g_csInit = 1; }
    EnterCriticalSection(&g_cs);
}
static void MicUnlock(void) { LeaveCriticalSection(&g_cs); }

/* 音源单独一把锁：换文件（VCamMicDevSetFile 会关闭旧源）与推流线程读源
 * 必须互斥，否则可能出现"推流线程正读、另一线程已释放"的悬空指针。
 * 与 g_cs 分开是为了不把 1ms 一次的取数拖进槽位管理的锁竞争。 */
static CRITICAL_SECTION g_srcCs;
static int              g_srcCsInit = 0;
static void MicSrcLock(void)
{
    if (!g_srcCsInit) { InitializeCriticalSection(&g_srcCs); g_srcCsInit = 1; }
    EnterCriticalSection(&g_srcCs);
}
static void MicSrcUnlock(void) { LeaveCriticalSection(&g_srcCs); }

static MicSlot *MicFind(ULONG port)
{
    ULONG i;
    if (port == 0) return NULL;
    for (i = 0; i < MIC_MAX_SLOTS; i++)
        if (g_Mics[i].used && g_Mics[i].port == port) return &g_Mics[i];
    return NULL;
}

/* ---- 字符串描述符条目 ---- */
static void FillString(VCAM_APP_STRING_ENTRY *e, UCHAR index, const WCHAR *text)
{
    size_t n = wcslen(text);
    ULONG  len = (ULONG)(2 + n * 2);
    memset(e, 0, sizeof(*e));
    e->Index  = index;
    e->LangId = 0x0409;
    if (len > VCAM_APP_STR_MAX) len = VCAM_APP_STR_MAX;
    e->DataLen = (USHORT)len;
    e->Data[0] = (UCHAR)len;
    e->Data[1] = 0x03;                 /* STRING */
    memcpy(e->Data + 2, text, len - 2);
}

/* ---- 音量增益：对已生成的 S16 PCM 逐样本缩放（vol=100 原样返回） ---- */
static void ApplyMicVolume(SHORT *samples, ULONG count, LONG vol)
{
    LONG i;
    if (vol >= 100) return;
    if (vol <= 0) {
        memset(samples, 0, (size_t)count * 2);
        return;
    }
    for (i = 0; i < (LONG)count; i++) {
        LONG v = ((LONG)samples[i] * vol) / 100;
        if (v > 32767)  v = 32767;
        if (v < -32768) v = -32768;
        samples[i] = (SHORT)v;
    }
}

/* ---- 生成一包 PCM（16bit，小端，各声道同相） ---- */
static ULONG MicGenPcm(MicSlot *s, UCHAR *dst, ULONG bytes)
{
    const ULONG frameBytes = s->ch * (s->bits / 8UL);
    ULONG frames = bytes / frameBytes;
    ULONG i, c;
    /* 音量只在这一处读：推流线程独占读，VCamMicDevSetVolume 在锁内写 LONG，
     * Windows 上 4 字节对齐读写是原子的，取到旧值/新值都无害。 */
    const LONG vol = s->volume;

    /* 外部 PCM 提供者最优先（音源由摄像头引擎统一解码，与视频同一时间轴）。
     * 返回 0 = 当前没数据 → 回落文件音源 / 合成音。 */
    if (s->pcmFn != NULL) {
        int n = s->pcmFn(s->pcmCtx, dst, (int)bytes);
        if (n > 0) {
            /* 欠载：上层只按真实字节数推进播放头（内容停顿、画面停格等待），
             * 但 ISO 包必须满载 —— 差额补零（静音），下一拍内容自然接上。 */
            if (n < (int)bytes)
                memset(dst + n, 0, bytes - (size_t)n);
            ApplyMicVolume((SHORT *)dst, bytes / 2, vol);
            return bytes;
        }
    }

    /* 文件音源优先：内容已按本设备的采样率/声道重采样好。
     * 源不可用（打不开/解码失败）时回落到下面的合成音。 */
    if (s->src != NULL) {
        int ok = 0;
        MicSrcLock();
        if (s->src != NULL) ok = MicSourceRead(s->src, dst, (int)bytes);
        MicSrcUnlock();
        if (ok) {
            ApplyMicVolume((SHORT *)dst, bytes / 2, vol);
            return bytes;
        }
    }
    double amp = 0.0;
    if (s->toneHz > 0 && s->tonePercent > 0)
        amp = ((double)s->tonePercent / 100.0) * ((double)vol / 100.0) * 32767.0 * 0.5;

    for (i = 0; i < frames; i++) {
        SHORT v = 0;
        if (amp > 0.0) {
            v = (SHORT)(amp * sin(s->phase));
            s->phase += 2.0 * 3.14159265358979323846 * (double)s->toneHz / (double)s->rate;
            if (s->phase > 2.0 * 3.14159265358979323846)
                s->phase -= 2.0 * 3.14159265358979323846;
        }
        for (c = 0; c < s->ch; c++) {
            dst[i * frameBytes + c * 2 + 0] = (UCHAR)(v & 0xFF);
            dst[i * frameBytes + c * 2 + 1] = (UCHAR)((v >> 8) & 0xFF);
        }
    }
    return frames * frameBytes;
}

/* ---- 等时推送 ---- */
static LONG MicPushIso(MicSlot *s, const UCHAR *data, ULONG len)
{
    DWORD ret = 0;
    ULONG cap = (ULONG)(sizeof(MIC_ISO_PUSH_INPUT) + len);
    MIC_ISO_PUSH_INPUT *p = (MIC_ISO_PUSH_INPUT *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (p == NULL) return (LONG)0xC000009A;
    memset(p, 0, sizeof(*p));
    p->Port = s->port; p->EpAddr = UAC_EP_ISO_IN; p->DataLen = len;
    memcpy(p->Data, data, len);
    if (!DeviceIoControl(s->hBus, IOCTL_MIC_APP_PUSH_ISO, p, cap, NULL, 0, &ret, NULL)) {
        LONG e = (LONG)GetLastError();
        HeapFree(GetProcessHeap(), 0, p);
        return e;
    }
    HeapFree(GetProcessHeap(), 0, p);
    return 0;
}

static LONG MicProvideIso(MicSlot *s, ULONG seq, const UCHAR *data, ULONG len)
{
    DWORD ret = 0;
    ULONG cap = (ULONG)(sizeof(MIC_ISO_PROVIDE_INPUT) + len);
    MIC_ISO_PROVIDE_INPUT *p = (MIC_ISO_PROVIDE_INPUT *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (p == NULL) return (LONG)0xC000009A;
    memset(p, 0, sizeof(*p));
    p->Port = s->port; p->Seq = seq; p->DataLen = len;
    if (len) memcpy(p->Data, data, len);
    if (!DeviceIoControl(s->hBus, IOCTL_MIC_APP_ISO_PROVIDE, p, cap, NULL, 0, &ret, NULL)) {
        LONG e = (LONG)GetLastError();
        HeapFree(GetProcessHeap(), 0, p);
        return e;
    }
    HeapFree(GetProcessHeap(), 0, p);
    return 0;
}

/* ---- PUSH 模式推流线程：每 1ms 推一包 ---- */
static DWORD WINAPI MicPushThread(LPVOID param)
{
    MicSlot *s = (MicSlot *)param;
    UCHAR   *pcm = (UCHAR *)HeapAlloc(GetProcessHeap(), 0, 4096);
    HANDLE   hTimer = CreateWaitableTimerW(NULL, FALSE, NULL);
    LARGE_INTEGER due;
    LONG err = 0;

    /* 诊断：问驱动"单个等时包最大多少字节"——它决定了本设备能跑多高的码率 */
    {
        MIC_ISO_PKT_CAP q;
        DWORD ret = 0;
        memset(&q, 0, sizeof(q));
        q.Port = s->port;
        if (DeviceIoControl(s->hBus, IOCTL_MIC_GET_ISO_PKT_CAP,
                            &q, (DWORD)sizeof(q), &q, (DWORD)sizeof(q), &ret, NULL))
            VCamLogLine("[VCamMicDev] port=%lu 驱动等时包容量=%lu 字节（本设备每包 %lu）",
                        s->port, (unsigned long)q.PacketCap, (unsigned long)s->bytesPerMs);
        else
            VCamLogLine("[VCamMicDev] port=%lu 查询等时包容量失败 GetLastError=%lu",
                        s->port, (unsigned long)GetLastError());
    }

    timeBeginPeriod(1);
    if (hTimer != NULL) {
        due.QuadPart = -10000LL;                     /* 1ms（100ns 单位，负=相对） */
        SetWaitableTimer(hTimer, &due, 1, NULL, NULL, FALSE);
    }
    VCamLogLine("[VCamMicDev] port=%lu 推流线程启动：%lu Hz/%luch/%lubit，%lu B/ms",
                s->port, s->rate, s->ch, s->bits, s->bytesPerMs);

    while (InterlockedCompareExchange(&s->quit, 0, 0) == 0) {
        if (!InterlockedCompareExchange(&s->streaming, 0, 0)) {
            s->pushWasStreaming = 0;                 /* 边沿：下次开流重置计数 */
            Sleep(20);                               /* 主机没开流：不推 */
            continue;
        }
        if (pcm == NULL) break;
        /* 精确平均速率（见 MicSlot 注释）：本拍字节数 = 应送总量 - 已送总量 */
        if (!s->pushWasStreaming) {
            LARGE_INTEGER q0, f0;
            QueryPerformanceCounter(&q0);
            QueryPerformanceFrequency(&f0);
            s->pushStartQpc = q0.QuadPart;
            s->pushFreq     = (f0.QuadPart > 0) ? f0.QuadPart : 1000LL;
            s->pushTicks    = 0;
            s->pushBytes    = 0;
            s->pushWasStreaming = 1;
        }
        /* 每拍推一包（窗口对账式补推已回退：突发多包会被驱动的 PUSH 槽位
         * 覆盖/丢弃，内容跳变 → 声音不正常）。 */
        ++s->pushTicks;                       /* 仅诊断：实际节拍数 */
        {
            const ULONGLONG bps = (ULONGLONG)s->rate * s->ch * (s->bits / 8UL);
            /* 【应送总量按墙钟算】见 MicSlot 里 pushStartQpc 的注释：
             * 用节拍计数当基准会把 timer 的 ~0.7% 开销带进速率，导致每秒少送、
             * 播放头持续落后。用真实经过时间算 target，节拍快慢不影响平均速率。 */
            LARGE_INTEGER nowQ;
            ULONGLONG     elapsedUs = 0;
            QueryPerformanceCounter(&nowQ);
            if (s->pushFreq > 0)
                elapsedUs = (ULONGLONG)((nowQ.QuadPart - s->pushStartQpc) * 1000000LL /
                                        s->pushFreq);
            const ULONGLONG target = (ULONGLONG)(elapsedUs * bps / 1000000ULL);
            ULONG send = (target > s->pushBytes) ? (ULONG)(target - s->pushBytes) : 0;
            {
                /* 【必须对齐到样本帧】frameBytes = ch*2：半帧会让解码器整个字节流
                 * 错位一个字节 = 全程噪音（实测 bug）。
                 * 向下取整即可 —— 现在 target 由墙钟连续推进，取整余下的差额会
                 * 留在 (target - pushBytes) 里，下一拍自然补上，不会累积丢失。 */
                const ULONG frameBytes = s->ch * (s->bits / 8UL);
                if (frameBytes > 0)
                    send -= send % frameBytes;
            }
            if (send > s->bytesPerMs * 4) send = s->bytesPerMs * 4;  /* 欠账上限 */
            if (send > 4096)              send = 4096;               /* pcm 缓冲上限 */
            if (send > 0) {
                MicGenPcm(s, pcm, send);
                err = MicPushIso(s, pcm, send);
                /* 失败也计入已送：这一拍的内容就是丢了，播放头照常推进（与旧行为
                 * 一致），不要下拍猛补 —— 补会破坏 1ms 节奏产生更多空包。 */
                s->pushBytes += send;
                if (err != 0) {
                    VCamLogLine("[VCamMicDev] port=%lu PushIso 失败 err=%ld", s->port, (long)err);
                    Sleep(5);
                }
            }
        }
        if (hTimer != NULL) WaitForSingleObject(hTimer, INFINITE);
        else Sleep(1);
    }

    if (hTimer != NULL) CloseHandle(hTimer);
    if (pcm != NULL) HeapFree(GetProcessHeap(), 0, pcm);
    timeEndPeriod(1);
    VCamLogLine("[VCamMicDev] port=%lu 推流线程退出", s->port);
    return 0;
}

/* ---- 事件线程：类请求应答 + SET_INTERFACE 开/关流 + PULL 取数 ---- */
static DWORD WINAPI MicEvtThread(LPVOID param)
{
    MicSlot *s = (MicSlot *)param;
    VCAM_APP_EVENT evt;

    while (InterlockedCompareExchange(&s->quit, 0, 0) == 0) {
        LONG r = VcamGetEventEx(s->hEvt, s->port, &evt);
        if (r == (LONG)0xC0000120L) break;           /* CANCELLED：正在退出 */
        if (r != 0) { Sleep(10); continue; }

        /* 只记【非常规】事件：排查"主机为什么不开流"时，需要知道主机发过哪些
         * URB。但 ISO_FETCH（PULL）/ DATA_OUT / CTRL 都是每毫秒级的常规流量，
         * 全量打印会把日志刷爆（实测每秒上千条，日志无法使用）。 */
        if (evt.Kind != VCAM_APP_EVT_CTRL &&
            evt.Kind != VCAM_APP_EVT_ISO_FETCH &&
            evt.Kind != VCAM_APP_EVT_DATA_OUT) {
            VCamLogLine("[VCamMicDev] port=%lu EVT kind=%lu seq=%lu dataLen=%u",
                        s->port, evt.Kind, evt.Seq, evt.DataLen);
        }

        if (evt.Kind == VCAM_APP_EVT_CTRL) {
            if (evt.Setup[1] == 0x0B) {              /* SET_INTERFACE */
                UCHAR alt = evt.Setup[2];
                LONG was = InterlockedExchange(&s->streaming, alt >= 1 ? 1 : 0);
                VcamReply(s->hEvt, s->port, evt.Seq, 0, NULL, 0);
                /* wIndex = 接口号：能看出 Windows 是否碰到了 AudioStreaming(接口1)。
                 * 只出现 if=0 就说明流接口根本没交给 usbaudio.sys。 */
                VCamLogLine("[VCamMicDev] port=%lu SET_INTERFACE if=%u alt=%u → %s",
                            s->port,
                            (unsigned)(evt.Setup[4] | (evt.Setup[5] << 8)),
                            (unsigned)alt,
                            alt >= 1 ? "开流" : "停流");
                if ((was != 0) != (alt >= 1) && s->cb)
                    s->cb(s->port, alt >= 1 ? VCAM_MICDEV_STATE_OPENED : VCAM_MICDEV_STATE_CLOSED,
                          s->cbCtx);
            } else {
                UCHAR reply[512];
                ULONG outLen = 0;
                /* 方向按【请求码】判断：实测驱动送来的类请求 setup[0] 可能是 0x00
                 * （见 uac_control.c ClassifyControl 的注释），不能看方向位。
                 * UAC：SET_* = 0x01~0x05（主机→设备），GET_* = 0x81~0x87。 */
                const int hostToDev = (evt.Setup[1] < 0x80);
                memset(reply, 0, sizeof(reply));
                if (hostToDev && evt.DataLen != 0)
                    memcpy(reply, evt.Data,
                           evt.DataLen < sizeof(reply) ? evt.DataLen : sizeof(reply));
                int rc = UacClassControl(&s->uac, evt.Setup, reply,
                                         hostToDev ? evt.DataLen : (ULONG)sizeof(reply),
                                         &outLen);
                /* 类请求跟踪：排查"音量滑块不可调/显示 0"这类问题用 ——
                 * 看 Windows 到底问了哪些控制项、我们是应答还是 STALL。
                 *   类型 0x21/0xA1=接口(AC)，0x22/0xA2=端点(AS)；
                 *   cs=控制选择子(01=静音 02=音量)，ent=实体ID(2=特性单元)。 */
                VCamLogLine("[VCamMicDev] port=%lu CTRL type=0x%02X req=0x%02X cs=0x%02X cn=%u "
                            "ent=%u if=%u wLen=%u dataLen=%u → %s(len=%lu)",
                            s->port, evt.Setup[0], evt.Setup[1], evt.Setup[3], evt.Setup[2],
                            evt.Setup[5], evt.Setup[4],
                            (unsigned)(evt.Setup[6] | (evt.Setup[7] << 8)),
                            evt.DataLen,
                            (rc != 0) ? "STALL" : (hostToDev ? "SET-OK" : "GET-OK"),
                            (unsigned long)outLen);
                if (rc != 0) {
                    VcamReply(s->hEvt, s->port, evt.Seq, 0x00000004UL, NULL, 0);  /* STALL */
                } else if (outLen == 0) {
                    VcamReply(s->hEvt, s->port, evt.Seq, 0, NULL, 0);
                } else {
                    VcamReply(s->hEvt, s->port, evt.Seq, 0, reply, outLen);
                }
            }
        } else if (evt.Kind == VCAM_APP_EVT_DATA_OUT) {
            VcamReply(s->hEvt, s->port, evt.Seq, 0, NULL, 0);
        } else if (evt.Kind == VCAM_APP_EVT_ISO_FETCH) {
            /* PULL 模式：驱动按 URB 索取数据 */
            if (evt.DataLen >= sizeof(MIC_ISO_FETCH_DATA)) {
                const MIC_ISO_FETCH_DATA *fd = (const MIC_ISO_FETCH_DATA *)evt.Data;
                UCHAR buf[1024];
                ULONG want = fd->Capacity;
                if (want == 0 || want > sizeof(buf)) want = s->bytesPerMs;
                if (want > sizeof(buf)) want = sizeof(buf);
                if (InterlockedCompareExchange(&s->streaming, 0, 0)) {
                    MicGenPcm(s, buf, want);
                    MicProvideIso(s, fd->Seq, buf, want);
                } else {
                    MicProvideIso(s, fd->Seq, NULL, 0);   /* 没开流：交空包 */
                }
            }
        }
    }
    return 0;
}

/* ---- 停止（发信号 + 收尾） ---- */
static LONG MicSlotStop(MicSlot *s)
{
    InterlockedExchange(&s->quit, 1);
    InterlockedExchange(&s->streaming, 0);

    MicSrcLock();
    if (s->src != NULL) { MicSourceClose(s->src); s->src = NULL; }
    MicSrcUnlock();

    if (s->hPush != NULL) {
        WaitForSingleObject(s->hPush, 2500);
        CloseHandle(s->hPush);
        s->hPush = NULL;
    }
    if (s->hEvt != NULL && s->hEvt != INVALID_HANDLE_VALUE) {
        CancelIoEx(s->hEvt, NULL);
        if (s->hEvtTh != NULL) {
            WaitForSingleObject(s->hEvtTh, 2000);
            CloseHandle(s->hEvtTh);
            s->hEvtTh = NULL;
        }
        CloseHandle(s->hEvt);
        s->hEvt = INVALID_HANDLE_VALUE;
    }
    if (s->hBus != INVALID_HANDLE_VALUE && s->hBus != NULL) {
        VcamDetach(s->hBus, s->port);
        CloseVcamBus(s->hBus);
        s->hBus = INVALID_HANDLE_VALUE;
    }
    memset(s, 0, sizeof(*s));
    return 0;
}

/* ============================ 对外接口 ============================ */

LONG VCamMicDevAdd(const VCAM_MICDEV_DESC *desc, ULONG *outPort)
{
    VCAM_MICDEV_DESC d;
    MicSlot *s = NULL;
    ULONG i, realPort = 0;
    LONG r;
    VCAM_APP_DEVICE_CONFIG ac;
    WCHAR defName[80];

    memset(&d, 0, sizeof(d));
    if (desc != NULL) memcpy(&d, desc, sizeof(d));

    if (d.SampleRate == 0) d.SampleRate = 48000UL;
    /* 【默认单声道】实测（本机 Win10）：单声道 8/16/32/44.1/48/64 kHz 全部可用
     * （主机开流 + WASAPI 能录到声音）；立体声在任何采样率下都拿不到格式
     * （GetMixFormat 失败）—— 已排除 IAD 组合、设备类 EF/02/01、AC 中断端点、
     * wChannelConfig、端点 bInterval 等因素。立体声待查，先用单声道落地。 */
    if (d.Channels   == 0) d.Channels   = 1UL;
    if (d.Bits       == 0) d.Bits       = 16UL;
    if (d.TonePercent < 0)  d.TonePercent = 0;
    if (d.TonePercent > 100) d.TonePercent = 100;
    if (d.TonePercent == 0 && d.ToneHz == 0) d.TonePercent = 30;   /* 默认 30% */

    MicLock();
    if (d.Port != 0) {
        if (MicFind(d.Port) != NULL) { MicUnlock(); return (LONG)0xC0000035; }
    }
    for (i = 0; i < MIC_MAX_SLOTS; i++) {
        if (!g_Mics[i].used) { s = &g_Mics[i]; break; }
    }
    if (s == NULL) { MicUnlock(); return (LONG)0xC000009A; }
    memset(s, 0, sizeof(*s));

    s->hubType     = d.Usb3 ? 2 : 1;
    s->rate        = d.SampleRate;
    s->ch          = d.Channels;
    s->bits        = d.Bits;
    s->isoMode     = d.IsoMode;
    s->toneHz      = d.ToneHz;
    s->tonePercent = d.TonePercent;
    s->volume      = 100;
    s->bytesPerMs  = d.SampleRate * d.Channels * (d.Bits / 8UL) / 1000UL;
    if (s->bytesPerMs == 0) s->bytesPerMs = 1;
    s->cb          = d.StateCallback;
    s->cbCtx       = d.CbCtx;
    s->hBus        = INVALID_HANDLE_VALUE;
    s->hEvt        = INVALID_HANDLE_VALUE;
    UacStateInit(&s->uac, d.SampleRate, d.Channels, d.Bits);

    const WCHAR *name = d.Name;
    if (name == NULL || name[0] == L'\0') {
        _snwprintf_s(defName, _countof(defName), _TRUNCATE,
                     L"VCam Virtual Mic (%luHz %luch)", d.SampleRate, d.Channels);
        name = defName;
    }

    s->hBus = OpenVcamBus();
    if (s->hBus == INVALID_HANDLE_VALUE) {
        memset(s, 0, sizeof(*s));
        MicUnlock();
        return (LONG)0xC0000001;
    }

    memset(&ac, 0, sizeof(ac));
    ac.Port                = d.Port;
    ac.HubType             = s->hubType;
    ac.Vid                 = 0xBB10;
    ac.Pid                 = 0xCC20;
    ac.DeviceDescLen       = VCAM_APP_DEVDESC_LEN;
    if (s->hubType == 2) memcpy(ac.DeviceDesc, g_UacDeviceSS, 18);
    else                 memcpy(ac.DeviceDesc, g_UacDeviceHS, 18);
    ac.ConfigDescLen       = UacBuildConfig(ac.ConfigDesc, d.SampleRate, d.Channels, d.Bits);
    ac.MaxTransferBytes    = s->bytesPerMs * 8UL + 64UL;   /* 驱动按它分配槽位缓冲 */
    ac.TransferPeriodUs    = 1000UL;                       /* 1ms */
    ac.IsoMode             = (d.IsoMode == VCAM_MICDEV_ISO_PULL) ? VCAM_ISO_MODE_PULL
                                                             : VCAM_ISO_MODE_PUSH;
    ac.StringCount         = 4;
    FillString(&ac.Strings[0], 0, L"\x0409");              /* LANGID（占位，驱动按 Data 取） */
    FillString(&ac.Strings[1], 1, L"VCamProject");
    FillString(&ac.Strings[2], 2, name);
    FillString(&ac.Strings[3], 3, L"0001");

    /* 设备 GUID：整块 memcpy 已把 d 的 GUID 带过来；HasDeviceGuid=1 才提交给驱动。
     * 每台麦克风固定一个，重插 / 改配置都认作同一台设备。 */
    if (d.HasDeviceGuid)
        ac.DeviceGuid = d.DeviceGuid;

    /* 注意：VCamLogLine 是 char* 的 printf 风格，宽字符串要用 %ls；
     * 这里用窄字符串（USB2.0/USB3.0 是 ASCII），避免 %s 配 wchar_t 打出一个 "U"。 */
    VCamLogLine("[VCamMicDev] 挂载参数: port=%lu %s %luHz/%luch/%lubit 包=%luB/ms "
                "isoMode=%d tone=%dHz/%d%% name=\"%ls\"",
                d.Port, s->hubType == 2 ? "USB3.0" : "USB2.0",
                d.SampleRate, d.Channels, d.Bits, s->bytesPerMs,
                d.IsoMode, d.ToneHz, d.TonePercent, name);
    VCamLogLine("[VCamMicDev] 描述符自检: 配置长度=%lu 字节", (unsigned long)ac.ConfigDescLen);

    r = VcamAttach(s->hBus, &ac, &realPort);
    if (r != 0 || realPort == 0) {
        CloseVcamBus(s->hBus);
        memset(s, 0, sizeof(*s));
        MicUnlock();
        return (r != 0) ? r : (LONG)0xC0000001;
    }
    s->port  = realPort;
    s->used  = 1;

    s->hEvt = OpenVcamBus();
    if (s->hEvt == INVALID_HANDLE_VALUE) {
        MicSlotStop(s);
        MicUnlock();
        return (LONG)0xC0000001;
    }
    s->hEvtTh = CreateThread(NULL, 0, MicEvtThread, s, 0, NULL);
    if (s->hEvtTh == NULL) {
        MicSlotStop(s);
        MicUnlock();
        return (LONG)0xC0000001;
    }
    /* PUSH 模式才需要自己的节拍线程；PULL 由驱动 URB 驱动（见 MicEvtThread） */
    if (ac.IsoMode == VCAM_ISO_MODE_PUSH) {
        s->hPush = CreateThread(NULL, 0, MicPushThread, s, 0, NULL);
        if (s->hPush == NULL) {
            MicSlotStop(s);
            MicUnlock();
            return (LONG)0xC0000001;
        }
    }

    VCamLogLine("[VCamMicDev] port=%lu 麦克风已挂载，等待外部应用打开", realPort);
    MicUnlock();
    if (outPort) *outPort = realPort;
    return 0;
}

LONG VCamMicDevRemove(ULONG port)
{
    ULONG i;
    LONG r = 0;
    MicLock();
    for (i = 0; i < MIC_MAX_SLOTS; i++) {
        if (g_Mics[i].used && (port == 0 || g_Mics[i].port == port)) {
            if (MicSlotStop(&g_Mics[i]) != 0) r = (LONG)0xC0000001;
        }
    }
    MicUnlock();
    return r;
}

LONG VCamMicDevIsStreaming(ULONG port)
{
    MicSlot *s;
    LONG v = 0;
    MicLock();
    s = MicFind(port);
    if (s) v = InterlockedCompareExchange(&s->streaming, 0, 0);
    MicUnlock();
    return v;
}

LONG VCamMicDevSetTone(ULONG port, int hz, int percent)
{
    MicSlot *s;
    MicLock();
    s = MicFind(port);
    if (s == NULL) { MicUnlock(); return (LONG)0xC000000D; }
    s->toneHz = hz;
    s->tonePercent = (percent < 0) ? 0 : ((percent > 100) ? 100 : percent);
    MicUnlock();
    return 0;
}

LONG VCamMicDevSetVolume(ULONG port, int percent)
{
    MicSlot *s;
    MicLock();
    s = MicFind(port);
    if (s == NULL) { MicUnlock(); return (LONG)0xC000000D; }
    s->volume = (percent < 0) ? 0 : ((percent > 100) ? 100 : percent);
    MicUnlock();
    return 0;
}

LONG VCamMicDevProbeFile(const wchar_t *path, ULONG *rate, ULONG *channels, ULONG *bits)
{
    int r = 0, c = 0, b = 0;
    if (!MicSourceProbe(path, &r, &c, &b))
        return (LONG)0xC0000001;           /* 打不开 / 没有音频流 */
    if (rate != NULL)     *rate     = (ULONG)((r > 0) ? r : 0);
    if (channels != NULL) *channels = (ULONG)((c > 0) ? c : 0);
    if (bits != NULL)     *bits     = (ULONG)((b > 0) ? b : 0);
    return 0;
}

LONG VCamMicDevSetFile(ULONG port, const wchar_t *path)
{
    MicSlot   *s;
    MicSource *nu = NULL;
    LONG       rc = 0;

    MicLock();
    s = MicFind(port);
    if (s == NULL) { MicUnlock(); return (LONG)0xC000000D; }

    if (path != NULL && path[0] != L'\0')
        nu = MicSourceOpen(path, (int)s->rate, (int)s->ch);

    if (nu != NULL || path == NULL || path[0] == L'\0') {
        MicSrcLock();
        if (s->src != NULL) MicSourceClose(s->src);
        s->src = nu;                       /* NULL = 回到合成音 */
        MicSrcUnlock();
        VCamLogLine("[VCamMicDev] port=%lu 音源切换：%ls", port,
                    (nu != NULL) ? L"文件" : L"合成音");
    } else {
        rc = (LONG)0xC0000001;             /* 打不开：保持原音源不变 */
    }
    MicUnlock();
    return rc;
}

/* 设置/清除外部 PCM 提供者（音视频同步：音源改由摄像头引擎统一解码）。 */
LONG VCamMicDevSetPcmProvider(ULONG port, VCAM_MICDEV_PCM_FN fn, void *ctx)
{
    MicSlot *s;
    MicLock();
    s = MicFind(port);
    if (s == NULL) { MicUnlock(); return (LONG)0xC000000D; }
    s->pcmFn  = fn;
    s->pcmCtx = ctx;
    MicUnlock();
    return 0;
}

ULONG VCamMicDevBytesPerMs(ULONG port)
{
    MicSlot *s;
    ULONG v = 0;
    MicLock();
    s = MicFind(port);
    if (s) v = s->bytesPerMs;
    MicUnlock();
    return v;
}
