/* vcam_app_api.h —— VCamBus 1.0.18.82 应用层 USB 设备 API (USBIP 模式)
 * 用法：用户态应用 #include 此头即可通过 \\.\VCamBus 上的 5 个 IOCTL
 *       挂载/卸载任意 USB 设备（HID/CDC/MSC/vendor-class 等），
 *       不需要修改驱动源代码。
 *
 *       5 个原语：
 *         VcamAttach   —— 提交 USB 描述符 → 驱动在指定 Hub 上造 PDO，
 *                         PnP 加载匹配 class 驱动（hidusb/usbser/usbccgp…）
 *         VcamDetach   —— 拔下设备
 *         VcamGetEvent —— 取一条待处理事件（控制/OUT URB），可阻塞
 *         VcamReply    —— 应答对应 Seq 的事件（填数据 + USBD_STATUS）
 *         VcamPush     —— 主动往 IN 端点推数据（中断 IN/批量 IN）
 */
#ifndef VCAM_APP_API_H
#define VCAM_APP_API_H

#include <windows.h>
#include <winioctl.h>
#include <usb.h>   /* 来自 WinSDK 10 shared\usb.h，仅为 USB_*_DESCRIPTOR_TYPE 常量 */

#ifdef __cplusplus
extern "C" {
#endif

/* ---- IOCTL 码（与 driver.h 完全一致） ---- */
#define IOCTL_VCAM_APP_ATTACH     0x00222080UL
#define IOCTL_VCAM_APP_DETACH     0x00222084UL
#define IOCTL_VCAM_APP_GET_EVENT  0x00222088UL
#define IOCTL_VCAM_APP_REPLY      0x0022208CUL
#define IOCTL_VCAM_APP_PUSH       0x00222090UL

/* ---- 常量限制 ---- */
#define VCAM_APP_DATA_MAX         1024
#define VCAM_APP_CFG_MAX          2048
#define VCAM_APP_STR_MAX          254
#define VCAM_APP_STRING_MAX       8
#define VCAM_APP_DEVDESC_LEN      18

/* Strings[Index] 的保留值（>=0xF0）—— 用于非字符串（class-specific）
 * 描述符缓存（设备无关机制）。驱动在 Standard GET_DESCRIPTOR(类型type)
 * 时：先在 ATTACH 提交的 ConfigDesc 里按 bType 扫描（嵌入型），再查本
 * 缓存（外挂型），LangId 字段复用为"目标描述符 type"（typeTag）。这样
 * class 描述符请求不必转 GET_EVENT 事件（时延 + 竞态），且驱动内不出现
 * 任何具体设备类型的 type 常量。
 * 例：HID Report   Descriptor(0x22) = Index 0xFF + LangId 0x0022
 *     HID Physical Descriptor(0x23) = Index 0xFF + LangId 0x0023
 */
#define VCAM_APP_STRIDX_RESERVED        0xFF  /* 保留索引：class 描述符缓存 */
#define VCAM_APP_TYPEID_HID_REPORT      0x0022
#define VCAM_APP_TYPEID_HID_PHYSICAL    0x0023

/* ---- 事件 Kind ---- */
#define VCAM_APP_EVT_CTRL         1   /* class/vendor CTRL，Setup[8] 有效 */
#define VCAM_APP_EVT_DATA_OUT     2   /* 中断/批量 OUT 数据 */
#define VCAM_APP_EVT_ISO_FETCH    3   /* PULL 模式：驱动向调用方索取数据。
                                       * 事件数据 = VCAM_APP_ISO_FETCH_DATA，
                                       * 用 IOCTL_VCAM_APP_ISO_PROVIDE 交回。 */

/* ---- 等时数据模式（ATTACH 时由调用方在 VCAM_APP_DEVICE_CONFIG.IsoMode 选定）----
 *   PUSH：调用方按自己的节拍主动推（现行行为，默认值 0）
 *   PULL：驱动按 URB 到达向调用方【取】数据，节奏完全由主机 URB 驱动 ——
 *         没有背压 / BUSY / 定时等待，与 usbip-win 的 vhci 同构。
 * 取值与 driver.h 的 VCAM_ISO_MODE_* 一致。 */
#define VCAM_ISO_MODE_PUSH        0
#define VCAM_ISO_MODE_PULL        1

/* ---- 字符串描述符条目 ----
 * 注意：此处不使用 pack(1)。驱动侧 driver.h 没有显式 pack，
 *       MSVC x64 默认采用 8 字节自然对齐。用户态若强制 pack(1)
 *       会导致 STRING_ENTRY 末尾与 VCAM_APP_DEVICE_CONFIG 尾部
 *       padding 不一致 → DeviceDescLen/ConfigDescLen 等字段读取
 *       错位，Attach 返回 STATUS_INVALID_PARAMETER。
 */
typedef struct _VCAM_APP_STRING_ENTRY {
    USHORT LangId;
    USHORT DataLen;
    UCHAR  Index;
    UCHAR  Data[VCAM_APP_STR_MAX];
} VCAM_APP_STRING_ENTRY, *PVCAM_APP_STRING_ENTRY;

/* ATTACH 输入：完整 USB 描述符 */
typedef struct _VCAM_APP_DEVICE_CONFIG {
    ULONG  Port;                            /* 0=自动分配 */
    ULONG  HubType;                         /* 0=auto, 1=Hub20, 2=Hub30 */
    USHORT Vid;
    USHORT Pid;
    ULONG  DeviceDescLen;                   /* 必须 18 */
    ULONG  ConfigDescLen;                   /* 9..VCAM_APP_CFG_MAX */
    ULONG  StringCount;                     /* 0..VCAM_APP_STRING_MAX */
    ULONG  MaxTransferBytes;                /* 一次传输的最大字节数（设备无关） */
    ULONG  TransferPeriodUs;                /* 传输周期，微秒（设备无关） */
    ULONG  IsoMode;                         /* 0=PUSH（默认）, 1=PULL —— 见 driver.h */
    UCHAR  DeviceDesc[VCAM_APP_DEVDESC_LEN];
    UCHAR  ConfigDesc[VCAM_APP_CFG_MAX];
    VCAM_APP_STRING_ENTRY Strings[VCAM_APP_STRING_MAX];
    /* ---- 设备 GUID（协议 ≥ 2026-10-01，驱动 b97aa71 之后）----
     * 上层为每台【逻辑设备】固定一个 GUID（生成一次、长期不变），驱动拿它当设备
     * 实例 ID：重插 / 换端口 / 换 hub / 改配置都被 Windows 认作同一台设备，
     * 实例键复用、设置保留、不再产生幽灵节点。
     *   - 全零 GUID = "未提供"，驱动退回"时间戳随机实例 ID"的旧行为；
     *   - 【必须是结构体的最后一个成员】—— 驱动按 FIELD_OFFSET 判定旧/新协议
     *     （看 InLen 是否覆盖到本字段），位置错了会静默退回旧行为；
     *   - 加入后结构体大小 4184 -> 4200（VcamAttach 的 InLen 随 sizeof 自动变）。
     * 详情见 docs/GUID-上层接入指南.md。 */
    GUID   DeviceGuid;
} VCAM_APP_DEVICE_CONFIG, *PVCAM_APP_DEVICE_CONFIG;

/* 布局自检：DeviceGuid 必须在末尾且结构体大小恰为 4200。大小/偏移一旦漂移，
 * 驱动会按错位解析并可能返回 STATUS_INVALID_PARAMETER。 */
#if defined(__cplusplus)
static_assert(sizeof(VCAM_APP_DEVICE_CONFIG) == 4200, "VCAM_APP_DEVICE_CONFIG layout drift");
#elif defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L)
_Static_assert(sizeof(VCAM_APP_DEVICE_CONFIG) == 4200, "VCAM_APP_DEVICE_CONFIG layout drift");
#endif

/* ATTACH 输出（写在输入缓冲区头） */
typedef struct _VCAM_APP_ATTACH_RESULT {
    LONG   Result;                          /* NTSTATUS, 0=成功 */
    ULONG  Port;                            /* 实际分配端口 */
} VCAM_APP_ATTACH_RESULT, *PVCAM_APP_ATTACH_RESULT;

/* DETACH 输入 */
typedef struct _VCAM_APP_DETACH_INPUT {
    ULONG Port;
    ULONG HubType;
} VCAM_APP_DETACH_INPUT, *PVCAM_APP_DETACH_INPUT;

/* GET_EVENT 输出结构 */
typedef struct _VCAM_APP_EVENT {
    ULONG  Seq;
    ULONG  Kind;
    UCHAR  Setup[8];
    UCHAR  EpAddr;
    UCHAR  Reserved0;
    USHORT Reserved1;
    ULONG  DataLen;
    UCHAR  Data[VCAM_APP_DATA_MAX];
} VCAM_APP_EVENT, *PVCAM_APP_EVENT;

/* REPLY 输入 */
typedef struct _VCAM_APP_REPLY {
    ULONG  Port;
    ULONG  Seq;
    ULONG  UsbdStatus;                      /* 0=USBD_STATUS_SUCCESS */
    ULONG  DataLen;
    UCHAR  Data[VCAM_APP_DATA_MAX];
} VCAM_APP_REPLY, *PVCAM_APP_REPLY;

/* PUSH 输入 */
typedef struct _VCAM_APP_PUSH_INPUT {
    ULONG  Port;
    UCHAR  EpAddr;
    UCHAR  Reserved[3];
    ULONG  DataLen;
    UCHAR  Data[VCAM_APP_DATA_MAX];
} VCAM_APP_PUSH_INPUT, *PVCAM_APP_PUSH_INPUT;

/* ---- 打开/关闭 Bus 句柄 ---- */
static inline HANDLE OpenVcamBus(VOID)
{
    return CreateFileA("\\\\.\\VCamBus",
        GENERIC_READ | GENERIC_WRITE, 0, NULL,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
}
static inline VOID CloseVcamBus(HANDLE h) { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }

/* ---- 5 个 IOCTL 包装 ---- */
/* Attach：返回 NTSTATUS (long)；OutPort 可选（NULL 可） */
static inline LONG VcamAttach(HANDLE h, const VCAM_APP_DEVICE_CONFIG *cfg,
                              ULONG *outPort)
{
    union { VCAM_APP_DEVICE_CONFIG c; VCAM_APP_ATTACH_RESULT r; } buf;
    DWORD returned = 0; BOOL ok;
    memcpy(&buf.c, cfg, sizeof(VCAM_APP_DEVICE_CONFIG));
    ok = DeviceIoControl(h, IOCTL_VCAM_APP_ATTACH,
                         &buf, sizeof(buf.c),
                         &buf, sizeof(buf),
                         &returned, NULL);
    if (!ok) return (LONG)0xC0000001; /* 未预期失败 */
    if (outPort) *outPort = buf.r.Port;
    return buf.r.Result;
}

static inline LONG VcamDetach(HANDLE h, ULONG port)
{
    VCAM_APP_DETACH_INPUT in = { port, 0 };
    DWORD returned = 0;
    if (!DeviceIoControl(h, IOCTL_VCAM_APP_DETACH,
                         &in, sizeof(in), NULL, 0, &returned, NULL))
        return (LONG)0xC0000001;
    return 0;
}

/* 取事件：阻塞，直到有一个事件或句柄关闭；返回 0 成功。
 *   返回 0xC0000120 为 CANCELLED（程序正在退出）——上层当作正常。
 *
 *   1.0.18.111 注意：本接口【不携带 Port】，驱动只能取"链表上第一个
 *   AppDevice"的事件。多设备（多端口摄像头/多鼠标）时必须改用下面的
 *   VcamGetEventEx，否则第 2+ 台设备的事件无人应答 → 设备 Code 10。
 */
static inline LONG VcamGetEvent(HANDLE h, VCAM_APP_EVENT *evtOut)
{
    DWORD returned = 0;
    if (!DeviceIoControl(h, IOCTL_VCAM_APP_GET_EVENT,
                         NULL, 0,
                         evtOut, sizeof(VCAM_APP_EVENT),
                         &returned, NULL)) {
        DWORD e = GetLastError();
        if (e == ERROR_OPERATION_ABORTED) return (LONG)0xC0000120L;
        return (LONG)0xC0000001L;
    }
    return 0;
}

/* 1.0.18.111：取【指定端口设备】的事件（多设备唯一正确用法）。
 *   port = VCamCameraAdd/ATTACH 返回的实端口（1..16）；0 = 第一个设备
 *   （等价于 VcamGetEvent，仅供单设备/旧代码保留）。
 *   驱动侧按输入缓冲头 4 字节路由到该设备的事件队列（IOCTL_VCAM_APP_GET_EVENT
 *   为 METHOD_BUFFERED，输入 4 字节 + 输出 sizeof(VCAM_APP_EVENT) 共用同一
 *   SystemBuffer，驱动先读 Port 再写事件）。
 *   返回：0=取到一条事件；0xC0000120=CANCELLED（正在退出，上层当正常）；
 *        0xC0000001=失败或"空事件"（驱动返回字节数不足，上层应 Sleep 后重试，
 *        不要把未初始化的 evt 当事件应答——否则会忙循环 + 乱回 Seq）。
 */
static inline LONG VcamGetEventEx(HANDLE h, ULONG port, VCAM_APP_EVENT *evtOut)
{
    ULONG in = port;
    DWORD returned = 0;
    if (!DeviceIoControl(h, IOCTL_VCAM_APP_GET_EVENT,
                         &in, sizeof(in),
                         evtOut, sizeof(VCAM_APP_EVENT),
                         &returned, NULL)) {
        DWORD e = GetLastError();
        if (e == ERROR_OPERATION_ABORTED) return (LONG)0xC0000120L;
        return (LONG)0xC0000001L;
    }
    if (returned < sizeof(VCAM_APP_EVENT)) return (LONG)0xC0000001L;  /* 空事件 */
    return 0;
}

/* 应答事件：port 可为 0（第一个 AppDevice） */
static inline LONG VcamReply(HANDLE h, ULONG port, ULONG seq,
                             ULONG usbdStatus, const void *data, ULONG dataLen)
{
    VCAM_APP_REPLY r; DWORD returned = 0;
    if (dataLen > VCAM_APP_DATA_MAX) return (LONG)0xC000000DL;
    memset(&r, 0, sizeof(r));
    r.Port = port; r.Seq = seq; r.UsbdStatus = usbdStatus; r.DataLen = dataLen;
    if (dataLen) memcpy(r.Data, data, dataLen);
    if (!DeviceIoControl(h, IOCTL_VCAM_APP_REPLY,
                         &r, (DWORD)(sizeof(r) - VCAM_APP_DATA_MAX + dataLen),
                         NULL, 0, &returned, NULL))
        return (LONG)0xC0000001L;
    return 0;
}

/* 主动推 IN 端点数据：EpAddr = 0x81.. 等 */
static inline LONG VcamPush(HANDLE h, ULONG port, UCHAR epAddr,
                            const void *data, ULONG dataLen)
{
    VCAM_APP_PUSH_INPUT p; DWORD returned = 0;
    if (dataLen > VCAM_APP_DATA_MAX) return (LONG)0xC000000DL;
    memset(&p, 0, sizeof(p));
    p.Port = port; p.EpAddr = epAddr; p.DataLen = dataLen;
    if (dataLen) memcpy(p.Data, data, dataLen);
    if (!DeviceIoControl(h, IOCTL_VCAM_APP_PUSH,
                         &p, (DWORD)(sizeof(p) - VCAM_APP_DATA_MAX + dataLen),
                         NULL, 0, &returned, NULL))
        return (LONG)0xC0000001L;
    return 0;
}

#ifdef __cplusplus
}
#endif
#endif /* VCAM_APP_API_H */
