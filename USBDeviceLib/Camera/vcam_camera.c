/* vcam_camera.c —— 用户态 UVC 摄像头静态库实现（camera_static.lib）
 *
 * 从原 Camera\Source.c（VCamCamera.exe 命令行程序）库化：
 *   - CLI 参数解析移到 App\CameraApp（GUI+CLI 程序），本库只留核心能力
 *   - 多设备：内部 slot 表（port 1..16），每 slot 独立 bus 句柄 + 推帧线程
 *   - 删除路径统一：停线程 → REMOVE_DEVICE IOCTL → VcamDetach 兜底（不拉外部进程）
 *
 * 原理（app5 单模式，驱动 1.0.18.105）：
 *   (1) VcamAttach：提交 UVC 描述符（DeviceDesc + ConfigDesc + 字符串描述符），
 *       驱动在指定 Hub 上造 AppDevice PDO (Type=5)，usbccgp 拆分后
 *       usbvideo.sys 接管 MI_01。设备名经 Strings[Index=2](iProduct) 提交——
 *       老命令行 legacy 模式的名字由驱动 ADD_CAMERA 处理，app5 模式必须
 *       显式提交字符串描述符，否则 DShow/设备管理器显示名不生效
 *   (2) 推帧线程：每 1/Fps 秒经 IOCTL_VCAM_PUSH_FRAME (0x00222044) 推一帧
 *       YUY2 / MJPEG / H.264(1.0.18.108+) SMPTE 彩条（AutoBar 模式）；
 *       驱动把帧切 ISO 包 + UVC 2B Hdr。
 *       节拍用高精度可等待计时器 + QPC（GetTickCount+Sleep 的 15.6ms 粒度
 *       只能跑到 20~25fps，是 4K@30 帧率不稳的主因之一）；PUSH payload
 *       预分配复用（4K YUY2 帧 16.6MB，逐帧 HeapAlloc/HeapFree 引发抖动）
 *   (3) Remove：IOCTL_VCAM_REMOVE_DEVICE (0x220440) 摘链 + IoInvalidateDeviceRelations
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "vcam_app_api.h"      /* OpenVcamBus / VcamAttach / VcamDetach */
#include "uvc_tables.h"        /* BuildCfgHS/SS + FillSmpteColorBarsYUY2 + g_UvcDeviceHS/SS */
#include "mjpeg_encoder_ff.h"  /* MjpegEncoderOpen/Encode/Close（FFmpeg libavcodec） */
#include "h264_encoder_ff.h"   /* H264EncoderOpen/Encode/Close（FFmpeg libx264，Annex B） */
#include "uvc_control.h"       /* UVC 类请求应答（原在驱动 uvc_control.cpp，已下沉） */
#include "vcam_camera.h"
#include "vcam_log.h"          /* VCamLogLine：COMMIT 诊断日志 */

/* VCAM_FMT_*（SDK 编码：1=YUY2 2=MJPEG 3=H264 4=NV12 5=H265）
 * -> UVC_FMT_*（uvc_tables.h 描述符编码：0=YUY2 1=MJPEG 2=H264 4=NV12 5=H265）。
 * 两套编码数值不同，必须查表换算（早期只支持前三种时靠三元表达式硬编码）。 */
static ULONG UvcCfgFmtOf(ULONG f)
{
    if (f == VCAM_FMT_MJPEG) return UVC_FMT_MJPEG;
    if (f == VCAM_FMT_H264)  return UVC_FMT_H264;
    if (f == VCAM_FMT_NV12)  return UVC_FMT_NV12;
    if (f == VCAM_FMT_H265)  return UVC_FMT_H265;
    return UVC_FMT_YUY2;
}

/* IOCTL 码（对齐 driver.h 1.0.18.100+） */
#define IOCTL_VCAM_REMOVE_DEVICE 0x220440UL
#define IOCTL_VCAM_PUSH_FRAME    0x00222044UL
/* 1.0.18.109：查询主机协商选定的流格式（对齐 driver.h） */
#define IOCTL_VCAM_GET_STREAM_CFG 0x00222048UL

/* 通用 ISO IN 推送（对齐 driver.h）：不带视频语义字段，Data 变长 */
#define IOCTL_VCAM_APP_PUSH_ISO   0x00222094UL
/* 查询单个等时包的容量（对齐 driver.h） */
#define IOCTL_VCAM_GET_ISO_PKT_CAP 0x0022204CUL

/* 与 driver.h 的 VCAM_ISO_PUSH_INPUT 对齐（变长 Data 紧跟结构） */
typedef struct _VCAM_ISO_PUSH_INPUT {
    ULONG   Port;
    UCHAR   EpAddr;
    UCHAR   Reserved[3];
    ULONG   DataLen;
    UCHAR   Data[1];
} VCAM_ISO_PUSH_INPUT, *PVCAM_ISO_PUSH_INPUT;

typedef struct _VCAM_ISO_PKT_CAP {
    ULONG Port;
    ULONG PacketCap;
} VCAM_ISO_PKT_CAP;

/* PULL 模式（对齐 driver.h）：驱动发 VCAM_APP_EVT_ISO_FETCH 索取数据，
 * 本库切包后用 IOCTL_VCAM_APP_ISO_PROVIDE 交回（带 Seq 与那次索取配对）。 */
#define IOCTL_VCAM_APP_ISO_PROVIDE 0x00222098UL

typedef struct _VCAM_ISO_PROVIDE_INPUT {
    ULONG Port;
    ULONG Seq;          /* 与那次 ISO_FETCH 的 Seq 配对 */
    ULONG DataLen;      /* 已切好包的字节流长度 */
    UCHAR Data[1];
} VCAM_ISO_PROVIDE_INPUT, *PVCAM_ISO_PROVIDE_INPUT;

/* VCAM_APP_EVT_ISO_FETCH 事件携带的数据（驱动 -> 本库） */
typedef struct _VCAM_APP_ISO_FETCH_DATA {
    ULONG Port;
    ULONG Seq;
    ULONG Capacity;     /* 本次 URB 切包后可装字节数；给 0 字节 = 当前没数据 */
} VCAM_APP_ISO_FETCH_DATA, *PVCAM_APP_ISO_FETCH_DATA;

/* IOCTL_VCAM_GET_STREAM_CFG 输入输出结构（对齐 driver.h VCAM_STREAM_CFG）。
 * 这是【驱动私有】的 IOCTL 结构（含 Port 字段），与 SDK 头文件 vcam_camera.h
 * 里导出给应用层的 VCAM_STREAM_CFG（无 Port）区分开，避免同名冲突。
 * VCAM_FMT_* 帧格式常量统一由 SDK 头文件定义（单一来源），本文件不再重复
 * #define —— 否则同一翻译单元内宏重定义（C4005）。 */
typedef struct _VCAM_IOCTL_STREAM_CFG {
    ULONG   Port;
    ULONG   FormatIndex;
    ULONG   NumFormats;
    ULONG   Format;
    ULONG   Width;
    ULONG   Height;
    ULONG   Fps;
    ULONG   Streaming;
} VCAM_IOCTL_STREAM_CFG, *PVCAM_IOCTL_STREAM_CFG;

/* 1.0.18.109：查询主机当前 COMMIT 选定的流格式（EvtThread 早于定义处使用） */
static int QueryHostFormat(HANDLE hBus, ULONG port);

/* PUSH_FRAME 输入（变长 Data[]） */
typedef struct _VCAM_FRAME_PAYLOAD {
    ULONG Port;
    ULONG Format;
    ULONG Width;
    ULONG Height;
    ULONG Fps;
    ULONG DataLen;
    UCHAR Data[1];
} VCAM_FRAME_PAYLOAD, *PVCAM_FRAME_PAYLOAD;

/* REMOVE_DEVICE 输入 */
typedef struct _VCAM_REMOVE_INPUT {
    ULONG Port;
    ULONG HubType;
} VCAM_REMOVE_INPUT;

/* ---- 每摄像头运行时槽位（port 1..16 直索引） ---- */
typedef struct _CamSlot {
    int          used;
    ULONG        Port;
    ULONG        HubType;
    ULONG        W, H, Fps;
    int          AutoBar;
    int          Fmt;        /* VCAM_FMT_*：本槽位的格式（双格式下 = idx1） */
    int          Fmt2;       /* 双格式槽位 idx2 的 VCAM_FMT_*；0 = 单格式 */
    int          DualFmt;    /* 双格式槽位（idx1=Fmt + idx2=Fmt2） */
    volatile LONG ReqFmt;    /* 1.0.18.109：主机当前 COMMIT 选定的格式（动态切换） */
    volatile LONG ReqFmtIdx; /* 主机 COMMIT 选定的格式索引（由 UVC COMMIT 应答更新） */
    volatile LONG UvcPowerMode; /* UVC VC Video Power Mode（由类请求应答维护） */
    ULONG        IsoPktCap;  /* 单个等时包的容量（向驱动查询，0 = 尚未取到） */
    volatile LONG IsoFid;    /* UVC FID：每帧交替 0/1 */
    ULONG        Pts90;      /* 90kHz 时间戳：每帧累加 90000/Fps */
    ULONGLONG    LastFmtQueryMs; /* 1.0.18.110：上次查询主机格式的时刻（PushFrame 节流用） */
    volatile LONG quit;
    volatile LONG streaming;
    HANDLE       hBus;       /* PUSH / REMOVE 用 */
    HANDLE       hPush;      /* 彩条推帧线程 */
    UCHAR       *Pay;        /* API PushFrame 复用缓冲（sizeof+frameCap） */
    ULONG        PayCap;
    /* 1.0.18.106：状态通知（usbvideo 打开/关闭摄像头事件） */
    HANDLE       hEvt;        /* GetEvent/Reply 专用句柄（独立防互锁，同 mouse） */
    HANDLE       hEvtTh;      /* 事件应答线程 */
    volatile LONG curState;   /* VCAM_CAM_STATE_*，仅 EvtThread 改写 */
    volatile LONG stateSeen;  /* 已收到过至少一次 SET_INTERFACE 事件 */
    VCAM_CAMERA_STATE_CB stateCb;  /* 调用方回调（NULL=不通知） */
    void        *cbCtx;       /* 回调上下文 */
    /* 库内订阅者（源引擎 vcam_source）：与 stateCb 同源同事件，但独立于宿主
     * 在 VCAM_CAMERA_DESC 上那个唯一槽位，见 VCamSlotWatchState 注释。 */
    void (CALLBACK *WatchFn)(ULONG Port, LONG State, void *Ctx);
    void           *WatchCtx;
    /* PULL 模式：驱动按 URB 到达索取数据时，用下面这个回调向宿主取一帧
     * 原始编码数据（切包与提交仍在本库内做）。IsoMode 已在 ATTACH 时告知
     * 驱动；此处保存一份是为了 EvtThread 侧做二次确认。 */
    LONG                  IsoMode;
    VCAM_CAMERA_FETCH_CB  fetchCb;
    void                 *fetchCtx;
} CamSlot;

static CamSlot      g_Slots[17];   /* 0 弃用，1..16 */
static CRITICAL_SECTION g_Cs;
static int          g_CsInit = 0;

/* PULL 模式：EvtThread 收到驱动的 ISO_FETCH 后由它取帧并交回（定义在后） */
static void SlotHandleFetch(CamSlot *s, ULONG seq, ULONG capacity);

static void SlotLock(void)   { if (!g_CsInit) { InitializeCriticalSection(&g_Cs); g_CsInit = 1; } EnterCriticalSection(&g_Cs); }
static void SlotUnlock(void) { LeaveCriticalSection(&g_Cs); }

/* USB 字符串描述符条目：Data = bLength + bDescriptorType(3) + UTF-16LE 文本
 * （与鼠标库同款；驱动 GET_DESCRIPTOR(STRING) 按 Index 精确匹配直答） */
static void FillStringEntry(VCAM_APP_STRING_ENTRY *e, UCHAR index,
                            USHORT langId, const WCHAR *wsz)
{
    int wlen = (int)wcslen(wsz);
    int bytes = 2 + wlen * 2;
    e->Index = index; e->LangId = langId;
    if (bytes > VCAM_APP_STR_MAX) bytes = VCAM_APP_STR_MAX;
    e->DataLen = (USHORT)bytes;
    e->Data[0] = (UCHAR)bytes;
    e->Data[1] = 0x03;
    memcpy(e->Data + 2, wsz, bytes - 2);
}

/* IOCTL_VCAM_PUSH_FRAME：把帧拷进预分配 payload（payCap 头+数据容量）后下发。
 * 消除逐帧 HeapAlloc/HeapFree（4K YUY2 = 16.6MB/帧，是帧率抖动主因之一） */
static LONG DoPushFrame(HANDLE hBus, PVCAM_FRAME_PAYLOAD pay, ULONG payCap,
                        ULONG port, ULONG fmt, ULONG w, ULONG h, ULONG fps,
                        const UCHAR *data, ULONG dataBytes)
{
    if (pay == NULL || dataBytes == 0 ||
        dataBytes > payCap - (ULONG)(sizeof(VCAM_FRAME_PAYLOAD) - 1)) {
        return 0xC000000D;
    }
    pay->Port = port; pay->Format = fmt;
    pay->Width = w; pay->Height = h; pay->Fps = fps;
    pay->DataLen = dataBytes;
    memcpy(pay->Data, data, dataBytes);
    DWORD ret = 0;
    BOOL ok = DeviceIoControl(hBus, IOCTL_VCAM_PUSH_FRAME,
                              pay, sizeof(VCAM_FRAME_PAYLOAD) - 1 + dataBytes,
                              NULL, 0, &ret, NULL);
    // 返回真实 Win32 错误码（驱动 PendingBuffer 满时为 ERROR_BUSY=170），
    // 调用方据此区分"可重试"与"永久失败"，否则丢帧断 H.264 参考链→花屏。
    return ok ? 0 : (LONG)GetLastError();
}

/* ---- 一帧【切包后】的字节数上界 ----
 *
 * ATTACH 时交给驱动的 MaxTransferBytes 必须按它算，不能直接给裸帧长度：
 * 驱动是纯总线，它按 MaxTransferBytes 一次分配好槽位缓冲，之后每次推送
 * （PUSH_ISO / ISO_PROVIDE）收到的都是【已切包】的字节流，超过该容量就返回
 * STATUS_BUFFER_TOO_SMALL、整帧丢弃（上层现象：PushFrame 失败 + 完全不出图）。
 *
 * 而切包必然让字节数变大 —— 每个等时包前面都要带 UVC payload 头（首包 6 字节、
 * 其后 2 字节；Frame-Based 格式每包 6 字节）。于是：
 *   YUY2 的裸帧长度【恰好等于】上限 W*H*2，加头部后必然超限 → 100% 推不进去；
 *   MJPEG / H.264 帧长远小于 W*H，余量掩盖了这个问题，所以只有 YUY2 会暴露。
 *
 * 真正的包容量由主机按 dwMaxPayloadTransferSize 决定，ATTACH 时还不知道，
 * 所以按【最小可能的包容量】估最坏包数，余量宁大勿小（几个百分点的非分页池）。
 * 与 SlotSendFrameLocked 里 PayCap 的预留是同一套算法，那里也调用本函数。 */
#define VCAM_ISO_PKT_MIN    512UL   /* 保守的最小包容量 */
#define VCAM_ISO_HDR_MAX    6UL     /* 单个包的 payload 头最大字节数 */
static ULONG IsoPackedBytes(ULONG frameCap)
{
    ULONG pkts = frameCap / (VCAM_ISO_PKT_MIN - VCAM_ISO_HDR_MAX) + 2UL;
    ULONG need = frameCap + pkts * VCAM_ISO_HDR_MAX + 64UL;
    /* 与驱动 VCamIsoCtxInitPreset 的 32MB 上限对齐，别被它钳掉 */
    if (need > 32UL * 1024UL * 1024UL) need = 32UL * 1024UL * 1024UL;
    return need;
}

/* 向驱动查询"单个等时包的容量"。
 * 该值由主机栈按端点描述符决定（HS 5120 / SS 1024×3 burst），驱动收到 ISO URB
 * 后才有值。返回 0 = 还没收到（刚开流）。 */
static ULONG QueryIsoPktCap(HANDLE hBus, ULONG port)
{
    VCAM_ISO_PKT_CAP q;
    DWORD ret = 0;
    if (hBus == NULL || hBus == INVALID_HANDLE_VALUE || port == 0 || port > 16)
        return 0;
    memset(&q, 0, sizeof(q));
    q.Port = port;
    if (!DeviceIoControl(hBus, IOCTL_VCAM_GET_ISO_PKT_CAP,
                         &q, (DWORD)sizeof(q), &q, (DWORD)sizeof(q), &ret, NULL)) {
        return 0;
    }
    return q.PacketCap;
}

/* 通用 ISO IN 推送：上层先把一帧切成 N 个等时包（每包带 UVC payload 头），
 * 再经 IOCTL_VCAM_APP_PUSH_ISO 整段提交；驱动只按包容量搬运，不再合成头。 */
static LONG DoPushIso(HANDLE hBus, PVCAM_ISO_PUSH_INPUT pay, ULONG payCap,
                      ULONG port, UCHAR epAddr,
                      const UCHAR *frame, ULONG frameLen,
                      ULONG pktCap, int frameBased, UCHAR fid, ULONG pts90)
{
    ULONG headLen = (ULONG)(sizeof(VCAM_ISO_PUSH_INPUT) - 1);
    ULONG built;
    DWORD ret = 0;
    if (pay == NULL || frame == NULL || frameLen == 0) return 0xC000000D;
    if (payCap <= headLen) return 0xC000000D;

    built = UvcBuildIsoPackets(frame, frameLen, pktCap, frameBased, fid, pts90,
                               pay->Data, payCap - headLen);
    if (built == 0) return 0xC000000D;   /* 缓冲不足或参数非法 */

    pay->Port = port;
    pay->EpAddr = epAddr;
    pay->Reserved[0] = pay->Reserved[1] = pay->Reserved[2] = 0;
    pay->DataLen = built;
    if (!DeviceIoControl(hBus, IOCTL_VCAM_APP_PUSH_ISO,
                         pay, headLen + built, NULL, 0, &ret, NULL)) {
        return (LONG)GetLastError();
    }
    return 0;
}

/* PULL 模式：把切好的包流交回驱动（响应它那次 ISO_FETCH）。
 * 与 DoPushIso 的唯一区别是 IOCTL 与头部字段 —— 驱动侧两条路径最终都走
 * "入队 + 唤醒等时线程"，所以字节流格式完全相同，切包函数也共用。
 * frameLen = 0 表示"当前没数据"：照常提交（长度 0），驱动以空包完成本次
 * URB，画面保持 —— 不是错误路径。 */
static LONG DoProvideIso(HANDLE hBus, PVCAM_ISO_PROVIDE_INPUT pay, ULONG payCap,
                         ULONG port, ULONG seq,
                         const UCHAR *frame, ULONG frameLen,
                         ULONG pktCap, int frameBased, UCHAR fid, ULONG pts90)
{
    ULONG headLen = (ULONG)(sizeof(VCAM_ISO_PROVIDE_INPUT) - 1);
    ULONG built = 0;
    DWORD ret = 0;

    if (pay == NULL || payCap <= headLen) return 0xC000000D;

    if (frame != NULL && frameLen > 0) {
        built = UvcBuildIsoPackets(frame, frameLen, pktCap, frameBased, fid, pts90,
                                   pay->Data, payCap - headLen);
        /* 缓冲不足等切包失败：按"没数据"交回，而不是静默吞掉这帧 ——
         * 驱动以空包完成，下一轮 fetch 还会再来。 */
        if (built == 0) built = 0;
    }

    pay->Port    = port;
    pay->Seq     = seq;
    pay->DataLen = built;
    if (!DeviceIoControl(hBus, IOCTL_VCAM_APP_ISO_PROVIDE,
                         pay, headLen + built, NULL, 0, &ret, NULL)) {
        return (LONG)GetLastError();
    }
    return 0;
}

/* IOCTL_VCAM_REMOVE_DEVICE（驱动 1.0.18.97+） */
static LONG DoRemoveCameraIoctl(HANDLE hBus, ULONG port, ULONG hubType)
{
    VCAM_REMOVE_INPUT in;
    in.Port = port; in.HubType = hubType;
    DWORD ret = 0;
    BOOL ok = DeviceIoControl(hBus, IOCTL_VCAM_REMOVE_DEVICE,
                              &in, sizeof(in), NULL, 0, &ret, NULL);
    return ok ? 0 : 0xC0000001;
}

/* ---- 事件应答线程：监听 SET_INTERFACE 通知外部应用打开/关闭摄像头 ----
 * 独立 hEvt 句柄（与 PUSH 句柄分离，防 FILE_OBJECT 串行化互锁，同 mouse EvtThread）。
 * 处理：
 *   SET_INTERFACE (Setup[1]=0x0B)：alt(=Setup[2]) >=1 = OPENED，=0 = CLOSED
 *     先 VcamReply SUCCESS 解除驱动 PENDING，再触发调用方回调（仅状态变化时）
 *   其他 class CTRL（PROBE/COMMIT 等）/ DATA_OUT：Reply SUCCESS，避免事件队列
 *     积压卡死 usbvideo（usbvideo 不依赖应答内容，但要 IRP 完成） */
static DWORD WINAPI EvtThread(LPVOID param)
{
    CamSlot *s = (CamSlot *)param;
    VCAM_APP_EVENT evt;
    while (InterlockedCompareExchange(&s->quit, 0, 0) == 0) {
        /* 1.0.18.111：必须按端口取事件。旧 VcamGetEvent 不带 Port，驱动恒
         * 返回"链表上第一个 AppDevice"的事件 —— 多摄像头时本槽位（第 2+ 台）
         * 的事件永远取不到，SET_INTERFACE/Probe/Commit 等控制 URB 永久挂起
         * → usbvideo 启动失败 → 设备管理器 Code 10。 */
        LONG r = VcamGetEventEx(s->hEvt, s->Port, &evt);
        if (r == 0xC0000120L) break;      /* cancelled（正在退出） */
        if (r != 0) { Sleep(10); continue; }
        if (evt.Kind == VCAM_APP_EVT_CTRL) {
            if (evt.Setup[1] == 0x0B) {  /* SET_INTERFACE */
                UCHAR alt = evt.Setup[2];
                LONG newState = (alt >= 1) ? (LONG)VCAM_CAM_STATE_OPENED
                                            : (LONG)VCAM_CAM_STATE_CLOSED;
                /* 置位"收到过事件"：此后 Streaming 一律以本事件为准，不再信
                 * 驱动那个粘滞的 UvcStreaming 位（见 GetStreamCfg 末尾）。 */
                InterlockedExchange(&s->stateSeen, 1);
                /* 先应答驱动（解除 PENDING），再触发回调 */
                VcamReply(s->hEvt, s->Port, evt.Seq, 0 /* USBD_STATUS_SUCCESS */,
                          NULL, 0);
                /* 1.0.18.109 双格式：流刚打开时立刻同步一次主机选定的格式，
                 * 让首帧就是正确编码（COMMIT 一定发生在 SELECT_INTERFACE 之前）。 */
                if (newState == (LONG)VCAM_CAM_STATE_OPENED && s->DualFmt) {
                    int qf = QueryHostFormat(s->hEvt, s->Port);
                    if (qf != 0) InterlockedExchange(&s->ReqFmt, qf);
                }
                if (InterlockedExchange(&s->curState, newState) != newState) {
                    /* 库内订阅者优先：源引擎必须第一时间停/启推流，且它只
                     * 写两个原子量，不会拖慢 EvtThread。 */
                    if (s->WatchFn)
                        s->WatchFn(s->Port, newState, s->WatchCtx);
                    if (s->stateCb)
                        s->stateCb(s->Port, (VCAM_CAMERA_STATE)newState, s->cbCtx);
                }
            } else {
                /* 其它 class CTRL（UVC 的 PROBE/COMMIT、GET/SET ...）：
                 * 驱动已是纯总线、不含 UVC 语义，应答全部由 uvc_control.c 生成。
                 * 必须尽快 reply —— 控制 URB 挂起会卡住 usbvideo。 */
                UVC_STREAM_STATE st;
                UCHAR  reply[512];
                ULONG  outLen = 0;
                int    streamingOn = 0;
                int    fmtChanged = 0;

                /* 【必须先把主机下发的数据阶段拷进 reply】
                 * UvcVsControl 要从 Buffer 里读主机 COMMIT 的 bFormatIndex
                 * （uvc_control.c 的 SET_CUR 分支），从而决定双格式下到底推
                 * MJPEG 还是 H.264。原来直接把【未初始化的 reply】传进去，
                 * 读到的就是栈上的随机字节 —— ReqFmt 因此变成随机值：
                 * 有时被判成 H.264、有时退回 MJPEG。表现就是"主机选了 H.264
                 * 却不出图"和"播 MJPEG 时日志在讲 H.264"，且因为是随机值才会
                 * 偶尔碰对一次（播放几分钟只收到个位数帧）。
                 *
                 * 传给 uvc_control 的 BufferLength 也必须【按传输方向】给：
                 *   · 主机→设备（SET_CUR / COMMIT）：给实际下发的字节数；
                 *   · 设备→主机（GET_CUR 等）：给缓冲容量，让它填应答。
                 * 原来一律给 sizeof(reply)=512，SET_CUR 时会被当成"有 48 字节
                 * 完整结构"去解析。 */
                const int  hostToDev = ((evt.Setup[0] & 0x80) == 0);
                ULONG      inLen = 0;
                memset(reply, 0, sizeof(reply));
                if (hostToDev && evt.DataLen != 0) {
                    inLen = (evt.DataLen < sizeof(reply)) ? evt.DataLen
                                                          : (ULONG)sizeof(reply);
                    memcpy(reply, evt.Data, inLen);
                }

                st.Width  = s->W;
                st.Height = s->H;
                st.Fps    = s->Fps;
                /* 【双格式：idx1 的格式必须取描述符里的 s->Fmt，绝不能取上次协商
                 * 结果 ReqFmt】
                 * ReqFmt 的语义是"主机当前选定"的格式（可能是 idx1 也可能是 idx2）。
                 * 以前把它当 idx1 回喂给 FormatByIndex，会形成死循环：一旦某次
                 * COMMIT 选了 idx2，FormatByIndex(1) 就永远返回 idx2 的格式，
                 * 之后任何应用 COMMIT idx1 都切不回来 —— 现象就是"AMCap 播过
                 * H.265 之后，相机应用明明 COMMIT 了 idx1(NV12)，却仍按 H.265
                 * 出帧 → 相机打不开，日志一直显示选定格式 h.265"。 */
                st.Format = (ULONG)s->Fmt;
                st.FormatIndex = (ULONG)InterlockedCompareExchange(&s->ReqFmtIdx, 0, 0);
                st.DualFmt  = s->DualFmt;
                st.Format2  = (ULONG)s->Fmt2;
                st.PowerMode = (UCHAR)InterlockedCompareExchange(&s->UvcPowerMode, 0, 0);

                /* 【双格式诊断】只在 Debug 版记录，打印放到 UvcClassControlEx 之后
                 * （那时才是本次协商的结果）。一次开流只有几笔，不会刷屏。
                 * 用来区分三种情况：
                 *   DataLen=0            → 主机下发的数据阶段【根本没到本库】；
                 *   DataLen>0 且 idx=1   → 主机 COMMIT 的是 idx1（兼容腿）；
                 *   DataLen>0 且 idx=2   → 主机 COMMIT 的是 idx2（压缩腿）。 */
#if defined(_DEBUG)
                int   isVsCommit = 0;
                ULONG hostIdxDbg = 0;
                ULONG dataLenDbg = evt.DataLen;
                {
                    /* 只有【VS 接口的 SET_CUR + COMMIT】才算：VideoControl 那边的
                     * 请求（1~2 字节数据的 SET_CUR）里 selector 也常是 0x02，
                     * 只看 selector 会把它们误当成 VS COMMIT。
                     * 判据与 uvc_control.c 的 VS/VC 分流完全一致。 */
                    USHORT wIdx = (USHORT)(evt.Setup[4] | ((USHORT)evt.Setup[5] << 8));
                    const int isVs = ((wIdx >> 8) == 0x03) || ((wIdx & 0xFF) == 0x01);
                    isVsCommit = (hostToDev && isVs &&
                                  evt.Setup[1] == UVC_SET_CUR &&
                                  evt.Setup[3] == UVC_VS_COMMIT_CONTROL) ? 1 : 0;
                    hostIdxDbg = (inLen >= 3) ? (ULONG)reply[2] : 0u;
                }
#endif

                int rc = UvcClassControlEx(&st, evt.Setup, reply,
                                           hostToDev ? inLen : (ULONG)sizeof(reply),
                                           &outLen, &streamingOn, &fmtChanged);

                /* 回写应答过程中被更新的状态（Probe/Commit 会改格式索引） */
                InterlockedExchange(&s->UvcPowerMode, (LONG)st.PowerMode);
                if (st.FormatIndex != 0) {
                    /* 当前选定格式必须按【索引】推导，不能再写 st.Format —— 那是
                     * idx1 的格式（见上面 st.Format 的赋值说明）；写它就会把
                     * idx1/idx2 粘死在某一条腿上，之后再 COMMIT 也切不回来。 */
                    const ULONG sel = ((st.FormatIndex == 2) && s->DualFmt)
                                          ? (ULONG)s->Fmt2 : (ULONG)s->Fmt;
                    InterlockedExchange(&s->ReqFmtIdx, (LONG)st.FormatIndex);
                    InterlockedExchange(&s->ReqFmt,    (LONG)sel);
#if defined(_DEBUG)
                    if (isVsCommit) {
                        VCamLogLine("[VCamCam] port=%u COMMIT: DataLen=%u bFormatIndex=%u"
                                    " -> 选中 idx%u 格式=%u（idx1=%u idx2=%u dual=%d）",
                                    s->Port, dataLenDbg, hostIdxDbg,
                                    (ULONG)st.FormatIndex, sel,
                                    (ULONG)s->Fmt, (ULONG)s->Fmt2, s->DualFmt);
                    }
#endif
                }
                /* 双格式槽位：主机切换格式后立刻生效，否则会推错编码（黑屏） */
                if (fmtChanged && s->DualFmt && st.Format != 0)
                    InterlockedExchange(&s->ReqFmt, (LONG)st.Format);
                /* 流开关仍以 SET_INTERFACE 事件为准（见 VCamSlotWatchState 注释），
                 * COMMIT 的 streamingOn 这里不使用。 */
                (void)streamingOn;

                if (rc != 0) {
                    VcamReply(s->hEvt, s->Port, evt.Seq,
                              0x00000004UL /* STALL */, NULL, 0);
                } else if (outLen == 0) {
                    VcamReply(s->hEvt, s->Port, evt.Seq, 0, NULL, 0);
                } else {
                    VcamReply(s->hEvt, s->Port, evt.Seq, 0, reply, outLen);
                }
            }
        } else if (evt.Kind == VCAM_APP_EVT_DATA_OUT) {
            VcamReply(s->hEvt, s->Port, evt.Seq, 0, NULL, 0);
        } else if (evt.Kind == VCAM_APP_EVT_ISO_FETCH) {
            /* PULL 模式：驱动索取等时数据（见 driver.h VCAM_APP_EVT_ISO_FETCH）。
             * 【不要】VcamReply —— 数据要用 IOCTL_VCAM_APP_ISO_PROVIDE 交回，
             * 两者是不同的通道（reply 用于 CTRL/DATA_OUT 的应答）。 */
            if (evt.DataLen >= sizeof(VCAM_APP_ISO_FETCH_DATA)) {
                const VCAM_APP_ISO_FETCH_DATA *fd =
                    (const VCAM_APP_ISO_FETCH_DATA *)evt.Data;
                SlotHandleFetch(s, fd->Seq, fd->Capacity);
            }
        } else {
            VcamReply(s->hEvt, s->Port, evt.Seq, 0x00000004UL /* STALL */, NULL, 0);
        }
    }
    return 0;
}

/* ---- 库内状态订阅（源引擎 vcam_source 专用，不对外导出）----
 *
 * 为什么需要它：判断"主机已停止播放"的唯一可靠依据是 SET_INTERFACE(alt=0)
 * 事件，而这个事件此前只有宿主能通过 VCAM_CAMERA_DESC.StateCallback 拿到，
 * 且全库只有一个槽位（VNewCam 已占用它打日志）。
 * 不能用 VCamCameraGetStreamCfg().Streaming 代替：驱动的 UvcStreaming 只在
 * UVC COMMIT 时置 TRUE（uvc_control.cpp）、只在 ATTACH 时清 FALSE
 * （app_device.cpp），主机关闭流时无人清零 —— 它是"曾经开过"的粘滞位，
 * 轮询它永远等不到"停止"，源引擎会一直推下去。
 *
 * fn 运行在 EvtThread，必须 <100ms 返回（实现只写两个原子量）。
 * fn = NULL 表示退订。注册时会立刻以当前 curState 补调一次：订阅前主机
 * 已经开流的情况下不会再有新的 SET_INTERFACE 事件。
 */
void VCamSlotWatchState(ULONG port,
                        void (CALLBACK *fn)(ULONG Port, LONG State, void *Ctx),
                        void *ctx)
{
    CamSlot *s;
    LONG cur;

    if (port == 0 || port > 16) return;

    SlotLock();
    s = &g_Slots[port];
    cur = (LONG)InterlockedCompareExchange(&s->curState, 0, 0);
    s->WatchFn  = fn;
    s->WatchCtx = (fn != NULL) ? ctx : NULL;
    SlotUnlock();

    /* 锁外回调：fn 可能反过来调用本库的其它接口 */
    if (fn != NULL) fn(s->Port, cur, ctx);
}

/* ---- 1.0.18.109：查询主机当前 COMMIT 选定的流配置 ----
 * 双格式描述符声明了 idx1=MJPEG / idx2=H.264，主机只会按它最终 COMMIT 的
 * 那个格式去解码。推帧前必须向驱动回读真实选定值，推错编码 = 解码报错 = 黑屏。
 * 返回 TRUE 表示取回成功（out 已填充）。 */
/* 取主机当前选定的帧格式（VCAM_FMT_*）。
 *
 * 驱动已是纯总线，不再保存 UVC 协商结果 —— 主机选定的格式由本库在 UVC COMMIT
 * 应答时写入 ReqFmt（见 EvtThread），这里直接读本地，不再发
 * IOCTL_VCAM_GET_STREAM_CFG 去问驱动。
 * 返回 0 = 尚未协商或格式非法（调用方保持原格式不改）。 */
static int QueryHostFormat(HANDLE hBus, ULONG port)
{
    LONG f;
    (void)hBus;
    if (port == 0 || port > 16) return 0;
    f = InterlockedCompareExchange(&g_Slots[port].ReqFmt, 0, 0);
    if (f != VCAM_FMT_YUY2 && f != VCAM_FMT_MJPEG && f != VCAM_FMT_H264 &&
        f != VCAM_FMT_NV12 && f != VCAM_FMT_H265) {
        return 0;
    }
    return (int)f;
}

/* ---- 1.0.18.110：按时间节流刷新主机选定格式到 s->ReqFmt ----
 * 必须在持锁（SlotLock）时调用。
 * 背景：双格式 + AutoBar=0（应用层自己推帧）时没有推帧线程去刷 ReqFmt，
 * 它会一直停在 Add 时的初值（MJPEG）；一旦主机 COMMIT 了 idx2（H.264），
 * 应用层推的 H.264 数据就被打成 MJPEG 标签 → 主机解码失败 → 黑屏。
 * 所以 VCamCameraPushFrame 必须自己刷新。
 * 节流 250ms：30fps 下每 ~8 帧才一次 DeviceIoControl，开销可忽略；
 * 主机换格式到本库感知的窗口最多 250ms（约 8 帧），可接受。 */
#define VCAM_FMT_QUERY_INTERVAL_MS  250ULL
static void SlotRefreshHostFormat(CamSlot *s)
{
    ULONGLONG now;
    int qf;
    if (s == NULL || !s->DualFmt) return;
    now = GetTickCount64();
    if (now - s->LastFmtQueryMs < VCAM_FMT_QUERY_INTERVAL_MS) return;
    s->LastFmtQueryMs = now;
    qf = QueryHostFormat(s->hBus, s->Port);
    if (qf != 0) InterlockedExchange(&s->ReqFmt, qf);
}

/* 把 SMPTE 彩条按指定格式编码成单个静态访问单元，返回长度（0 = 失败）。
 * H.264 强制 IDR（带内联 SPS/PPS），主机任何时候起播都能立刻解码。 */
static ULONG EncodeColorBars(int fmt, ULONG W, ULONG H, ULONG Fps,
                             UCHAR *out, ULONG outCap)
{
    const SIZE_T yuy2Bytes = (SIZE_T)W * (SIZE_T)H * 2ULL;
    UCHAR *yuy2 = (UCHAR *)HeapAlloc(GetProcessHeap(), 0, yuy2Bytes);
    if (yuy2 == NULL) return 0;

    ULONG len = 0;
    void *enc = (fmt == VCAM_FMT_H264)
                    ? H264EncoderOpen(W, H, Fps, 0, 0, 0)
                    : MjpegEncoderOpen(W, H, 95);
    if (enc != NULL) {
        FillSmpteColorBarsYUY2(yuy2, W, H);
        len = (fmt == VCAM_FMT_H264)
            ? H264EncoderEncode(enc, yuy2, (ULONG)yuy2Bytes, out, outCap, 1)
            : MjpegEncoderEncode(enc, yuy2, (ULONG)yuy2Bytes, out, outCap);
        if (fmt == VCAM_FMT_H264) H264EncoderClose(enc);
        else                      MjpegEncoderClose(enc);
    }
    HeapFree(GetProcessHeap(), 0, yuy2);
    return len;
}

/* 生成（或重新生成）AutoBar 的静态访问单元。
 *   compLen  : idx1（s->Fmt）的访问单元长度；YUY2 时无意义（= frameBytes）
 *   h264Buf  : 双格式 idx2 的备用访问单元缓冲（可为 NULL = 没有）
 *   h264Len  : 备用腿的访问单元长度（0 = 没有/不该推）
 * 返回 0 成功，非 0 失败（调用方退出推帧线程）。
 *
 * 【为什么在"开流那一刻"才编码】主机每次接入都要能立刻解出画面 —— H.264 每
 * 次编码都是 IDR（带内联 SPS/PPS），所以恢复播放时重新编一份，等价于"这次
 * 播放从关键帧开始"。关流期间不推帧，也就不需要维持这份数据。 */
static int BuildAutoBarFrames(int fmt, int dualFmt, int fmt2,
                              ULONG W, ULONG H, ULONG Fps,
                              UCHAR *frameBuf, ULONG frameBytes, ULONG *compLen,
                              UCHAR *h264Buf, ULONG *h264Len)
{
    *h264Len = 0;
    if (fmt != VCAM_FMT_YUY2) {
        /* YUY2 彩条 → FFmpeg(libavcodec) 编一份静态访问单元，之后每帧推同一张。
         * H.264 强制 IDR（带内联 SPS/PPS），主机端任何时候起播都能立刻解码。 */
        *compLen = EncodeColorBars(fmt, W, H, Fps, frameBuf, frameBytes);
        if (*compLen == 0)
            return 1;
        /* 双格式：只在 idx2=H.264 时编一份备用（主机 COMMIT 选 idx2 就推它）。
         * MJPEG+H.265 那种 idx2 不准备备用份：H.265 编码器是 C++ 类，本文件（C）
         * 用不了；主机选 idx2 时该腿无帧，也好过喂错编码。 */
        if (dualFmt && fmt2 == VCAM_FMT_H264) {
            if (h264Buf == NULL)
                return 1;
            *h264Len = EncodeColorBars(VCAM_FMT_H264, W, H, Fps, h264Buf, frameBytes);
            if (*h264Len == 0)
                return 1;
        }
    } else {
        FillSmpteColorBarsYUY2(frameBuf, W, H);
        *compLen = frameBytes;
    }
    return 0;
}

/* ---- 彩条推帧线程（AutoBar 模式）----
 * YUY2：帧内容每 30 帧重填一次并在第 0 行写 64B 滚动 Y 值，避免静帧被判黑屏
 * MJPEG / H.264：Add 时把彩条编码成单个访问单元（H.264 强制 IDR 含 SPS/PPS，
 *                主机随时起播可解码），之后每帧推同一张（静态流）
 * 双格式：MJPEG / H.264 各编码一份，按主机 COMMIT 选定的 bFormatIndex 推送
 * 节拍：QPC 累计 + 高精度可等待计时器（回退普通 timer 自旋末段） */
static DWORD WINAPI PushFramesThread(LPVOID param)
{
    CamSlot *s = (CamSlot *)param;
    const ULONG W = s->W, H = s->H, Fps = s->Fps;
    const int   fmt = s->Fmt;
    const int   compressed = (fmt != VCAM_FMT_YUY2);
    /* YUY2 帧长 = W*H*2；MJPEG/H.264 帧长 = 编码输出（≤ W*H 上界） */
    const SIZE_T frameBytes = compressed ? ((SIZE_T)W * (SIZE_T)H)
                                         : ((SIZE_T)W * (SIZE_T)H * 2ULL);
    if (frameBytes == 0 || frameBytes > 512ULL * 1024ULL * 1024ULL) return 1;
    UCHAR *frameBuf = (UCHAR *)HeapAlloc(GetProcessHeap(), 0, frameBytes);
    if (frameBuf == NULL) return 1;
    /* PUSH payload 预分配复用（16.6MB/帧的逐帧分配会引发抖动） */
    const ULONG payCap = (ULONG)(sizeof(VCAM_FRAME_PAYLOAD) - 1 + frameBytes);
    PVCAM_FRAME_PAYLOAD pay = (PVCAM_FRAME_PAYLOAD)HeapAlloc(GetProcessHeap(), 0, payCap);
    if (pay == NULL) { HeapFree(GetProcessHeap(), 0, frameBuf); return 1; }

    /* 高精度计时器：WIN10 1803+ 支持 HIGH_RESOLUTION（普通 timer 仍有
     * ~1ms 粒度，比 Sleep 的 15.6ms 好得多）；两者都失败则纯自旋 */
    HANDLE hTimer = CreateWaitableTimerExW(NULL, NULL,
                        CREATE_WAITABLE_TIMER_MANUAL_RESET |
                        CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                        TIMER_ALL_ACCESS);
    if (hTimer == NULL)
        hTimer = CreateWaitableTimerW(NULL, TRUE, NULL);

    LARGE_INTEGER freq, next, now;
    QueryPerformanceFrequency(&freq);
    const LONG64 periodQpc = freq.QuadPart / Fps;   /* QPC ticks/帧（30fps=33.33ms） */
    ULONG compLen = 0;   /* MJPEG/H.264：编码一次得到的访问单元长度（静态流） */
    /* 1.0.18.109 双格式：另一路格式（H.264）的静态访问单元。
     * frameBuf 存 idx1（MJPEG，即 s->Fmt），h264Buf 存 idx2（H.264）。 */
    UCHAR *h264Buf = NULL;
    ULONG  h264Len = 0;

    /* 备用腿缓冲先分配（内容在开流时才编；见 BuildAutoBarFrames） */
    if (compressed && s->DualFmt && s->Fmt2 == VCAM_FMT_H264) {
        h264Buf = (UCHAR *)HeapAlloc(GetProcessHeap(), 0, frameBytes);
        if (h264Buf == NULL) {
            HeapFree(GetProcessHeap(), 0, pay);
            HeapFree(GetProcessHeap(), 0, frameBuf);
            return 1;
        }
    }

    ULONG frameNo = 0;
    int   open    = 0;                     /* 当前是否处于"应用已开播"状态 */
    QueryPerformanceCounter(&next);
    InterlockedExchange(&s->streaming, 0); /* 未开流不算"在推帧" */
    while (InterlockedCompareExchange(&s->quit, 0, 0) == 0) {
        /* 【等应用播放才推帧】主机把视频接口拉到 alt>=1（SET_INTERFACE）才算
         * 开播，状态由 EvtThread 写进 curState：
         *   播放 → OPENED → 推帧；
         *   暂停 / 停止 → 主机把 alt 切回 0 → CLOSED → 不推帧（也停掉节拍，
         *     恢复播放时重新对齐，不会补帧洪峰）；
         *   未打开（挂载后还没应用连） → 同样不推。
         * 这样挂载阶段一个 ISO IOCTL 都不发：设备加载不受干扰；没开播时也不
         * 会白烧 CPU 去编 4K 彩条。（DirectShow 的"暂停"和"停止"在 UVC 上都
         * 是 alt=0，库里只有 CLOSED/OPENED 两个状态，无法再细分。） */
        if ((LONG)InterlockedCompareExchange(&s->curState, 0, 0)
                != (LONG)VCAM_CAM_STATE_OPENED) {
            if (open) {
                open = 0;
                InterlockedExchange(&s->streaming, 0);
            }
            Sleep(20);
            continue;
        }
        if (!open) {
            /* 开播 / 恢复播放：重新生成静态访问单元（H.264 即 IDR，接入即可解），
             * 并把节拍对齐到当前时刻、帧序号归零 */
            if (BuildAutoBarFrames(fmt, s->DualFmt, s->Fmt2, W, H, Fps,
                                   frameBuf, (ULONG)frameBytes, &compLen,
                                   h264Buf, &h264Len) != 0) {
                break;                     /* 编码失败：退出线程（同旧行为） */
            }
            frameNo = 0;
            QueryPerformanceCounter(&next);
            open = 1;
            InterlockedExchange(&s->streaming, 1);
        }
        /* 1.0.18.109 双格式：每 8 帧（约 250ms）回读主机当前选定的格式。
         * 不能只在打开流时查一次 —— 主机可能在不重新 SELECT_INTERFACE 的
         * 情况下重新 COMMIT 换格式（相机应用里切分辨率/格式就是这么做的）。 */
        if (s->DualFmt && (frameNo % 8) == 0) {
            int qf = QueryHostFormat(s->hBus, s->Port);
            if (qf != 0) InterlockedExchange(&s->ReqFmt, qf);
        }
        int    pushFmt = fmt;
        UCHAR *pushBuf = frameBuf;
        ULONG  len     = compressed ? compLen : (ULONG)frameBytes;
        if (s->DualFmt) {
            pushFmt = (int)InterlockedCompareExchange(&s->ReqFmt, 0, 0);
            /* 只认本槽位声明的两路格式（idx1=fmt / idx2=s->Fmt2）；
             * 其它值（0 = 主机尚未 COMMIT）一律按 idx1 推。 */
            if (pushFmt != fmt && pushFmt != s->Fmt2) {
                pushFmt = fmt;   /* 查询未就绪 → 默认走 idx1 */
            }
            if (pushFmt == s->Fmt2 && h264Buf != NULL) {
                pushBuf = h264Buf;
                len     = h264Len;
            }
        }
        if (DoPushFrame(s->hBus, pay, payCap, s->Port,
                        (ULONG)pushFmt, W, H, Fps, pushBuf, len) != 0) break;
        frameNo++;
        /* YUY2 静帧防判黑（每 30 帧重填+滚动标记）；
         * MJPEG/H.264 按需求推静态流不重编码 */
        if (!compressed && (frameNo % 30) == 0) {
            FillSmpteColorBarsYUY2(frameBuf, W, H);
            for (ULONG i = 0; i < W * 2 && i < 64; i += 2) {
                frameBuf[i] = (UCHAR)((frameNo * 17u + i) & 0xFFu);
            }
        }
        /* 精确等待到下一帧节拍（落后超过一帧时重同步，不追帧） */
        next.QuadPart += periodQpc;
        for (;;) {
            QueryPerformanceCounter(&now);
            LONG64 remain = next.QuadPart - now.QuadPart;
            if (remain <= 0) {
                if (remain < -periodQpc) next.QuadPart = now.QuadPart;
                break;
            }
            if (hTimer != NULL) {
                LARGE_INTEGER due;
                due.QuadPart = -((remain * 10000000LL) / freq.QuadPart); /* 100ns 相对 */
                SetWaitableTimer(hTimer, &due, 0, NULL, NULL, FALSE);
                WaitForSingleObject(hTimer, INFINITE);
            } else {
                LONG64 remainMs = (remain * 1000LL) / freq.QuadPart;
                if (remainMs > 2) Sleep((DWORD)(remainMs - 1));
                /* 末段自旋（loop 重查 QPC） */
            }
        }
    }
    if (hTimer != NULL) CloseHandle(hTimer);
    if (h264Buf != NULL) HeapFree(GetProcessHeap(), 0, h264Buf);
    HeapFree(GetProcessHeap(), 0, pay);
    HeapFree(GetProcessHeap(), 0, frameBuf);
    InterlockedExchange(&s->streaming, 0);
    return 0;
}

/* ---- 停一个 slot：停推帧线程 + 停事件线程 → REMOVE IOCTL → VcamDetach 兜底 ----
 * 返回 0=完全成功；非 0=remove 阶段失败。
 * 不再拉起任何外部进程（devcon）兜底：它写死旧工作区路径、依赖 PATH，且按
 * 硬件 ID 通配删除会误伤同 VID 的其它摄像头。失败即如实返回，由调用方决定
 * 记日志还是提示用户在设备管理器移除。 */
/* 停止信号（不等待）：置 quit + 取消挂起的 GetEvent。
 * 与"等待收尾"拆开是为了多摄像头一起停时能【并行】等待 —— 原来逐个 SlotStop
 * 串行等（每台最多 2500ms 推帧线程 + 2000ms 事件线程），3 台就要 10 秒级，
 * 表现为"点关闭后进程很久才退出"。 */
static void SlotStopSignal(CamSlot *s)
{
    InterlockedExchange(&s->quit, 1);
    if (s->hEvt != NULL && s->hEvt != INVALID_HANDLE_VALUE)
        CancelIoEx(s->hEvt, NULL);
}

/* 收尾（等待线程退出 + 关句柄 + REMOVE IOCTL + 释放槽位）。
 * 调用前必须已发过 SlotStopSignal（或由下面的 SlotStop 代为发送）。 */
static LONG SlotStopFinish(CamSlot *s)
{
    LONG rmFail = 0;
    if (s->hPush != NULL) {
        WaitForSingleObject(s->hPush, 2500);
        CloseHandle(s->hPush);
        s->hPush = NULL;
    }
    /* 1.0.18.106：cancel 挂起的 GetEvent → 唤醒 EvtThread 退出 → join */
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
    if (DoRemoveCameraIoctl(s->hBus, s->Port, s->HubType) != 0) {
        rmFail = 1;
        if (VcamDetach(s->hBus, s->Port) != 0) rmFail = 2;  /* 两种都失败 */
    }
    CloseVcamBus(s->hBus);
    s->hBus = INVALID_HANDLE_VALUE;
    /* 摘订阅必须先于 used=0：Source 可能已被 CloseSource 释放，EvtThread
     * 再回调就是野指针。 */
    s->WatchFn  = NULL;
    s->WatchCtx = NULL;
    s->used = 0;
    if (s->Pay != NULL) { HeapFree(GetProcessHeap(), 0, s->Pay); s->Pay = NULL; s->PayCap = 0; }
    return rmFail;
}

/* 单槽位停止 = 发信号 + 立即收尾（单摄像头移除时用） */
static LONG SlotStop(CamSlot *s)
{
    SlotStopSignal(s);
    return SlotStopFinish(s);
}

/* ============================ 导出接口 ============================ */

LONG VCamCameraAdd(const VCAM_CAMERA_DESC *desc, ULONG *outPort)
{
    if (desc == NULL) return 0xC000000D;   /* STATUS_INVALID_PARAMETER */
    SlotLock();

    ULONG port = (ULONG)desc->Port;
    if (port > 16) { SlotUnlock(); return 0xC000000D; }

    CamSlot *s = (port == 0) ? NULL : &g_Slots[port];
    if (port != 0 && s->used) { SlotUnlock(); return 0xC0000035; }  /* 端口占用 */

    /* 默认值 & clamp（与驱动 VCamAppIoctlAttach 内部逻辑一致） */
    ULONG hubType = desc->Usb3 ? 2 : 1;
    ULONG w = (desc->Width  > 0) ? (ULONG)desc->Width  : (hubType == 2 ? 3840 : 1920);
    ULONG h = (desc->Height > 0) ? (ULONG)desc->Height : (hubType == 2 ? 2160 : 1080);
    ULONG f = (desc->Fps    > 0) ? (ULONG)desc->Fps    : 30;
    if (w < 160) w = 160; if (w > 7680) w = 7680;
    if (h < 120) h = 120; if (h > 4320) h = 4320;
    if (f < 1)   f = 1;   if (f > 240)  f = 240;
    if (w & 1UL) w--;
    if (h & 1UL) h--;
    /* desc->Format（见 vcam_camera.h）：
     *   0=YUY2  1=MJPEG  2=H.264(Annex-B)  4=NV12  5=H.265(HEVC，Annex-B 直通)
     *   3=旧双格式：idx1=MJPEG + idx2=H.264（保留，兼容旧的 "dual" 配置）
     *   6=H.264 + MJPEG / 7=H.265 + MJPEG：新双格式 —— idx1=压缩格式（默认腿）、
     *     idx2=MJPEG（需要的应用在格式列表里显式选它）。
     *     【兼容腿改用 MJPEG，不用 NV12】MJPEG 是压缩帧，主机按帧长/标记取数，
     *     不存在"未压缩格式行宽必须 256 对齐"的问题（NV12/YUY2 在 DShow/GraphEdit
     *     那条渲染路径上有这个约束：实测 NV12 1920x1080、640x480、YUY2 320x240
     *     画面逐行错位，而 1280x720 正常）。
     *     【注意】"哪些应用支持 / 不支持压缩格式"未做穷举验证，不作断言；
     *     唯一确定的机制是：不指定格式的应用默认取 idx1，压缩格式由主机 COMMIT
     *     显式选中。 */
    ULONG fmt  = VCAM_FMT_YUY2;   /* 本槽位格式；双格式下 = idx1 */
    ULONG fmt2 = 0;               /* 双格式 idx2 的格式；0 = 单格式 */
    switch (desc->Format) {
    case 1:  fmt = VCAM_FMT_MJPEG; break;
    case 2:  fmt = VCAM_FMT_H264;  break;
    case 3:  fmt = VCAM_FMT_MJPEG; fmt2 = VCAM_FMT_H264; break;
    case 4:  fmt = VCAM_FMT_NV12;  break;
    case 5:  fmt = VCAM_FMT_H265;  break;
    /* 新双格式 6 / 7：【idx1 = 压缩格式（H.264 / H.265），idx2 = MJPEG】。
     * 两路都写进描述符供主机协商：应用按自身解码能力挑选，能解压縮格式就选它，
     * 解不了就选 MJPEG。idx 顺序只决定"枚举时的先后 / 取默认那一路的取值"——
     * 要 H.264/H.265 排在最前，就把它放 idx1。
     * （旧双格式 3 保持 idx1=MJPEG 不变，兼容历史 "dual" 配置。） */
    case 6:  fmt = VCAM_FMT_H264; fmt2 = VCAM_FMT_MJPEG; break;
    case 7:  fmt = VCAM_FMT_H265; fmt2 = VCAM_FMT_MJPEG; break;
    default: fmt = VCAM_FMT_YUY2;  break;
    }
    const int dualFmt = (fmt2 != 0);
    /* 映射成 uvc_tables.h 的描述符格式码 */
    const ULONG cfgFmt  = UvcCfgFmtOf(fmt);
    const ULONG cfgFmt2 = UvcCfgFmtOf(fmt2);

    /* 设备名：app5 模式必须以字符串描述符提交（老 legacy 模式由驱动
     * ADD_CAMERA 处理 -name，app5 没有该路径）。默认名不含逗号
     * （ffmpeg dshow 按 -name 精确解析，逗号会截断名字）。 */
    WCHAR defName[80];
    const WCHAR *name = desc->Name;
    if (name == NULL || name[0] == L'\0') {
        _snwprintf_s(defName, _countof(defName), _TRUNCATE,
                     L"VCam Virtual Camera (%s %ux%u@%u)",
                     hubType == 2 ? L"USB3.0" : L"USB2.0", w, h, f);
        name = defName;
    }

    HANDLE hBus = OpenVcamBus();
    if (hBus == INVALID_HANDLE_VALUE) { SlotUnlock(); return 0xC0000001; }

    /* ATTACH：提交 UVC 描述符 */
    VCAM_APP_DEVICE_CONFIG ac;
    memset(&ac, 0, sizeof(ac));
    ac.Port = port;                  /* 0=驱动自动分配 */
    ac.HubType = hubType;
    ac.Vid = 0xBB10;
    ac.Pid = 0xCC10;
    ac.DeviceDescLen = VCAM_APP_DEVDESC_LEN;
    /* bcdUVC：0 / 未设 -> 1.50（与旧行为一致）；否则按 desc->UvcVersion
     * （100 = 1.00 / 110 = 1.10 / 150 = 1.50）。 */
    const ULONG uvcVer = (desc->UvcVersion == 100) ? 0x0100UL
                       : (desc->UvcVersion == 110) ? 0x0110UL
                       : (desc->UvcVersion == 150) ? 0x0150UL
                       : 0UL;                     /* 0 = 让构建函数用默认 1.50 */
    if (hubType == 2) {
        memcpy(ac.DeviceDesc, g_UvcDeviceSS, 18);
        ac.ConfigDescLen = dualFmt
            ? BuildCfgDualSS(ac.ConfigDesc, w, h, f, cfgFmt, cfgFmt2, uvcVer)
            : BuildCfgSS(ac.ConfigDesc, w, h, f, cfgFmt, uvcVer);
    } else {
        memcpy(ac.DeviceDesc, g_UvcDeviceHS, 18);
        ac.ConfigDescLen = dualFmt
            ? BuildCfgDualHS(ac.ConfigDesc, w, h, f, cfgFmt, cfgFmt2, uvcVer)
            : BuildCfgHS(ac.ConfigDesc, w, h, f, cfgFmt, uvcVer);
    }
    /* 描述符自检：把【实际写进描述符的】bcdUVC 回读打印（VC Header 从
     * offset 26 开始，bcdUVC 在 [29][30]，小端）。用来证明"配置 1.0 就真的
     * 是 1.0"，而不是只在参数里传了一手。 */
    VCamLogLine("[VCamCam] 描述符自检: dual=%d fmt=%lu/%lu len=%lu "
                "bcdUVC=0x%02X%02X（请求 0x%04X）",
                dualFmt, (unsigned long)cfgFmt, (unsigned long)cfgFmt2,
                (unsigned long)ac.ConfigDescLen,
                (unsigned)ac.ConfigDesc[30], (unsigned)ac.ConfigDesc[29],
                (unsigned)(uvcVer ? uvcVer : 0x0150UL));
    /* 设备无关传输参数：驱动不理解"格式/分辨率"，只需要一次传输的最大字节数
     * 和传输周期。按本设备的格式换算好给它（YUY2 每像素 2 字节，NV12 / H.265
     * 每像素 1.5 字节，MJPEG / H.264 按 W*H 取上界）。
     *
     * 【必须是切包后的上界】裸帧上限 + UVC payload 头开销 —— 否则 YUY2（帧长
     * 恰好等于 W*H*2）每一帧都会因超容量被驱动整帧拒绝，表现为"PushFrame 失败
     * + 完全不出图"。详见 IsoPackedBytes 的注释。 */
    ac.MaxTransferBytes = IsoPackedBytes(
        (fmt == VCAM_FMT_YUY2) ? (w * h * 2UL)
      : ((fmt == VCAM_FMT_NV12) ? (w * h * 3UL / 2UL) : (w * h)));
    ac.TransferPeriodUs = (f > 0) ? (1000000UL / (ULONG)f) : 33333UL;
    /* 数据模式（设备无关）：PULL 时驱动按 URB 到达向本库取数据。没有取帧
     * 回调就不能进 PULL —— 否则驱动一直索取而无人应答，流会彻底停住。 */
    ac.IsoMode = (desc->IsoMode == VCAM_ISO_MODE_PULL &&
                  desc->FetchCallback != NULL)
                     ? VCAM_ISO_MODE_PULL : VCAM_ISO_MODE_PUSH;
    /* 字符串描述符：0=LANGID 1=Mfg 2=iProduct(设备名，DShow 显示来源)。
     * 设备描述符 iManufacturer=1 / iProduct=2（uvc_tables.h 字节表）。 */
    ac.StringCount = 3;
    {
        VCAM_APP_STRING_ENTRY *e = &ac.Strings[0];
        e->Index = 0; e->LangId = 0x0409;
        e->DataLen = 4;
        e->Data[0] = 4; e->Data[1] = 3; e->Data[2] = 0x09; e->Data[3] = 0x04;
        FillStringEntry(&ac.Strings[1], 1, 0x0409, L"VCamProject");
        FillStringEntry(&ac.Strings[2], 2, 0x0409, name);
    }

    /* 设备 GUID：上层固定传入（HasDeviceGuid=1 且非全零）时驱动据此固定实例 ID，
     * 重插 / 改配置都认作同一台设备；未提供则保持全零，驱动退回随机的旧行为。 */
    if (desc->HasDeviceGuid)
        ac.DeviceGuid = desc->DeviceGuid;

    ULONG realPort = 0;
    LONG r = VcamAttach(hBus, &ac, &realPort);
    if (r != 0 || realPort == 0) {
        CloseVcamBus(hBus);
        SlotUnlock();
        return (r != 0) ? r : 0xC0000001;
    }
    if (port == 0) s = &g_Slots[realPort];   /* 自动分配端口后按实端口落位 */

    s->Port = realPort; s->HubType = hubType;
    s->W = w; s->H = h; s->Fps = f;
    s->AutoBar = desc->AutoBar;
    s->Fmt = (int)fmt;
    s->Fmt2 = (int)fmt2;
    s->DualFmt = dualFmt ? 1 : 0;
    /* 双格式：默认按 idx1 推，等主机 COMMIT 后再按实际选定值切换 */
    s->ReqFmt = (int)fmt;
    s->quit = 0; s->streaming = 0;
    s->hBus = hBus;
    s->used = 1;
    /* 1.0.18.106：状态回调 + 初始状态 CLOSED（attach 后尚未被消费） */
    s->stateCb = desc->StateCallback;
    s->cbCtx   = desc->CbCtx;
    s->curState  = (LONG)VCAM_CAM_STATE_CLOSED;
    s->stateSeen = 0;
    /* PULL 模式状态（与上面 ac.IsoMode 同一判断，保证"告知驱动的模式"和
     * "本库自己的行为"一定一致）。 */
    s->IsoMode = (desc->IsoMode == VCAM_ISO_MODE_PULL &&
                  desc->FetchCallback != NULL)
                     ? VCAM_ISO_MODE_PULL : VCAM_ISO_MODE_PUSH;
    s->fetchCb  = desc->FetchCallback;
    s->fetchCtx = desc->FetchCtx;
    /* 端口复用时必须清空上次的库内订阅：旧的 Source 已随 CloseSource 释放 */
    s->WatchFn  = NULL;
    s->WatchCtx = NULL;

    /* 1.0.18.106：独立 hEvt 句柄 + EvtThread 接收 SET_INTERFACE 等事件 */
    s->hEvt = OpenVcamBus();
    if (s->hEvt == INVALID_HANDLE_VALUE) {
        SlotStop(s);
        SlotUnlock();
        return 0xC0000001;
    }
    s->hEvtTh = CreateThread(NULL, 0, EvtThread, s, 0, NULL);
    if (s->hEvtTh == NULL) {
        SlotStop(s);
        SlotUnlock();
        return 0xC0000001;
    }

    if (s->AutoBar) {
        s->hPush = CreateThread(NULL, 0, PushFramesThread, s, 0, NULL);
        if (s->hPush == NULL) {          /* 线程失败不算 Add 失败，设备已枚举 */
            SlotStop(s);
            SlotUnlock();
            return 0xC0000001;
        }
    }
    SlotUnlock();
    if (outPort) *outPort = realPort;
    return 0;
}

LONG VCamCameraRemove(ULONG port)
{
    if (port > 16) return 0xC000000D;
    SlotLock();
    LONG anyFail = 0;
    if (port == 0) {
        /* 【两阶段】先给所有在用槽位发停止信号，再逐个收尾等待。
         * 原来"边发信号边等待"是串行的：每台最多等 推帧线程 2500ms + 事件线程
         * 2000ms，几台叠加就是十来秒 —— 表现为"点关闭后进程很久才退出"。
         * 并行发信号后总等待 ≈ max(单台)，与台数无关。 */
        ULONG ports[16];
        ULONG n = 0;
        for (ULONG i = 1; i <= 16; i++) {
            if (g_Slots[i].used) {
                SlotStopSignal(&g_Slots[i]);
                ports[n++] = i;
            }
        }
        for (ULONG k = 0; k < n; k++) {
            if (SlotStopFinish(&g_Slots[ports[k]]) != 0) anyFail = 1;
        }
    } else if (g_Slots[port].used) {
        if (SlotStop(&g_Slots[port]) != 0) anyFail = 1;
    }
    SlotUnlock();
    return anyFail ? 0xC0000001 : 0;
}

/* 一帧原始编码数据 → 切包 → 提交（PUSH / PULL 共用）。必须持 SlotLock 调用。
 *   mode = VCAM_ISO_MODE_PUSH → IOCTL_VCAM_APP_PUSH_ISO（上层主动推）
 *   mode = VCAM_ISO_MODE_PULL → IOCTL_VCAM_APP_ISO_PROVIDE（响应驱动索取，
 *                               provideSeq 与那次 ISO_FETCH 配对）
 * bytes = 0 只在 PULL 下合法：含义是"当前没数据"，驱动以空包完成本次 URB。 */
static LONG SlotSendFrameLocked(CamSlot *s, const UCHAR *frame, ULONG bytes,
                                LONG mode, ULONG provideSeq)
{
    /* 槽位级复用缓冲（首次调用分配）。
     * 缓冲里放的是【切包后】的数据 —— 每个等时包还要额外 2~6 字节 UVC payload
     * 头，必须预留这部分空间，否则大帧会因为缓冲没有余量而切包失败。
     * 预留量走 IsoPackedBytes（与 ATTACH 的 MaxTransferBytes 同一套算法），
     * 不再另按"每 1018 字节一个包"估算 —— 主机给的包容量可能远小于 1024，
     * 按 1018 估会不够。PUSH / PROVIDE 两个头部恰好同宽（12 字节），
     * 且同一槽位同一时刻只走其中一条，可共用这一块缓冲。 */
    if (s->Pay == NULL) {
        /* 与 ATTACH 的 MaxTransferBytes 用同一套估算（IsoPackedBytes），
         * 保证"本库切出来的字节流"一定能装进驱动那个槽位缓冲。 */
        SIZE_T frameCap = (SIZE_T)s->W * s->H * 2ULL;   /* YUY2 上界 ≥ 压缩帧上界 */
        ULONG  packed   = IsoPackedBytes(
            (frameCap > 32ULL * 1024ULL * 1024ULL) ? (32UL * 1024UL * 1024UL)
                                                   : (ULONG)frameCap);
        s->PayCap = (ULONG)(sizeof(VCAM_ISO_PUSH_INPUT) - 1) + packed;
        s->Pay = (UCHAR *)HeapAlloc(GetProcessHeap(), 0, s->PayCap);
        if (s->Pay == NULL) { s->PayCap = 0; return 0xC000009A; }
    }

    /* 1.0.18.110 双格式：自主刷新主机选定的格式（250ms 节流）。
     * AutoBar=0 时没有推帧线程帮忙刷 ReqFmt，不刷会永远停在 Add 时的初值
     * (MJPEG)，主机切到 idx2(H.264) 后 H.264 数据被打成 MJPEG 标签 → 黑屏。
     * 节流后 30fps 下每 ~8 帧才一次 DeviceIoControl，持锁内调用可接受。 */
    if (s->DualFmt) SlotRefreshHostFormat(s);

    /* PULL 且当前没数据：不用切包，直接交空包（驱动以空包完成本次 URB）。 */
    if (bytes == 0) {
        if (mode != VCAM_ISO_MODE_PULL) return 0xC000000D;
        return DoProvideIso(s->hBus, (PVCAM_ISO_PROVIDE_INPUT)s->Pay, s->PayCap,
                            s->Port, provideSeq, NULL, 0, 0, 0, 0, 0);
    }

    /* 主机选定的格式（双格式槽位按 COMMIT 结果，推错编码主机解不出）。
     * 【必须先定格式再校验长度】：双格式下 idx1 可能是 NV12、idx2 是
     * MJPEG/H.264/H.265，拿 idx1 的"定长"规则去卡 idx2 的压缩帧会把合法帧
     * 全部拒掉（表现为 PushFrame 恒失败、主机黑屏）。 */
    ULONG pushFmt = (ULONG)s->Fmt;
    if (s->DualFmt) {
        LONG rf = InterlockedCompareExchange(&s->ReqFmt, 0, 0);
        if (rf != 0) pushFmt = (ULONG)rf;
    }

    /* 负载长度校验（这是"一帧多大"的事实，不是 UVC 协议细节）
     * YUY2 / NV12 是定长未压缩帧：必须【恰好等于】W*H*2 / W*H*3/2；
     * MJPEG / H.264 / H.265 是可变长压缩帧：不超过 W*H 即可。 */
    if (pushFmt == VCAM_FMT_YUY2) {
        if (bytes != s->W * s->H * 2UL) return 0xC000000D;
    } else if (pushFmt == VCAM_FMT_NV12) {
        if (bytes != s->W * s->H * 3UL / 2UL) return 0xC000000D;
    } else {
        if (bytes > s->W * s->H) return 0xC000000D;
    }

    /* 等时包容量：优先用驱动上报的实际值（主机栈决定）；
     * 刚开流还没收到 ISO URB 时，按 Hub 类型用描述符里声明的值兜底
     * （Hub30/SS = 1024×3 burst = 3072，Hub20/HS = 5120）。 */
    ULONG pktCap = s->IsoPktCap;
    if (pktCap == 0) {
        pktCap = QueryIsoPktCap(s->hBus, s->Port);
        if (pktCap != 0) s->IsoPktCap = pktCap;
    }
    if (pktCap == 0) {
        pktCap = (s->HubType == 2) ? 3072UL : 5120UL;
    }

    /* FID 每帧交替；PTS 按帧率累加（90kHz，与 Probe 的 dwClockFrequency 一致）。
     * PUSH / PULL 共用这一套状态：PULL 下节奏由 URB 驱动，PTS 仍按帧率递增，
     * 与 PUSH 行为一致（宿主无需关心这两个字段）。 */
    UCHAR fid   = (UCHAR)(InterlockedCompareExchange(&s->IsoFid, 0, 0) & 1);
    ULONG pts90 = s->Pts90;
    if (s->Fps > 0) s->Pts90 += 90000UL / s->Fps;
    InterlockedExchange(&s->IsoFid, (LONG)(fid ? 0 : 1));

    if (mode == VCAM_ISO_MODE_PULL) {
        return DoProvideIso(s->hBus, (PVCAM_ISO_PROVIDE_INPUT)s->Pay, s->PayCap,
                            s->Port, provideSeq, frame, bytes, pktCap,
                            (pushFmt == VCAM_FMT_H264 || pushFmt == VCAM_FMT_H265), fid, pts90);
    }
    /* frameBased：帧基格式（H.264 / H.265）的【每个】payload 头都要带 PTS；
     * 未压缩（YUY2/NV12）与 MJPEG 不带。
     * 原来这里只判了 H.264 —— H.265 走 PUSH 模式（默认）时每个包少写 PTS，
     * 严格解析 UVC 头的主机（usbvideo / MediaFoundation）会认不出帧，
     * 现象就是"H.264 正常出图、H.265 无图"。PULL 那条分支一直是对的。 */
    return DoPushIso(s->hBus, (PVCAM_ISO_PUSH_INPUT)s->Pay, s->PayCap,
                     s->Port, 0x82 /* VS ISO IN */,
                     frame, bytes, pktCap,
                     (pushFmt == VCAM_FMT_H264 || pushFmt == VCAM_FMT_H265), fid, pts90);
}

LONG VCamCameraPushFrame(ULONG port, const void *frame, ULONG bytes)
{
    LONG r;
    CamSlot *s;

    if (port == 0 || port > 16 || frame == NULL || bytes == 0) return 0xC000000D;
    SlotLock();
    s = &g_Slots[port];
    if (!s->used) { SlotUnlock(); return 0xC000000D; }

    r = SlotSendFrameLocked(s, (const UCHAR *)frame, bytes, VCAM_ISO_MODE_PUSH, 0);
    SlotUnlock();
    return r;
}

/* PULL 模式：驱动发 ISO_FETCH 索取数据（事件数据 = Port/Seq/Capacity）。
 * 由 EvtThread 调用：向宿主要一帧原始编码数据，切包后用 ISO_PROVIDE 交回。
 * 宿主没数据（bytes=0）就交空包 —— 驱动照常完成本次 URB，画面保持不黑屏。
 *
 * 持锁范围：取帧回调【在锁外】调用。回调是宿主代码，它可能反过来调本库的
 * 其它接口，持库锁调用会放大死锁面；而切包与提交必须在锁内（要用槽位的
 * 复用缓冲与 FID/PTS 状态）。 */
static void SlotHandleFetch(CamSlot *s, ULONG seq, ULONG capacity)
{
    const void *frame = NULL;
    ULONG bytes = 0;

    if (s->fetchCb != NULL) {
        LONG rc = s->fetchCb(s->Port, capacity, &frame, &bytes, s->fetchCtx);
        if (rc != 0) { frame = NULL; bytes = 0; }
    }

    SlotLock();
    if (s->used && s->IsoMode == VCAM_ISO_MODE_PULL) {
        (VOID)SlotSendFrameLocked(s, (const UCHAR *)frame, bytes,
                                  VCAM_ISO_MODE_PULL, seq);
    }
    SlotUnlock();
}

/* 1.0.18.110：向应用层回读主机当前协商选定的流配置。
 * 双格式（Format=3）下应用层必须按 cfg->Format 编码帧 —— 库只给 payload 打
 * 格式标签、不做转码，推错编码主机必然解码失败（黑屏）。 */
LONG VCamCameraGetStreamCfg(ULONG port, VCAM_STREAM_CFG *cfg)
{
    CamSlot *s;

    if (port == 0 || port > 16 || cfg == NULL) return 0xC000000D;
    SlotLock();
    s = &g_Slots[port];
    if (!s->used) { SlotUnlock(); return 0xC000000D; }

    /* 先用槽位默认值填充：驱动查询失败时调用方至少拿到一组可用配置 */
    memset(cfg, 0, sizeof(*cfg));
    cfg->Format      = (ULONG)s->Fmt;
    cfg->NumFormats  = s->DualFmt ? 2UL : 1UL;
    cfg->FormatIndex = 1;
    cfg->Width       = s->W;
    cfg->Height      = s->H;
    cfg->Fps         = s->Fps;
    cfg->Streaming   = (ULONG)InterlockedCompareExchange(&s->streaming, 0, 0);

    /* 格式与格式索引：驱动已是纯总线、不再保存 UVC 协商结果，这里直接取本库
     * 在 UVC COMMIT 应答时维护的值（见 EvtThread 里的 UvcClassControlEx）。
     * 不再发 IOCTL_VCAM_GET_STREAM_CFG 去问驱动。 */
    {
        LONG f = InterlockedCompareExchange(&s->ReqFmt, 0, 0);
        if (f == VCAM_FMT_YUY2 || f == VCAM_FMT_MJPEG || f == VCAM_FMT_H264 ||
            f == VCAM_FMT_NV12 || f == VCAM_FMT_H265) {
            cfg->Format = (ULONG)f;
        }
        LONG idx = InterlockedCompareExchange(&s->ReqFmtIdx, 0, 0);
        if (idx > 0) cfg->FormatIndex = (ULONG)idx;
    }

    /* 修正 Streaming：驱动 UvcStreaming 是粘滞位 —— 只在 UVC COMMIT 时置 1
     * （uvc_control.cpp）、只在 ATTACH 时清 0（app_device.cpp），主机关闭流
     * （SET_INTERFACE alt=0）时没有任何代码清它，所以直接采信会永远"在播"。
     * 收到过 SET_INTERFACE 事件之后一律以事件为准，让本字段真正表示"正在播"。 */
    if (InterlockedCompareExchange(&s->stateSeen, 0, 0) != 0 &&
        InterlockedCompareExchange(&s->curState, 0, 0) == (LONG)VCAM_CAM_STATE_CLOSED) {
        cfg->Streaming = 0;
    }

    /* 顺带同步给推帧路径：应用层刚查过，PushFrame 的节流窗口可跳过这次。 */
    if (s->DualFmt) {
        InterlockedExchange(&s->ReqFmt, (LONG)cfg->Format);
        s->LastFmtQueryMs = GetTickCount64();
    }
    SlotUnlock();
    return 0;
}

ULONG VCamCameraFrameBytes(ULONG port)
{
    if (port == 0 || port > 16) return 0;
    SlotLock();
    ULONG n = 0;
    if (g_Slots[port].used) {
        const ULONG fw = g_Slots[port].W, fh = g_Slots[port].H;
        n = (g_Slots[port].Fmt == VCAM_FMT_YUY2) ? (fw * fh * 2UL)        /* YUY2 */
          : ((g_Slots[port].Fmt == VCAM_FMT_NV12) ? (fw * fh * 3UL / 2UL) /* NV12 4:2:0 */
                                                  : (fw * fh));           /* MJPEG/H.264/H.265 */
    }
    SlotUnlock();
    return n;
}

LONG VCamCameraIsStreaming(ULONG port)
{
    if (port == 0 || port > 16) return -1;
    SlotLock();
    LONG r = g_Slots[port].used ? (LONG)g_Slots[port].streaming : -1;
    SlotUnlock();
    return r;
}
