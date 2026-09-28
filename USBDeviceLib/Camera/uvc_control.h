/* uvc_control.h —— 用户态 UVC 类请求应答（Camera 库内部头）
 *
 * 迁移自驱动 BusDriver/uvc_desc.h：驱动要变成"与设备无关的纯 USB 总线"，
 * 所有 UVC 语义（Probe/Commit、GET/SET CUR·MIN·MAX·LEN·INFO·DEF、VC 电源模式）
 * 都不再留在驱动里，改由上层应答。
 *
 * 第 0 步：只落地不启用 —— 驱动仍自己应答 CLASS_INTERFACE，这里的代码
 *          只是把逻辑搬过来并编译通过。
 * 第 1 步：驱动改为转发后，由 vcam_camera.c 的 EvtThread 调用 UvcClassControl()。
 */
#pragma once

#include <windows.h>

/* UVC 类请求码（USB Video Class 1.5） */
#define UVC_SET_CUR                     0x01
#define UVC_GET_CUR                     0x81
#define UVC_GET_MIN                     0x82
#define UVC_GET_MAX                     0x83
#define UVC_GET_RES                     0x84
#define UVC_GET_LEN                     0x85
#define UVC_GET_INFO                    0x86
#define UVC_GET_DEF                     0x87

/* VS 控制选择器（VideoStreaming 接口） */
#define UVC_VS_PROBE_CONTROL            0x01
#define UVC_VS_COMMIT_CONTROL           0x02

/* VC 控制选择器（VideoControl 接口） */
#define UVC_VC_VIDEO_POWER_MODE_CONTROL 0x01

/* Probe/Commit 结构（UVC 1.5，48 字节，逐字节对齐）
 *
 * 要点：dwClockFrequency 声明 PTS/SCR 的单位（Hz）。UVC 里恒为 90000，
 * 上层写进 ISO payload 头的时间戳也必须按 90kHz 计算，两者必须一致。
 * 注：原驱动这里填过 1，会让按该字段换算时间戳的主机侧拿到荒谬结果。
 */
#pragma pack(push, 1)
typedef struct _UVC_STREAMING_CONTROL {
    USHORT bmHint;
    UCHAR  bFormatIndex;
    UCHAR  bFrameIndex;
    ULONG  dwFrameInterval;
    USHORT wKeyFrameRate;
    USHORT wPFrameRate;
    USHORT wCompQuality;
    USHORT wCompWindowSize;
    USHORT wDelay;
    ULONG  dwMaxVideoFrameSize;
    ULONG  dwMaxPayloadTransferSize;
    ULONG  dwClockFrequency;
    UCHAR  bmFramingInfo;
    UCHAR  bPreferedVersion;
    UCHAR  bMinVersion;
    UCHAR  bMaxVersion;
    UCHAR  bUsage;
    UCHAR  bBitDepthLuma;
    UCHAR  bmSettings;
    UCHAR  bMaxNumberOfRefFramesPlus1;
    USHORT bmRateControlModes;
    ULONG  bmLayoutPerStream;
    ULONG  bmReserved;
} UVC_STREAMING_CONTROL, *PUVC_STREAMING_CONTROL;
#pragma pack(pop)

#ifndef UVC_STREAMING_CONTROL_LEN_15
/* uvc_tables.h 里已有同名宏（值同为 48），这里做保护避免 C4005 重定义 */
#define UVC_STREAMING_CONTROL_LEN_15    ((ULONG)sizeof(UVC_STREAMING_CONTROL))  /* 48 */
#endif

/* 8 字节 SETUP 包内的字段偏移（USB 标准） */
#define SETUP_BREQUEST      1
#define SETUP_WVALUE_LO     2
#define SETUP_WVALUE_HI     3
#define SETUP_WINDEX_LO     4
#define SETUP_WINDEX_HI     5
#define SETUP_WLENGTH_LO    6
#define SETUP_WLENGTH_HI    7

/* VS 类请求应答需要的设备状态。由 CamSlot 逐个字段填好后传入，
 * 目的是让本模块不依赖库内任何具体结构（便于单独测试）。 */
typedef struct _UVC_STREAM_STATE {
    ULONG Width;
    ULONG Height;
    ULONG Fps;
    ULONG Format;            /* VCAM_FMT_*：1=YUY2 2=MJPEG 3=H.264 4=NV12 5=H.265
                              * 双格式槽位下 = idx1 的格式 */
    ULONG Format2;           /* 双格式槽位 idx2 的 VCAM_FMT_*；0 = 单格式 */
    ULONG FormatIndex;       /* 主机当前 COMMIT 选定的格式索引 */
    int   DualFmt;           /* 双格式槽位：idx1=Format、idx2=Format2 */
    UCHAR PowerMode;         /* VC Video Power Mode 当前值 */
} UVC_STREAM_STATE, *PUVC_STREAM_STATE;

/* CLASS_INTERFACE 请求的入口：解析 setup + 数据阶段，填充应答。
 *
 * Setup        : 8 字节 SETUP 包（IN/OUT、bRequest、wValue、wIndex、wLength）
 * Buffer       : 数据阶段缓冲（OUT 请求时含主机下发的数据）
 * BufferLength : Buffer 可用长度
 * OutLength    : 出参，应答要回给主机的字节数（0 = 无数据阶段）
 *
 * 返回：0 = 成功；非 0 = 让驱动 STALL 该请求（这里统一返回 0，由调用方决定）。
 */
int UvcClassControl(UVC_STREAM_STATE *St,
                    const UCHAR Setup[8],
                    UCHAR *Buffer,
                    ULONG BufferLength,
                    ULONG *OutLength);

/* COMMIT 之后调用方需要知道"流是否打开 / 格式是否切换"，由这两个出参带回 */
int UvcClassControlEx(UVC_STREAM_STATE *St,
                      const UCHAR Setup[8],
                      UCHAR *Buffer,
                      ULONG BufferLength,
                      ULONG *OutLength,
                      int *StreamingOn,      /* 收到 VS_COMMIT 的 SET_CUR 时置 1 */
                      int *FormatChanged);   /* 格式索引与之前不同时置 1 */

/* 把一帧切成 N 个等时包，每个包前面带 UVC payload header。
 *
 * 驱动已是纯总线、不理解数据：它只按 URB 里单个包的容量把字节流切开填进去。
 * 所以"每包一份 header、末包置 EOF"这件事只能由切包的人做 —— 也就是上层。
 *
 * frame/frameLen : 这一帧的负载（不含任何 header）
 * payloadSize    : 单个等时包容量（由 IOCTL_VCAM_GET_ISO_PKT_CAP 从驱动问到；
 *                  不要用描述符里的值硬猜，实际由主机栈决定）
 * frameBased     : H.264（Frame-Based）—— 规范要求每个包都带 PTS
 * fid            : 帧标识，相邻帧必须交替 0/1
 * pts90          : 90kHz 时间戳（与 Probe 里声明的 dwClockFrequency=90000 一致）
 * out/outCap     : 输出缓冲
 *
 * 返回写入的总字节数；0 = 参数错误或缓冲不足。
 */
ULONG UvcBuildIsoPackets(const UCHAR *frame, ULONG frameLen,
                         ULONG payloadSize,
                         int   frameBased,
                         UCHAR fid,
                         ULONG pts90,
                         UCHAR *out, ULONG outCap);
