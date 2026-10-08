/* vam_micdev.c —— 【业务层】"一台纯麦克风"设备（MicDevice 库，micdev-D.dll）
 *
 * 分层与摄像头那条链路同构 —— Composite(业务) 调 Camera(设备)：
 *
 *     宿主 / 上层业务（后端 MicDevice 类、MicApp…）
 *                    │  VCamMicDev*（本库 = 业务层）
 *     本层：音源（库内合成音 / 音频文件解码）+ 音量与挂载策略
 *                    │  VCamMic*（设备层接口）
 *     Audio 库：描述符 + UAC 类请求 + 挂载/卸载 + 把 PCM 切 ISO 包推给驱动
 *                    │
 *               VCamBus 驱动
 *
 * 【本层不做驱动交互】没有描述符表、没有 IOCTL、没有事件线程与推流线程 —— 那些
 * 全在 Audio 库（audio-D.dll）。本层只负责"供数"：设备层每 1ms 通过
 * VCamMicSetPcmProvider 回调来取一包 PCM（S16 交错），本层按优先级产生：
 *     ① 宿主自己的 PCM 提供者（VCamMicDevSetPcmProvider）
 *     ② 音频文件（mic_source 解码 + 按设备格式重采样，读完循环）
 *     ③ 库内合成音（ToneHz>0 的正弦；否则静音）
 * 音量增益由设备层统一施加（VCamMicSetVolume），本层只转发 —— 与"设备只把宿主
 * 给的数据切包推给驱动"的摄像头模型一致。
 *
 * 设备形态、返回值约定见 SDK\Include\micdev.h。
 */
#include <windows.h>
#include <math.h>
#include <stdio.h>

#include "micdev.h"        /* 本库对外接口（业务层 API） */
#include "vcam_log.h"      /* VCamLogLine（与其它设备库共用） */
#include "vcam_audio.h"    /* 设备层：VCamMicAdd / SetPcmProvider / SetVolume … */
#include "mic_source.h"    /* 音频文件解码（业务层的事，不属设备层） */

#define MICDEV_MAX_SLOTS 16

typedef struct _MicDevSlot {
    int             used;
    ULONG           port;          /* 设备层回报的端口（0 = 本槽未挂载） */
    ULONG           rate, ch;      /* 设备格式（重采样文件音源 / 生成合成音用） */
    /* ---- 音源 ①：宿主直接提供（优先） ---- */
    VCAM_MICDEV_PCM_FN hostFn;
    void           *hostCtx;
    /* ---- 音源 ②：音频文件 ----
     * 【生命周期】开播（主机开流）瞬间才打开、从头播放；停播立即关闭。
     * filePath 记住当前音源，停播期间 src 恒为 NULL —— 绝不在停播状态下
     * 持有解码器/继续推进内容（旧行为：挂载即打开、一直持有，停播后下次
     * 开播从上次位置继续，等于"一直在不停的播放"）。 */
    MicSource      *src;           /* NULL = 无文件音源（推合成音/静音） */
    wchar_t         filePath[MAX_PATH];
    /* ---- 音源 ③：库内合成音 ---- */
    int             toneHz;
    int             tonePercent;
    double          phase;
    /* ---- 设备层状态回调链：开播/关播边沿驱动音源打开/关闭（MicDevStateCb）---- */
    VCAM_MIC_STATE_CB userStateCb;
    void           *userStateCtx;
} MicDevSlot;

static MicDevSlot       g_Slots[MICDEV_MAX_SLOTS];
static CRITICAL_SECTION g_cs;              /* 槽位表 */
static int              g_csInit = 0;
/* 音源单独一把锁：换文件（关掉旧解码器）与设备层取数线程读它必须互斥，
 * 否则会出现"取数线程正读、另一线程已释放"的悬空指针。与 g_cs 分开是为了不把
 * 1ms 一次的取数拖进槽位管理的锁竞争。 */
static CRITICAL_SECTION g_srcCs;
static int              g_srcCsInit = 0;

static void DevLock(void)
{
    if (!g_csInit) { InitializeCriticalSection(&g_cs); g_csInit = 1; }
    EnterCriticalSection(&g_cs);
}
static void DevUnlock(void) { LeaveCriticalSection(&g_cs); }

static void SrcLock(void)
{
    if (!g_srcCsInit) { InitializeCriticalSection(&g_srcCs); g_srcCsInit = 1; }
    EnterCriticalSection(&g_srcCs);
}
static void SrcUnlock(void) { LeaveCriticalSection(&g_srcCs); }

/* ---- 开播/关播边沿（设备层 StateCallback）：驱动音源文件的生命周期 ----
 * 【开播才开流】OPENED = 主机开了等时流：此刻才打开音源文件，从头开始播放；
 * 【停播即停】CLOSED = 主机关了流：立即关闭文件、停止供内容（推流线程本就
 *   随 streaming 停推），绝不带着打开的解码器空转 —— 旧行为是挂载即打开、
 *   一直持有，停播后内容位置继续向前，下次开播从半路接着播。 */
static void CALLBACK MicDevStateCb(ULONG port, int state, void *ctx)
{
    MicDevSlot *sl = (MicDevSlot *)ctx;
    if (sl == NULL || !sl->used) return;

    if (state == VCAM_MIC_STATE_OPENED) {
        if (sl->filePath[0] != L'\0' && sl->src == NULL) {
            MicSource *nu = MicSourceOpen(sl->filePath, (int)sl->rate, (int)sl->ch);
            SrcLock();
            sl->src = nu;
            SrcUnlock();
            VCamLogLine("[VCamMicDev] port=%lu 开播：打开音源文件%s（从头播放）",
                        port, (nu != NULL) ? L"" : L"失败→改推合成音/静音");
        }
    } else if (state == VCAM_MIC_STATE_CLOSED) {
        SrcLock();
        MicSource *old = sl->src;
        sl->src = NULL;
        SrcUnlock();
        if (old != NULL) {
            MicSourceClose(old);
            VCamLogLine("[VCamMicDev] port=%lu 停播：停止推流并关闭音源文件", port);
        }
    }

    /* 转发业务层自己的回调 */
    if (sl->userStateCb != NULL)
        sl->userStateCb(port, state, sl->userStateCtx);
}

static MicDevSlot *SlotFind(ULONG port)
{
    ULONG i;
    if (port == 0) return NULL;
    for (i = 0; i < MICDEV_MAX_SLOTS; i++)
        if (g_Slots[i].used && g_Slots[i].port == port) return &g_Slots[i];
    return NULL;
}

/* ---- 供数：设备层每 1ms 调一次（跑在设备层的推流线程上）----
 * 只"产生一包 PCM"，不施加音量增益（增益由设备层统一施加）。
 * 返回实际写入字节数；返回不足/0 时设备层会补静音（等时包必须满载）。 */
static int CALLBACK MicDevProvidePcm(void *ctx, unsigned char *dst, int bytes)
{
    MicDevSlot *sl = (MicDevSlot *)ctx;
    const ULONG ch        = (sl != NULL && sl->ch > 0) ? sl->ch : 1;
    const ULONG frameBytes = ch * 2;                /* 16bit 交错 */
    ULONG frames, i, c;
    double amp;

    if (sl == NULL || dst == NULL || bytes <= 0)
        return 0;

    /* ① 宿主自己的 PCM 提供者最优先（音源由上层统一解码 / 与视频同一时间轴） */
    if (sl->hostFn != NULL) {
        int n = sl->hostFn(sl->hostCtx, dst, bytes);
        if (n > 0)
            return n;
        /* 返回 0 = 本轮没数据 → 回落本层音源（与设备层"提供者返回 0 就静音"的
         * 约定不同：本层还有合成音/文件可放） */
    }

    /* ② 音频文件（已按本设备采样率/声道解码好） */
    if (sl->src != NULL) {
        int ok = 0;
        SrcLock();
        if (sl->src != NULL) ok = MicSourceRead(sl->src, dst, bytes);
        SrcUnlock();
        if (ok)
            return bytes;
    }

    /* ③ 库内合成音：正弦（toneHz>0）/ 静音 */
    amp = 0.0;
    if (sl->toneHz > 0 && sl->tonePercent > 0)
        amp = ((double)sl->tonePercent / 100.0) * 32767.0 * 0.5;

    frames = (ULONG)bytes / frameBytes;
    for (i = 0; i < frames; i++) {
        SHORT v = 0;
        if (amp > 0.0) {
            v = (SHORT)(amp * sin(sl->phase));
            sl->phase += 2.0 * 3.14159265358979323846 * (double)sl->toneHz / (double)sl->rate;
            if (sl->phase > 2.0 * 3.14159265358979323846)
                sl->phase -= 2.0 * 3.14159265358979323846;
        }
        for (c = 0; c < ch; c++) {
            dst[i * frameBytes + c * 2 + 0] = (UCHAR)(v & 0xFF);
            dst[i * frameBytes + c * 2 + 1] = (UCHAR)((v >> 8) & 0xFF);
        }
    }
    return (int)(frames * frameBytes);
}

/* ============================ 对外接口（业务层） ============================ */

LONG VCamMicDevAdd(const VCAM_MICDEV_DESC *desc, ULONG *outPort)
{
    VCAM_MICDEV_DESC d;
    VCAM_MIC_DESC    ad;          /* 设备层描述符 */
    MicDevSlot      *sl = NULL;
    ULONG            i, realPort = 0;
    LONG             r;

    memset(&d, 0, sizeof(d));
    if (desc != NULL) memcpy(&d, desc, sizeof(d));

    if (d.SampleRate == 0) d.SampleRate = 48000UL;
    if (d.Channels   == 0) d.Channels   = 1UL;
    if (d.Bits       == 0) d.Bits       = 16UL;
    if (d.TonePercent < 0)   d.TonePercent = 0;
    if (d.TonePercent > 100) d.TonePercent = 100;
    if (d.TonePercent == 0 && d.ToneHz == 0) d.TonePercent = 30;   /* 默认 30% */

    /* ① 先占本层槽位（音源状态都在这儿） */
    DevLock();
    if (d.Port != 0 && SlotFind(d.Port) != NULL) { DevUnlock(); return (LONG)0xC0000035; }
    for (i = 0; i < MICDEV_MAX_SLOTS; i++) {
        if (!g_Slots[i].used) { sl = &g_Slots[i]; break; }
    }
    if (sl == NULL) { DevUnlock(); return (LONG)0xC000009A; }
    memset(sl, 0, sizeof(*sl));
    sl->rate        = d.SampleRate;
    sl->ch          = d.Channels;
    sl->toneHz      = d.ToneHz;
    sl->tonePercent = d.TonePercent;
    sl->userStateCb  = d.StateCallback;
    sl->userStateCtx = d.CbCtx;
    DevUnlock();

    /* ② 交给设备层挂设备（描述符 / 类请求 / IOCTL 全在 Audio 库） */
    memset(&ad, 0, sizeof(ad));
    ad.Port          = d.Port;
    ad.Usb3          = d.Usb3;
    ad.SampleRate    = d.SampleRate;
    ad.Channels      = d.Channels;
    ad.Bits          = d.Bits;
    ad.IsoMode       = d.IsoMode;
    ad.Name          = d.Name;
    /* 状态回调走本层包装（开播/关播驱动音源文件打开/关闭），再转发业务层 */
    ad.StateCallback = MicDevStateCb;
    ad.CbCtx         = sl;
    ad.HasDeviceGuid = d.HasDeviceGuid;
    ad.DeviceGuid    = d.DeviceGuid;
    /* 初始音量透传：设备层要在挂载前写进 UAC 状态（主机只在枚举时读一次） */
    ad.HasVolumePercent = d.HasVolumePercent;
    ad.VolumePercent    = d.VolumePercent;

    r = VCamMicAdd(&ad, &realPort);
    if (r != 0 || realPort == 0) {
        DevLock();
        memset(sl, 0, sizeof(*sl));
        DevUnlock();
        VCamLogLine("[VCamMicDev] 设备层挂载失败 rc=0x%08lX", (unsigned long)r);
        return (r != 0) ? r : (LONG)0xC0000001;
    }

    /* ③ 登记端口，并把"供数"接到设备层 */
    DevLock();
    sl->port = realPort;
    sl->used = 1;
    DevUnlock();

    {
        const LONG rp = VCamMicSetPcmProvider(realPort, &MicDevProvidePcm, sl);
        if (rp != 0) {
            VCamLogLine("[VCamMicDev] port=%lu PCM 回调注册失败 rc=0x%08lX",
                        realPort, (unsigned long)rp);
            VCamMicRemove(realPort);
            DevLock();
            memset(sl, 0, sizeof(*sl));
            DevUnlock();
            return rp;
        }
    }

    if (outPort) *outPort = realPort;
    VCamLogLine("[VCamMicDev] port=%lu 已挂载 %luHz/%luch/16bit（音源：%s；设备层：Audio 库）",
                realPort, d.SampleRate, d.Channels,
                (d.ToneHz > 0) ? "库内合成音" : "静音（可用 SetFile / SetPcmProvider 换源）");
    return 0;
}

LONG VCamMicDevRemove(ULONG port)
{
    ULONG i;
    LONG  r;

    /* ① 先摘供数回调：设备层的推流线程不会再进本层（之后动槽位才安全）。
     *    一次拔多台时逐台摘；port=0 时把本层登记过的都摘掉。 */
    DevLock();
    {
        ULONG ports[MICDEV_MAX_SLOTS];
        int   n = 0;
        for (i = 0; i < MICDEV_MAX_SLOTS; i++) {
            if (g_Slots[i].used && (port == 0 || g_Slots[i].port == port))
                ports[n++] = g_Slots[i].port;
        }
        DevUnlock();
        for (i = 0; i < (ULONG)n; i++)
            VCamMicSetPcmProvider(ports[i], NULL, NULL);
    }

    /* ② 拆设备层：内部会停推流线程并等它结束（返回后不会再回调本层） */
    r = VCamMicRemove(port);

    /* ③ 设备层已停，再释放本层音源（文件解码器）并归还槽位 */
    DevLock();
    for (i = 0; i < MICDEV_MAX_SLOTS; i++) {
        if (g_Slots[i].used && (port == 0 || g_Slots[i].port == port)) {
            MicSource *old = g_Slots[i].src;
            if (old != NULL) {
                SrcLock();
                g_Slots[i].src = NULL;
                SrcUnlock();
                MicSourceClose(old);
            }
            memset(&g_Slots[i], 0, sizeof(g_Slots[i]));
        }
    }
    DevUnlock();
    return r;
}

LONG VCamMicDevIsStreaming(ULONG port)
{
    return VCamMicIsStreaming(port);          /* 主机是否在取流 —— 设备层的事 */
}

LONG VCamMicDevSetTone(ULONG port, int hz, int percent)
{
    MicDevSlot *sl;
    DevLock();
    sl = SlotFind(port);
    if (sl == NULL) { DevUnlock(); return (LONG)0xC000000D; }
    sl->toneHz      = hz;
    sl->tonePercent = (percent < 0) ? 0 : ((percent > 100) ? 100 : percent);
    DevUnlock();
    return 0;
}

LONG VCamMicDevSetFile(ULONG port, const wchar_t *path)
{
    MicDevSlot *sl;
    MicSource  *nu = NULL;
    LONG        rc = 0;
    const int   hasPath = (path != NULL && path[0] != L'\0');
    /* 【开播才开流】流没在跑时只记录路径、不打开文件（开播瞬间才打开，
     * 见 MicDevStateCb）；正在推流时的换文件才立即打开（热切换）。 */
    const int   streaming = (VCamMicIsStreaming(port) == 1);

    if (!hasPath) {
        DevLock();
        sl = SlotFind(port);
        if (sl == NULL) { DevUnlock(); return (LONG)0xC000000D; }
        sl->filePath[0] = L'\0';
        DevUnlock();
        return VCamMicDevSetTone(port, 0, 0);   /* 清路径 = 回到合成音/静音 */
    }

    DevLock();
    sl = SlotFind(port);
    if (sl == NULL) { DevUnlock(); return (LONG)0xC000000D; }
    wcsncpy(sl->filePath, path, MAX_PATH - 1);
    sl->filePath[MAX_PATH - 1] = L'\0';
    DevUnlock();

    if (streaming) {
        /* 热切换：立即打开并换上（打不开保持原音源不变） */
        nu = MicSourceOpen(path, (int)sl->rate, (int)sl->ch);
        if (nu != NULL) {
            MicSource *old;
            SrcLock();
            old = sl->src;
            sl->src = nu;
            SrcUnlock();
            if (old != NULL) MicSourceClose(old);
            VCamLogLine("[VCamMicDev] port=%lu 推流中切换音源文件（立即生效）", port);
        } else {
            rc = (LONG)0xC0000001;         /* 打不开：保持原音源不变 */
        }
    } else {
        /* 停播状态：关掉旧音源，路径已记录，开播瞬间自动打开（从头播放） */
        SrcLock();
        nu = sl->src;
        sl->src = NULL;
        SrcUnlock();
        if (nu != NULL) MicSourceClose(nu);
        VCamLogLine("[VCamMicDev] port=%lu 音源已记录（未开流，开播时打开）：%ls", port, path);
    }
    return rc;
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

/* 音量：增益由设备层施加（UAC SET_CUR 也归设备层），本层只转发。 */
LONG VCamMicDevSetVolume(ULONG port, int percent)
{
    return VCamMicSetVolume(port, percent);
}

LONG VCamMicDevSetVolumeCallback(ULONG port, VCAM_MICDEV_VOLUME_CB cb, void *ctx)
{
    return VCamMicSetVolumeCallback(port, cb, ctx);
}

LONG VCamMicDevGetVolume(ULONG port, int *percent)
{
    return VCamMicGetVolume(port, percent);
}

ULONG VCamMicDevBytesPerMs(ULONG port)
{
    return VCamMicBytesPerMs(port);
}

/* 宿主自己的 PCM 提供者：设了它，设备层取数时优先用它（见 MicDevProvidePcm）。 */
LONG VCamMicDevSetPcmProvider(ULONG port, VCAM_MICDEV_PCM_FN fn, void *ctx)
{
    MicDevSlot *sl;
    DevLock();
    sl = SlotFind(port);
    if (sl == NULL) { DevUnlock(); return (LONG)0xC000000D; }
    sl->hostFn  = fn;
    sl->hostCtx = ctx;
    DevUnlock();
    return 0;
}
