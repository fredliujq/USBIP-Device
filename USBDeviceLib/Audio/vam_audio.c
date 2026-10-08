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
 *
 * 【音源只有一条路】宿主的 PCM 提供者（VCamMicSetPcmProvider）—— 复合设备就是这条
 * （PCM 由 composite_get_audio 供，与视频同一时间轴）。库内原先还有"合成音"和
 * "音频文件解码"两路，已无任何调用方：随精简一并移除（解码那路还要把 ffmpeg 拉进来）。
 * 提供者没挂 / 本轮没给数据 → 输出【静音】（等时包必须满载）。音量增益统一在库内施加。
 */
#include <windows.h>
#include <math.h>
#include <stdio.h>

#include "vcam_audio.h"
#include "vcam_log.h"
#include "../common/vcam_app_api.h"
#include "uac_tables.h"
#include "uac_control.h"

#pragma comment(lib, "winmm.lib")   /* timeBeginPeriod：1ms 定时精度 */
#pragma comment(lib, "avrt.lib")    /* MMCSS：推流/取数线程注册 Pro Audio 优先级 */

#include <avrt.h>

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

/* 音量合并周期(ms)：主机拖动系统音量滑块时每个位置都发一次 SET_CUR（实测一次拖动
 * 上百个）。若每个都立即生效 + 通知宿主，宿主那侧就是上百次回调（广播 / 刷界面 /
 * 写日志全被打爆）。所以【在库内统一合并】：只记最新值，由音量线程按这个周期
 * 应用一次；拖完最后一次也一定会补上（见 MicVolumeThread）。 */
#define MIC_VOL_APPLY_MS 150

typedef struct _MicSlot {
    int              used;
    ULONG            port;
    ULONG            hubType;
    ULONG            rate, ch, bits;
    ULONG            bytesPerMs;
    int              isoMode;
    volatile LONG    volume;       /* 0..100，100 = 原始音量（VCamMicSetVolume） */
    VCAM_MIC_VOLUME_CB volCb;      /* 音量变更回调（宿主同步界面用）；NULL = 不通知 */
    void            *volCtx;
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
    /* PUSH 背压丢包统计：Win7 的 1ms 等时 PUSH 实测【每包都】ERROR_BUSY(170)
     * （驱动侧等时槽位一直被占着）—— 逐条记会把日志刷满（每秒上千条，实测），
     * 只累计、由推流线程按 5 秒窗口汇总成一条（见 MicPushThread 的窗口打印）。 */
    ULONG            pushFailCount;    /* 本窗口内失败次数 */
    LONG             pushFailLast;     /* 最近一次错误码 */
    ULONGLONG        pushFailFirstMs;  /* 本窗口首次失败时刻（GetTickCount64） */
    /* 【临时诊断】突发推送统计：单拍 send > bytesPerMs（1ms）即一次"burst"——
     * 突发多包进驱动单槽位会被覆盖/丢弃（内容跳变，IOCTL 不报错，日志无痕）。
     * 与背压计数独立：burst 不需要 err 也会发生。5 秒窗口汇总一条。 */
    ULONG            pushBurstCount;   /* 本窗口内 send≥2ms 的真突发次数 */
    ULONG            pushBurstMaxMs;   /* 本窗口最大单拍毫秒数 */
    ULONG            pushJitterCount;  /* 本窗口内 1ms<send<2ms 的无害补齐次数 */
    ULONGLONG        pushBurstFirstMs; /* 本窗口首次 burst 时刻 */
    ULONG            pushDebtDrop;     /* 本窗口积压丢弃次数（欠账>20ms 才丢） */
    ULONGLONG        pushDebtFirstMs;  /* 本窗口首次积压丢弃时刻 */
    /* PULL 配量（按墙钟，见 ISO_FETCH 处理）：本次开流的墙钟起点与已交字节。
     * 索取频率实测只有约 660 次/秒（不是 1000），固定"每次一包"会少交 1/3。 */
    LONGLONG         pullStartQpc;
    LONGLONG         pullFreq;         /* 0 = 本段还没起算 */
    ULONGLONG        pullDelivered;    /* 本次开流已交出的字节 */
    volatile LONG    streaming;
    volatile LONG    quit;
    HANDLE           hBus;
    HANDLE           hEvt;
    HANDLE           hEvtTh;
    HANDLE           hPush;
    /* ---- 音量合并（拖动系统音量滑块的高频 SET_CUR）----
     * 控制线程只写 volPending，音量线程按周期取走并应用 + 通知宿主。
     * 都是 4 字节原子读写，不需要额外的锁。 */
    volatile LONG    volPending;   /* -1 = 没有待应用的值；否则 0..100（系统滑块位置） */
    volatile LONG    volMuted;     /* 主机静音标志：只把库内增益压 0，不动上报值 */
    volatile LONG    volQuit;
    HANDLE           hVolEvt;      /* 收尾时立刻唤醒音量线程 */
    HANDLE           hVolTh;
    VCAM_MIC_STATE_CB cb;
    void            *cbCtx;
    VCAM_MIC_PCM_FN  pcmFn;      /* 宿主 PCM 提供者（音视频同步用）；NULL / 返回 0 = 静音 */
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

/* ---- 生成一包 PCM（16bit，小端，各声道同相） ----
 * 只有两个来源：宿主的 PCM 提供者（正常路径），以及【静音】兜底。
 * 等时包必须满载：提供者给不满（欠载）或没挂/没数据时，差额与整包都补零 ——
 * 上层只按真实字节数推进播放头（内容停顿、等它），OS 包本身不能短。 */
static ULONG MicGenPcm(MicSlot *s, UCHAR *dst, ULONG bytes)
{
    /* 音量只在这一处读：推流线程独占读，VCamMicSetVolume 在锁内写 LONG，
     * Windows 上 4 字节对齐读写是原子的，取到旧值/新值都无害。 */
    const LONG vol = s->volume;
    ULONG got = 0;

    if (s->pcmFn != NULL) {
        /* 【循环取，别只取一次】提供者的语义是"出一段、返回实际字节数、
         * 不够【不补静音冒充内容】"（见 composite_source.h 的取数语义）——
         * 它按自己的分片粒度给数（实测一次可能只给几毫秒）。只调一次的话，
         * 差额会被补成静音 → 听感断续（"一卡一卡的"）。
         * 这里反复取到填满为止；某次返回 0 = 它当前确实没内容，才补静音。 */
        int guard = 0;
        while (got < bytes && guard++ < 64) {
            int n = s->pcmFn(s->pcmCtx, dst + got, (int)(bytes - got));
            if (n <= 0) break;
            got += (ULONG)n;
        }
        if (got > 0)
            ApplyMicVolume((SHORT *)dst, (LONG)(got / 2), vol);
        if (got < bytes)
            memset(dst + got, 0, bytes - (size_t)got);
        /* 返回值 = 提供者【实际】给了多少（dst 里剩下的已补静音），排查时可用 */
        return got;
    }

    memset(dst, 0, bytes);                 /* 静音兜底 */
    return 0;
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
    HANDLE   hMmcss = NULL;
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
            VCamLogLine("[VCamMic] port=%lu 驱动等时包容量=%lu 字节（本设备每包 %lu）",
                        s->port, (unsigned long)q.PacketCap, (unsigned long)s->bytesPerMs);
        else
            VCamLogLine("[VCamMic] port=%lu 查询等时包容量失败 GetLastError=%lu",
                        s->port, (unsigned long)GetLastError());
    }

    timeBeginPeriod(1);
    /* 【MMCSS "Pro Audio"】向系统登记音频线程优先级（登记保持到线程退出）：
     * 摄像头解码/重编码、播放器渲染把 CPU 吃满时，1ms 节拍线程不再被普通
     * 线程抢占推迟 —— 推迟正是"哒哒"咔哒声的来源（迟到 → 欠账 → 欠载）。 */
    {
        DWORD idx = 0;
        hMmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &idx);
        if (hMmcss == NULL)
            VCamLogLine("[VCamMic] port=%lu MMCSS 注册失败 GetLastError=%lu（按普通优先级运行）",
                        s->port, (unsigned long)GetLastError());
    }
    if (hTimer != NULL) {
        due.QuadPart = -10000LL;                     /* 1ms（100ns 单位，负=相对） */
        SetWaitableTimer(hTimer, &due, 1, NULL, NULL, FALSE);
    }
    VCamLogLine("[VCamMic] port=%lu 推流线程启动：%lu Hz/%luch/%lubit，%lu B/ms",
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
            ULONGLONG debt = (target > s->pushBytes) ? (target - s->pushBytes) : 0;
            /* 【积压兜底】线程被长期饿（欠账 > 20ms，正常情况绝不会到）时丢掉
             * 积压只欠最新 1ms —— 有界延迟换零咔哒。 */
            if (debt > (ULONGLONG)s->bytesPerMs * 20) {
                if (s->pushDebtDrop == 0)
                    s->pushDebtFirstMs = GetTickCount64();
                ++s->pushDebtDrop;
                debt = (ULONGLONG)s->bytesPerMs;
                s->pushBytes = target - debt;
            }
            ULONG send = (ULONG)debt;
            {
                /* 【必须对齐到样本帧】frameBytes = ch*2：半帧会让解码器整个字节流
                 * 错位一个字节 = 全程噪音（实测 bug）。
                 * 向下取整即可 —— 现在 target 由墙钟连续推进，取整余下的差额会
                 * 留在 (target - pushBytes) 里，下一拍自然补上，不会累积丢失。 */
                const ULONG frameBytes = s->ch * (s->bits / 8UL);
                if (frameBytes > 0)
                    send -= send % frameBytes;
            }
            /* 【每拍最多推 1ms】绝不突发多包 —— 突发会被驱动的单槽位钳制丢弃
             * （内容跳变 = 哒哒声）。线程迟到产生的欠账在后续节拍内 1ms/拍
             * 平滑补上：迟到变成有界延迟，而不是内容丢失。上限放宽一个样本帧，
             * 容纳 44100Hz 等分数速率（176.4B/ms）的自然累积。 */
            if (send > s->bytesPerMs + (s->ch * (s->bits / 8UL)))
                send = s->bytesPerMs + (s->ch * (s->bits / 8UL));
            if (send > 4096)              send = 4096;               /* pcm 缓冲上限 */
            if (send > 0) {
                /* 【临时诊断】两档计数：
                 *  - send >= 2×1ms = 真突发（线程迟到 ≥1ms 后一次推多包，驱动单槽位
                 *    大概率覆盖/丢弃 → 内容跳变，无声报错）；
                 *  - 1ms < send < 2ms = 分数速率/毫秒级抖动的自然补齐（无害）。 */
                if (send >= s->bytesPerMs * 2) {
                    if (s->pushBurstCount == 0)
                        s->pushBurstFirstMs = GetTickCount64();
                    ++s->pushBurstCount;
                    const ULONG burstMs = send / s->bytesPerMs;
                    if (burstMs > s->pushBurstMaxMs) s->pushBurstMaxMs = burstMs;
                } else if (send > s->bytesPerMs) {
                    ++s->pushJitterCount;
                }
                MicGenPcm(s, pcm, send);
                err = MicPushIso(s, pcm, send);
                /* 失败也计入已送：这一拍的内容就是丢了，播放头照常推进（与旧行为
                 * 一致），不要下拍猛补 —— 补会破坏 1ms 节奏产生更多空包。 */
                s->pushBytes += send;
                if (err != 0) {
                    /* 【不逐条记】：背压时每 1ms 一条，日志会被刷满（实测 Win7 上
                     * 每包都 170）。只累计，由下面的窗口汇总打印一条。 */
                    if (s->pushFailCount == 0)
                        s->pushFailFirstMs = GetTickCount64();
                    ++s->pushFailCount;
                    s->pushFailLast = err;
                    Sleep(5);
                }
            }
        }
        /* PUSH 背压丢包：每 5 秒汇总一条。err=170(ERROR_BUSY) 是"这一包没送出去"，
         * 主机 URB 跟不上时必然出现（Win7 的 1ms 等时 PUSH 实测每包都是）——内容会
         * 缺包但不影响出声；要求高就把等时模式换成 pull（PULL 无背压，见 SDK 注释）。 */
        if (s->pushFailCount > 0 &&
            GetTickCount64() - s->pushFailFirstMs >= 5000) {
            VCamLogLine("[VCamMic] port=%lu PushIso 背压丢包 %lu 次/5s（最近 err=%ld，"
                        "PULL 模式无此问题）",
                        s->port, (unsigned long)s->pushFailCount, (long)s->pushFailLast);
            s->pushFailCount = 0;
        }
        /* 【临时诊断】突发推送 5 秒汇总：真突发（≥2ms 单拍）与背压独立（不报错
         * 也会被驱动单槽位覆盖 → 内容跳变，只有听感没有日志）。 */
        if (s->pushBurstCount > 0 &&
            GetTickCount64() - s->pushBurstFirstMs >= 5000) {
            VCamLogLine("[VCamMic] port=%lu PUSH 真突发(单拍≥2ms) %lu 次/5s（最大单拍 %lums，"
                        "抖动补齐 %lu 次）",
                        s->port, (unsigned long)s->pushBurstCount,
                        (unsigned long)s->pushBurstMaxMs,
                        (unsigned long)s->pushJitterCount);
            s->pushBurstCount = 0;
            s->pushBurstMaxMs = 0;
            s->pushJitterCount = 0;
        } else if (s->pushJitterCount > 0 &&
                   GetTickCount64() - s->pushBurstFirstMs >= 5000) {
            s->pushJitterCount = 0;
        }
        /* 【临时诊断】积压丢弃 5 秒汇总：>20ms 的欠账被丢弃才会出现，
         * 正常运行永远为 0。 */
        if (s->pushDebtDrop > 0 &&
            GetTickCount64() - s->pushDebtFirstMs >= 5000) {
            VCamLogLine("[VCamMic] port=%lu 推流积压丢弃 %lu 次/5s（线程被饿 >20ms，"
                        "系统严重过载）",
                        s->port, (unsigned long)s->pushDebtDrop);
            s->pushDebtDrop = 0;
        }
        if (hTimer != NULL) WaitForSingleObject(hTimer, INFINITE);
        else Sleep(1);
    }

    if (hTimer != NULL) CloseHandle(hTimer);
    if (pcm != NULL) HeapFree(GetProcessHeap(), 0, pcm);
    if (hMmcss != NULL) AvRevertMmThreadCharacteristics(hMmcss);
    timeEndPeriod(1);
    VCamLogLine("[VCamMic] port=%lu 推流线程退出", s->port);
    return 0;
}

/* ---- 事件线程：类请求应答 + SET_INTERFACE 开/关流 + PULL 取数 ----
 * PULL 模式下本线程负责应答 ISO_FETCH（供数）—— 同样注册 MMCSS：
 * 迟到 = 主机等不到数据 = 咔哒。 */
static DWORD WINAPI MicEvtThread(LPVOID param)
{
    MicSlot *s = (MicSlot *)param;
    VCAM_APP_EVENT evt;
    HANDLE hMmcss = NULL;
    {
        DWORD idx = 0;
        hMmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &idx);
    }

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
            VCamLogLine("[VCamMic] port=%lu EVT kind=%lu seq=%lu dataLen=%u",
                        s->port, evt.Kind, evt.Seq, evt.DataLen);
        }

        if (evt.Kind == VCAM_APP_EVT_CTRL) {
            if (evt.Setup[1] == 0x0B) {              /* SET_INTERFACE */
                UCHAR alt = evt.Setup[2];
                LONG was = InterlockedExchange(&s->streaming, alt >= 1 ? 1 : 0);
                /* 每次开播重置 PULL 配量的起点：pullFreq = 0 让下一次索取重新起算
                 * 墙钟起点与已交字节（不重置的话，下次开播会把关播那段时间算成欠账，
                 * 一口气猛补一大段 —— 声音瞬间跳/爆）。 */
                if (alt >= 1 && was == 0) {
                    s->pullFreq = 0;
                    s->pullDelivered = 0;
                }
                VcamReply(s->hEvt, s->port, evt.Seq, 0, NULL, 0);
                /* wIndex = 接口号：能看出 Windows 是否碰到了 AudioStreaming(接口1)。
                 * 只出现 if=0 就说明流接口根本没交给 usbaudio.sys。
                 * 措辞用"开播 / 关播"：这行会进用户可见的日志（Release 白名单），
                 * "开流/停流"是内部术语，别人看不懂。 */
                VCamLogLine("[VCamMic] port=%lu SET_INTERFACE if=%u alt=%u → %s",
                            s->port,
                            (unsigned)(evt.Setup[4] | (evt.Setup[5] << 8)),
                            (unsigned)alt,
                            alt >= 1 ? "开播" : "关播");
                if ((was != 0) != (alt >= 1) && s->cb)
                    s->cb(s->port, alt >= 1 ? VCAM_MIC_STATE_OPENED : VCAM_MIC_STATE_CLOSED,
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
                 *   cs=控制选择子(01=静音 02=音量)，ent=实体ID(2=特性单元)。
                 * 【常规的音量/静音 SET_CUR 不逐条记】：拖动滑块时每秒几十上百条，
                 * 全量打印会把日志刷满（实测一屏全是它）。它们的净效果由音量合并
                 * 线程按周期汇报（见 MicVolumeThread）；异常（STALL）仍然照记。 */
                if (rc != 0 ||
                    !(hostToDev && evt.Setup[5] == UAC_ID_FU &&
                      (evt.Setup[3] == UAC_FU_VOLUME_CONTROL ||
                       evt.Setup[3] == UAC_FU_MUTE_CONTROL))) {
                    VCamLogLine("[VCamMic] port=%lu CTRL type=0x%02X req=0x%02X cs=0x%02X cn=%u "
                                "ent=%u if=%u wLen=%u dataLen=%u → %s(len=%lu)",
                                s->port, evt.Setup[0], evt.Setup[1], evt.Setup[3], evt.Setup[2],
                                evt.Setup[5], evt.Setup[4],
                                (unsigned)(evt.Setup[6] | (evt.Setup[7] << 8)),
                                evt.DataLen,
                                (rc != 0) ? "STALL" : (hostToDev ? "SET-OK" : "GET-OK"),
                                (unsigned long)outLen);
                }

                /* 【关键】UAC 的 FeatureUnit Volume / Mute 只是"存值"，本身不作用于
                 * 数据流（usbaudio.sys 也不给等时 IN 流加增益）。所以系统音量滑块发来的
                 * SET_CUR 必须在这里折算成库内增益 —— 否则表现就是"拖动系统音量，
                 * 麦克风音量毫无变化"（实测：日志里 SET-OK，声音一点没变）。
                 * 映射：Volume 单位 1/256 dB，0 = 0 dB（最大）= 100%，0x8000 = -128 dB
                 * = 0%（与描述符里 GET_MIN/MAX/RES 声明的一致），中间按 dB 线性插值；
                 * Mute 生效时直接 0%。
                 * 这里【不】立即生效也不通知宿主：拖动一次会来上百个 SET_CUR，逐条应用 /
                 * 逐条回调会把下游打爆 —— 统一交给音量线程按周期合并（只报最新值）。 */
                if (rc == 0 && hostToDev && evt.Setup[5] == UAC_ID_FU &&
                    (evt.Setup[3] == UAC_FU_VOLUME_CONTROL ||
                     evt.Setup[3] == UAC_FU_MUTE_CONTROL)) {
                    /* 折算曲线【实测校准】：Windows 的"滑块位置 p ↔ 硬件 dB"是
                     *     p = 2^(dB/10)   （即幅度 = sqrt(p)）
                     * 实测：100% ↔ 0 dB、50% ↔ -10 dB、25% ↔ -20 dB。
                     * 所以库内增益百分比直接取 p —— 界面数字与系统滑块一一对应。
                     * dB 的单位是 1/256 dB（见 uac_control.c 的 GET_MIN/MAX/RES：
                     * 0x8000 = -128 dB = 0%、0 = 0 dB = 100%）。 */
                    const double db = (double)s->uac.Volume / 256.0;
                    LONG pct = (LONG)(100.0 * pow(2.0, db / 10.0) + 0.5);
                    if (pct < 0)   pct = 0;
                    if (pct > 100) pct = 100;
                    /* 静音【不】把上报值抹成 0：界面滑块要对齐"系统滑块的位置"
                     * （系统静音时面板里那个位置也还在）。静音只作用于库内增益，
                     * 见 MicVolumeThread —— 否则一旦 Mute 被置上，界面就永远是 0%。 */
                    InterlockedExchange(&s->volMuted, s->uac.Mute ? 1 : 0);
                    InterlockedExchange(&s->volPending, pct);
                }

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
            /* PULL 模式：驱动按 URB 索取数据。
             * 【按墙钟配量，不要"每次固定一包"】实测（44.1kHz/2ch/16bit 环境）：
             *   · Capacity 恒为 0（驱动不报"本 URB 能装多少字节"）；
             *   · 索取频率只有约 660 次/秒，不是 1000 次/秒。
             * 若每次固定交 1ms（=176 B），交出量只有 660×176 ≈ 116 KB/s，而应有
             * 176400 B/s —— 主机每 3 个包就有 1 个收不满，听感就是"一卡一卡的"
             * （PULL 实测症状，实供 = 实交，说明不是提供者的问题）。
             * 所以按【真实经过时间】算应交总量，本次给"应交 − 已交"：索取快时每包
             * 接近 1ms，索取慢时自动一次多给几包，平均速率恒定在设备采样率上。 */
            if (evt.DataLen >= sizeof(MIC_ISO_FETCH_DATA)) {
                const MIC_ISO_FETCH_DATA *fd = (const MIC_ISO_FETCH_DATA *)evt.Data;
                UCHAR buf[8192];
                const ULONG frameBytes  = s->ch * (s->bits / 8UL);
                /* 单次上限 = 驱动槽位大小（ATTACH 时的 MaxTransferBytes） */
                const ULONG maxPerFetch = s->bytesPerMs * 8UL + 64UL;
                ULONG want = s->bytesPerMs;

                /* 本次开流起算（streaming 0->1 时 pullFreq 已清零） */
                if (s->pullFreq == 0) {
                    LARGE_INTEGER q0, f0;
                    QueryPerformanceCounter(&q0);
                    QueryPerformanceFrequency(&f0);
                    s->pullStartQpc  = q0.QuadPart;
                    s->pullFreq      = (f0.QuadPart > 0) ? f0.QuadPart : 1000LL;
                    s->pullDelivered = 0;
                }
                if (InterlockedCompareExchange(&s->streaming, 0, 0)) {
                    LARGE_INTEGER q;
                    const ULONGLONG bps = (ULONGLONG)s->rate * s->ch * (s->bits / 8UL);
                    ULONGLONG us, target;
                    QueryPerformanceCounter(&q);
                    us = (ULONGLONG)((q.QuadPart - s->pullStartQpc) * 1000000LL / s->pullFreq);
                    target = us * bps / 1000000ULL;
                    want = (target > s->pullDelivered) ? (ULONG)(target - s->pullDelivered) : 0;
                    /* 至少 1 个包：交 0 字节 = 空包 = 断音（宁可略多，驱动的槽位缓冲
                     * 能吸收轻微的过量，下一次的欠账会自动变负、少交回来） */
                    if (want < s->bytesPerMs)      want = s->bytesPerMs;
                    if (want > maxPerFetch)        want = maxPerFetch;
                    if (want > (ULONG)sizeof(buf)) want = sizeof(buf);
                    if (frameBytes > 0)            want -= want % frameBytes;  /* 半帧 = 整条流错位 */
                    if (want == 0)                 want = s->bytesPerMs;
                }

                if (InterlockedCompareExchange(&s->streaming, 0, 0)) {
                    MicGenPcm(s, buf, want);
                    s->pullDelivered += want;
                    MicProvideIso(s, fd->Seq, buf, want);
                } else {
                    MicProvideIso(s, fd->Seq, NULL, 0);   /* 没开流：交空包 */
                }
            }
        }
    }
    if (hMmcss != NULL) AvRevertMmThreadCharacteristics(hMmcss);
    return 0;
}

/* ---- 音量线程：把拖动滑块产生的高频改动合并成"每周期一次、报最新值" ----
 * 控制线程（UAC 类请求）只把最新百分比写进 volPending；本线程每 MIC_VOL_APPLY_MS
 * 取走一次：有改动就应用增益并通知宿主，没有就什么都不做。
 * 效果：拖动一次上百个值 → 宿主只收到每秒约 6~7 次回调，且最后一个值必到。 */
static DWORD WINAPI MicVolumeThread(LPVOID param)
{
    MicSlot *s = (MicSlot *)param;
    LONG lastApplied = -1;                 /* 已应用但还没"报账"的值；-1 = 无 */

    while (InterlockedCompareExchange(&s->volQuit, 0, 0) == 0) {
        LONG pct;
        /* 等一个合并周期；收尾时 MicSlotStop 置事件立刻唤醒（不用等满周期） */
        if (WaitForSingleObject(s->hVolEvt, MIC_VOL_APPLY_MS) != WAIT_TIMEOUT)
            break;
        pct = InterlockedExchange(&s->volPending, -1);
        if (pct >= 0) {
            /* 增益：主机静音时压 0（保持"静音 = 无声"的语义）；上报值仍是滑块位置，
             * 这样界面数字与系统音量面板一致（面板静音时也仍显示原来的位置）。 */
            const int muted = (InterlockedCompareExchange(&s->volMuted, 0, 0) != 0);
            s->volume = muted ? 0 : pct;   /* 推流线程下一个包即生效 */
            /* 通知宿主。此处【不持库锁】，所以回调里可以安全地调本库接口；
             * volCb 由宿主挂载后注册、卸载前注销，这里直接读（指针写是原子的）。 */
            if (s->volCb != NULL)
                s->volCb(s->port, (int)pct, s->volCtx);
            lastApplied = pct;             /* 拖动还没停：先不记日志 */
            continue;
        }
        /* 本周期没有新值 = 拖动手停了：这时才把【最终生效】的音量记一条。
         * 拖动过程中一个值都不记 —— 一次拖动上千个 SET_CUR 也只留这一行。 */
        if (lastApplied >= 0) {
            VCamLogLine("[VCamMic] port=%lu 系统音量 %d/256 dB -> 库内增益 %ld%%%s",
                        s->port, (int)s->uac.Volume, (long)lastApplied,
                        (InterlockedCompareExchange(&s->volMuted, 0, 0) != 0)
                            ? "（主机静音）" : "");
            lastApplied = -1;
        }
    }
    return 0;
}

/* ---- 停止（发信号 + 收尾） ---- */
static LONG MicSlotStop(MicSlot *s)
{
    InterlockedExchange(&s->quit, 1);
    InterlockedExchange(&s->streaming, 0);

    /* 音量线程：置退出标志 + 立刻唤醒（别让它白等一个合并周期），再等它收尾。
     * 放在最前面：它只碰 volPending / s->volume，先停掉就不会再有回调发出去。 */
    InterlockedExchange(&s->volQuit, 1);
    if (s->hVolEvt != NULL)
        SetEvent(s->hVolEvt);
    if (s->hVolTh != NULL) {
        WaitForSingleObject(s->hVolTh, 2000);
        CloseHandle(s->hVolTh);
        s->hVolTh = NULL;
    }
    if (s->hVolEvt != NULL) {
        CloseHandle(s->hVolEvt);
        s->hVolEvt = NULL;
    }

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

/* 音量百分比 -> UAC FeatureUnit Volume（1/256 dB）。与 CTRL 侧同一套曲线
 * （p = 2^(dB/10)）的逆运算：100% -> 0 dB、50% -> -10 dB、0% -> -32768（静音端）。 */
static SHORT MicVolumeToDb256(int percent)
{
    LONG db256;
    if (percent <= 0)
        return (SHORT)-32768;
    {
        const double db = 10.0 * (log((double)percent / 100.0) / log(2.0));
        db256 = (LONG)(db * 256.0);
    }
    if (db256 > 0)      db256 = 0;
    if (db256 < -32768) db256 = -32768;
    return (SHORT)db256;
}

/* ============================ 对外接口 ============================ */

LONG VCamMicAdd(const VCAM_MIC_DESC *desc, ULONG *outPort)
{
    VCAM_MIC_DESC d;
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

    MicLock();
    if (d.Port != 0) {
        if (MicFind(d.Port) != NULL) { MicUnlock(); return (LONG)0xC0000035; }
    }
    for (i = 0; i < MIC_MAX_SLOTS; i++) {
        if (!g_Mics[i].used) { s = &g_Mics[i]; break; }
    }
    if (s == NULL) { MicUnlock(); return (LONG)0xC000009A; }
    memset(s, 0, sizeof(*s));
    s->volPending  = -1;                   /* 音量合并：-1 = 无待应用值（memset 给的是 0） */

    s->hubType     = d.Usb3 ? 2 : 1;
    s->rate        = d.SampleRate;
    s->ch          = d.Channels;
    s->bits        = d.Bits;
    s->isoMode     = d.IsoMode;
    s->volume      = 100;
    s->bytesPerMs  = d.SampleRate * d.Channels * (d.Bits / 8UL) / 1000UL;
    if (s->bytesPerMs == 0) s->bytesPerMs = 1;
    s->cb          = d.StateCallback;
    s->cbCtx       = d.CbCtx;
    s->hBus        = INVALID_HANDLE_VALUE;
    s->hEvt        = INVALID_HANDLE_VALUE;
    UacStateInit(&s->uac, d.SampleRate, d.Channels, d.Bits);
    /* 初始音量：【必须在下面的 VcamAttach 之前写进 UAC 状态】—— 主机在设备枚举
     * 那一刻会 GET_CUR 读一次音量，之后就不再重读了（实测：开关音量面板、拖滑块
     * 都不会再读）。挂载之后再调 VCamMicSetVolume 只能改库内增益，系统面板会一直
     * 显示这里（默认 100%）读到的值 —— 表现就是"界面拖到 28%，系统还是 100%"。 */
    if (d.HasVolumePercent == 1) {      /* 判 == 1：旧调用方结构体尾部是垃圾值 */
        int vp = d.VolumePercent;
        if (vp < 0)   vp = 0;
        if (vp > 100) vp = 100;
        s->volume     = vp;
        s->uac.Volume = MicVolumeToDb256(vp);
    }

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
    /* 【64ms 槽位缓冲】原 8ms：线程偶发被推迟 >8ms 时缓冲被抽干 → 主机拿到
     * 短包 = 咔哒。64ms 配合"每拍最多推 1ms 不突发"，迟到变成有界延迟。 */
    ac.MaxTransferBytes    = s->bytesPerMs * 64UL + 64UL;   /* 驱动按它分配槽位缓冲 */
    ac.TransferPeriodUs    = 1000UL;                       /* 1ms */
    ac.IsoMode             = (d.IsoMode == VCAM_MIC_ISO_PULL) ? VCAM_ISO_MODE_PULL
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
    VCamLogLine("[VCamMic] 挂载参数: port=%lu %s %luHz/%luch/%lubit 包=%luB/ms "
                "isoMode=%d name=\"%ls\"",
                d.Port, s->hubType == 2 ? "USB3.0" : "USB2.0",
                d.SampleRate, d.Channels, d.Bits, s->bytesPerMs,
                d.IsoMode, name);
    VCamLogLine("[VCamMic] 描述符自检: 配置长度=%lu 字节", (unsigned long)ac.ConfigDescLen);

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
    /* 音量合并线程：拖动系统音量滑块的高频 SET_CUR 在【库内】统一合并，
     * 宿主不必自己节流（见 MicVolumeThread） */
    s->hVolEvt = CreateEventW(NULL, TRUE, FALSE, NULL);      /* 手动重置：收尾时置位 */
    s->hVolTh  = (s->hVolEvt != NULL)
               ? CreateThread(NULL, 0, MicVolumeThread, s, 0, NULL) : NULL;
    if (s->hVolTh == NULL) {
        MicSlotStop(s);
        MicUnlock();
        return (LONG)0xC0000001;
    }

    VCamLogLine("[VCamMic] port=%lu 麦克风已挂载，等待外部应用打开", realPort);
    MicUnlock();
    if (outPort) *outPort = realPort;
    return 0;
}

LONG VCamMicRemove(ULONG port)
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

LONG VCamMicIsStreaming(ULONG port)
{
    MicSlot *s;
    LONG v = 0;
    MicLock();
    s = MicFind(port);
    if (s) v = InterlockedCompareExchange(&s->streaming, 0, 0);
    MicUnlock();
    return v;
}

LONG VCamMicSetVolume(ULONG port, int percent)
{
    MicSlot *s;
    MicLock();
    s = MicFind(port);
    if (s == NULL) { MicUnlock(); return (LONG)0xC000000D; }
    s->volume = (percent < 0) ? 0 : ((percent > 100) ? 100 : percent);
    /* 宿主显式设值 = 最新意图：丢掉拖动残留的待应用值，别让它稍后覆盖回去 */
    InterlockedExchange(&s->volPending, -1);
    /* 反向同步到 UAC FeatureUnit Volume（1/256 dB）：主机 GET_CUR 读到的就是它。
     * 【注意】主机只在设备枚举那一刻读一次（实测：之后开关音量面板、拖滑块都不再
     * 重读），所以挂载之后的改动不会反映到系统音量面板上。要让枚举时就读到正确值，
     * 用 VCAM_MIC_DESC.HasVolumePercent 在挂载【前】给（见 VCamMicAdd）。 */
    s->uac.Volume = MicVolumeToDb256((int)s->volume);
    /* 记一条"写回"记录：宿主显式设值 = 界面拖滑块（界面有防抖，一次拖动一条）。
     * 用途：界面拖到 N% 之后，系统音量面板是否跟得上看这里 ——
     *   · 没有这一行 → 设备没挂载 / 该后端不支持（值只存进了配置）；
     *   · 有这一行且 UAC 值对 → 写回成功，面板还是旧值就是"主机没重读"
     *     （UAC 设备没有通知端点时，Windows 只在打开面板时 GET_CUR 一次）。
     * 所以这行不能省：它是区分"库没写"和"系统不读"的唯一线索。 */
    VCamLogLine("[VCamMic] port=%lu 宿主设音量 %d%% -> UAC %d/256 dB",
                s->port, (int)s->volume, (int)s->uac.Volume);
    /* 也通知宿主 —— 宿主自己调 SetVolume 时同样会收到，由宿主按"值没变就不广播"去重 */
    if (s->volCb != NULL)
        s->volCb(s->port, (int)s->volume, s->volCtx);
    MicUnlock();
    return 0;
}

/* ---- 音量变更回调 / 读回当前音量 ---- */

LONG VCamMicSetVolumeCallback(ULONG port, VCAM_MIC_VOLUME_CB cb, void *ctx)
{
    MicSlot *s;
    MicLock();
    s = MicFind(port);
    if (s == NULL) { MicUnlock(); return (LONG)0xC000000D; }
    s->volCb  = cb;
    s->volCtx = ctx;
    MicUnlock();
    return 0;
}

LONG VCamMicGetVolume(ULONG port, int *percent)
{
    MicSlot *s;
    MicLock();
    s = MicFind(port);
    if (s == NULL) { MicUnlock(); return (LONG)0xC000000D; }
    if (percent != NULL) *percent = (int)s->volume;
    MicUnlock();
    return 0;
}

/* 设置/清除外部 PCM 提供者（音视频同步：音源改由摄像头引擎统一解码）。 */
LONG VCamMicSetPcmProvider(ULONG port, VCAM_MIC_PCM_FN fn, void *ctx)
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

ULONG VCamMicBytesPerMs(ULONG port)
{
    MicSlot *s;
    ULONG v = 0;
    MicLock();
    s = MicFind(port);
    if (s) v = s->bytesPerMs;
    MicUnlock();
    return v;
}
