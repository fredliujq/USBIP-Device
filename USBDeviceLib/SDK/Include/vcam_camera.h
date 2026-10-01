/* vcam_camera.h —— VCamBus 用户态 UVC 摄像头库接口
 *
 * 交付形态（Debug 输出名带 -D，Release 输出名带 -R）：
 *   静态库  SDK\Lib\camera_static-D.lib / camera_static-R.lib —— 链接进宿主程序，无运行时依赖
 *   动态库  SDK\Lib\camera-D.dll + camera-D.lib(导入库) / camera-R.dll + camera-R.lib
 *   两种形态函数名/签名完全一致（DLL 侧符号由静态库里的 __declspec(dllexport)
 *   ——VCAM_API——进入导出表，不再使用 .def；调用方无需定义任何预处理宏）。
 *
 * 接口约定：
 *   - 全部 C 接口（extern "C"），线程安全（内部临界区）
 *   - 返回值 = NTSTATUS：0 成功；0xC0000035=端口占用；其它见注释
 *   - 支持同一进程内添加多台摄像头（每台占一个 port；驱动模型
 *     "一个 hub 一个摄像头"，同 port 重复 Add 返回 0xC0000035）
 *   - 需要 VCamBus 驱动已安装（\\.\VCamBus，管理员权限）
 */
#ifndef VCAM_CAMERA_H
#define VCAM_CAMERA_H

#include <windows.h>
#include "vcam_export.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 摄像头状态（外部应用消费事件通知） ---- */
typedef enum _VCAM_CAMERA_STATE {
    VCAM_CAM_STATE_CLOSED = 0,   /* 未被消费（SET_INTERFACE alt=0，或初始状态） */
    VCAM_CAM_STATE_OPENED = 1,   /* 被外部应用打开（SET_INTERFACE alt>=1，
                                    DShow/MediaFoundation 调用方已建立流） */
} VCAM_CAMERA_STATE;

/* 状态变化回调（在 SDK 内部 EvtThread 调用，不要长时间阻塞；建议<100ms）
 *   port : 发生状态变化的摄像头端口
 *   state: 新状态（OPENED / CLOSED）
 *   ctx  : 调用方在 VCAM_CAMERA_DESC.CbCtx 传入的上下文指针 */
typedef void (CALLBACK *VCAM_CAMERA_STATE_CB)(
                _In_ ULONG port,
                _In_ VCAM_CAMERA_STATE state,
                _In_opt_ void *ctx);

/* PULL 模式取帧回调（在 SDK 内部 EvtThread 调用，必须尽快返回）。
 *
 * EvtThread 同时还负责应答 UVC 控制请求（Probe/Commit 等），在里面做耗时
 * 编解码会卡住 usbvideo。正确做法：宿主自己维护一个"最新帧"槽位（产帧线程
 * 持续覆盖），本回调只是取走当次快照，不做任何等待。
 *
 *   port    : 摄像头端口
 *   capacity: 本次 URB 切包后能装下的字节数（仅作参考，库内会按包容量处理）
 *   frame   : 出参 —— 一帧【原始编码数据】（未切包：Annex-B / JPEG / YUY2 原始）
 *   bytes   : 出参 —— 上述数据长度；0 = 当前没数据
 *   ctx     : 调用方在 VCAM_CAMERA_DESC.FetchCtx 传入的上下文
 *
 * FID / PTS 这类 UVC payload 头字段由库统一维护（与 PUSH 路径同一套状态），
 * 宿主只需给出"一帧原始编码数据"。
 * 返回 0 = 有数据；非 0 或 bytes=0 = 当前无数据（驱动照常以空包完成本次 URB，
 * 画面保持，不黑屏也不闪）。 */
typedef LONG (CALLBACK *VCAM_CAMERA_FETCH_CB)(
                _In_  ULONG port,
                _In_  ULONG capacity,
                _Out_ const void **frame,
                _Out_ ULONG *bytes,
                _In_opt_ void *ctx);

/* ---- 流格式（VCamCameraGetStreamCfg 返回；与驱动 driver.h 的 VCAM_FMT_* 一致） ---- */
#define VCAM_FMT_UNKNOWN  0   /* 未协商 / 查询失败 */
#define VCAM_FMT_YUY2     1   /* VS_FORMAT_UNCOMPRESSED (0x04) + Frame (0x05)，packed 4:2:2 */
#define VCAM_FMT_MJPEG    2   /* VS_FORMAT_MJPEG        (0x06) + Frame (0x07) */
#define VCAM_FMT_H264     3   /* UVC 1.5 Frame-Based：VS_FORMAT_FRAME_BASED (0x10)
                               * + guidFormat=H264 + Frame (0x11)，负载 = Annex B */
#define VCAM_FMT_NV12     4   /* VS_FORMAT_UNCOMPRESSED (0x04) + Frame (0x05)，
                               * guidFormat=NV12，半平面 4:2:0，帧长 = W*H*3/2 */
#define VCAM_FMT_H265     5   /* UVC 1.5 Frame-Based：VS_FORMAT_FRAME_BASED (0x10)
                               * + guidFormat=H265 + Frame (0x11)，负载 = Annex B
                               * （实测第三方 H.265 摄像头 usbtreeview：
                               *   MEDIASUBTYPE_H265={35363248-0000-0010-8000-00AA00389B71}
                               *   = 'H265'；bBitsPerPixel=12；帧缓冲 = W*H*3/2） */

/* ---- 摄像头当前流配置（VCamCameraGetStreamCfg 输出） ----
 * Format 是主机【实际 COMMIT 选定】的格式，应用层必须按它编码帧。
 * 双格式（desc.Format=3）下推错编码 = 主机解码失败 = 黑屏。 */
typedef struct _VCAM_STREAM_CFG {
    ULONG FormatIndex;   /* 主机最近一次 COMMIT 的 bFormatIndex（1..NumFormats） */
    ULONG NumFormats;    /* 描述符声明的格式数：单格式=1，双格式=2 */
    ULONG Format;        /* VCAM_FMT_*：主机当前实际选定的格式 ← 按这个编码 */
    ULONG Width;
    ULONG Height;
    ULONG Fps;
    ULONG Streaming;     /* 非 0 = 流已激活（主机已 COMMIT 且未停） */
} VCAM_STREAM_CFG, *PVCAM_STREAM_CFG;

/* ---- Add 参数 ---- */
typedef struct _VCAM_CAMERA_DESC {
    int            Port;    /* 1..16；0=由驱动自动分配端口 */
    int            Usb3;    /* 0=USB2.0 High-Speed（默认 1920x1080@30）
                               1=USB3.0 SuperSpeed（默认 3840x2160@30） */
    int            Width;   /* 0=按 Usb3 取默认；奇数自动减 1 */
    int            Height;  /* 0=按 Usb3 取默认；奇数自动减 1 */
    int            Fps;     /* 0=30；1..240 */
    const wchar_t* Name;    /* 友好设备名（DShow/设备管理器显示），NULL=默认。
                               以 USB 字符串描述符 Index2(iProduct) 提交给驱动 */
    int            Format;  /* 视频格式（1.0.18.108 起取代原 Mjpeg 布尔字段）：
                               0 = YUY2（默认，VS_FORMAT_UNCOMPRESSED 0x04 + Frame 0x05）
                                   AutoBar 推 YUY2 SMPTE 彩条；PushFrame 传 W*H*2。
                               1 = MJPEG（VS_FORMAT_MJPEG 0x06 + Frame 0x07）
                                   AutoBar 推静态彩条 JPEG；PushFrame 传 JPEG 字节(≤ W*H)。
                               2 = H.264（UVC 1.5 Frame-Based：VS_FORMAT_FRAME_BASED
                                   0x10 + guidFormat=H264 + Frame 0x11）
                                   AutoBar 把彩条编码成一个 IDR 访问单元后按 Fps 循环
                                   推送；PushFrame 传一个完整访问单元的 Annex-B 字节
                                   （以 00 00 00 01 起始码开头，长度 ≤ W*H）。
                               3 = MJPEG + H.264 双格式兼容：描述符同时声明
                                   idx1=MJPEG + idx2=H.264，同分辨率同帧率。
                                   MJPEG 放 idx1 是关键 —— UVC 里不指定格式的应用
                                   默认取 idx1，把压缩度更低/更通用的那一腿放这里，
                                   这类应用才不至于开不出流。
                                   【注意】“某个具体应用是否支持 H.264”取决于该应用
                                   自身的解码能力，本库未做穷举验证，不要凭此断言。
                                   AutoBar：库内自动编码两份并按主机 COMMIT
                                   选定值切换推送。
                                   PushFrame(AutoBar=0)：调用方必须先用
                                   VCamCameraGetStreamCfg 查询 Format 并按其
                                   结果编码帧 —— 库只打格式标签，不做转码。
                               4 = NV12（VS_FORMAT_UNCOMPRESSED 0x04 + Frame 0x05，
                                   guidFormat='NV12'）：未压缩半平面 4:2:0，
                                   PushFrame 传 W*H*3/2 字节；AutoBar 不支持。
                               5 = H.265/HEVC（VS_FORMAT_FRAME_BASED 0x10 +
                                   guidFormat='H265' + Frame 0x11）：PushFrame 传一个
                                   完整访问单元的 Annex-B（关键帧须带 VPS/SPS/PPS），
                                   长度 ≤ W*H。
                               6 = H.264 + MJPEG / 7 = H.265 + MJPEG 双格式：
                                   描述符同时声明 idx1=H.264 / H.265 + idx2=MJPEG，
                                   同分辨率同帧率。
                                   两路都如实声明在描述符里【供主机协商】：应用
                                   （或 DS/MF 框架）在自己能解码的那些媒体类型里挑，
                                   能解压缩格式就选它，解不了就选 MJPEG。
                                   idx 顺序只影响"按默认 / 第一路取流"的应用 ——
                                   想让压缩格式排在最前，就把它放 idx1。
                                   本库不替应用做选择，也不对"某个应用会选哪一路"
                                   下断言（未做穷举验证）。
                                   【兼容腿用 MJPEG，不用 NV12】理由：
                                     · MJPEG 是压缩帧，主机按帧长/标记取数，没有
                                       未压缩格式那种"行宽必须 256 对齐"的约束 ——
                                       实测 NV12 在 DShow/GraphEdit 上 1920x1080、
                                       640x480 画面逐行错位，1280x720 才正常
                                       （MF/系统相机不受影响）。
                                   【注意】"哪些应用支持 / 不支持 H.264、H.265"未做
                                   穷举验证，本库不作断言；唯一确定的机制是：
                                   不指定格式的应用默认取 idx1。主机 COMMIT
                                   选定哪一路就推哪一路，用 VCamCameraGetStreamCfg
                                   的 Format 查询（库只打格式标签，不做转码）。
                                   未配视频文件（彩条源）时两路都由 YUY2 彩条现编码；
                                   H.264 腿在没有直通源时会走转码回退。
                               兼容：旧代码写 Mjpeg=0/1 与本字段 0/1 同义同偏移，
                               行为不变；未识别的值按 YUY2 处理。 */
    int            AutoBar; /* 非 0=库内线程按 Fps 自动推彩条（默认）
                               0 =不自动推帧，由调用方用 VCamCameraPushFrame 供帧 */
    VCAM_CAMERA_STATE_CB StateCallback; /* 状态变化回调；NULL=不通知 */
    void*                CbCtx;         /* 传给 StateCallback 的上下文 */
    /* ---- PULL 模式（1.0.18.112+；与 vcam_app_api.h 的 VCAM_ISO_MODE_* 一致）----
     * 0 = PUSH（默认）：调用方按自己的节拍用 VCamCameraPushFrame 主动推。
     * 1 = PULL：驱动在 URB 到达时向调用方【取】数据（ISO_FETCH 事件），
     *     调用方在此期间【不应】再 PushFrame，改为由 FetchCallback 提供
     *     一帧原始编码数据，切包与提交由库完成。节奏完全由主机 URB 驱动，
     *     没有背压/定时等待 —— 调渲染负载下帧率更稳、整机占用更低。
     * PULL 下 FetchCallback 为 NULL 会被强制回落成 PUSH（避免挂死）。 */
    int                  IsoMode;
    VCAM_CAMERA_FETCH_CB FetchCallback;
    void*                FetchCtx;
    /* ---- UVC 版本号（描述符 VC Header 的 bcdUVC）----
     * 0（默认，也是旧调用方的取值）= 1.50，与加这个字段之前完全一致；
     * 100 = UVC 1.00，110 = UVC 1.10，150 = UVC 1.50。
     * 【注意】帧基格式（H.264 / H.265）是 UVC 1.5 才有的，声明 1.0 / 1.1 时
     * 主机侧不会按帧基格式解析 —— 这类组合需要上层自己规避（例如 Win7 上
     * 只允许 1.1 + 未压缩/MJPEG）。 */
    int                  UvcVersion;
    /* ---- 设备 GUID（协议 ≥ 2026-10-01）----
     * 上层为每台摄像头【固定】一个 GUID，驱动拿它当设备实例 ID：重插 / 换端口 /
     * 改配置都被 Windows 认作同一台设备（实例键复用、不再产生幽灵节点）。
     *   HasDeviceGuid = 0（或 GUID 全零）= 未提供，驱动退回"随机实例 ID"的旧行为。 */
    int                  HasDeviceGuid;
    GUID                 DeviceGuid;
} VCAM_CAMERA_DESC, *PVCAM_CAMERA_DESC;

/* 增加摄像头（ATTACH + 可选启动彩条推帧线程）。
 * 成功返回 0，实际端口写入 *outPort（可传 NULL）。
 * 端口占用返回 0xC0000035 (OBJECT_NAME_COLLISION)。 */
VCAM_API LONG VCamCameraAdd(const VCAM_CAMERA_DESC *desc, ULONG *outPort);

/* 删除摄像头：先停推帧线程，再 REMOVE_DEVICE IOCTL，失败回退 VcamDetach。
 * 全程只用驱动 IOCTL，不拉起任何外部进程（早期版本的 devcon 兜底已移除：
 * 它写死绝对路径、依赖 PATH，且按硬件 ID 通配删除会误伤同 VID 的其它摄像头）。
 * 两者都失败时如实返回 0xC0000001，由调用方决定提示方式。
 * Port=0 表示移除本进程添加的全部摄像头。 */
VCAM_API LONG VCamCameraRemove(ULONG port);

/* 推送一帧。
 * Format=0 YUY2 ：Bytes 必须等于 VCamCameraFrameBytes(port) = W*H*2。
 * Format=1 MJPEG：Data 为完整 JFIF 字节流，Bytes = JPEG 长度（1..W*H）。
 * Format=2 H.264：Data 为一个完整访问单元的 Annex-B 字节流（建议每个关键帧
 *                 携带 SPS/PPS），Bytes = 码流长度（1..W*H）。
 * Format=3 双格式：Data 必须与 VCamCameraGetStreamCfg 返回的 Format 一致
 *                 （MJPEG 传 JPEG，H.264 传 Annex-B）。库内部给 payload
 *                 打上主机当前选定格式的标签，但【不做转码】——推错编码
 *                 会导致主机解码失败（黑屏/花屏）。
 * AutoBar=0 时由调用方按目标帧率周期调用；AutoBar 非 0 时也可调用
 * （与彩条线程交替，通常不需要）。 */
VCAM_API LONG VCamCameraPushFrame(ULONG port, const void *frame, ULONG bytes);

/* 查询主机当前协商选定的流格式（驱动 1.0.18.109+）。
 * 双格式（Format=3）下应用层【必须】用它的 Format 字段决定该推 MJPEG 还是
 * H.264 —— 主机可能在不重新 SELECT_INTERFACE 的情况下重新 COMMIT 换格式
 * （相机应用里切格式就是这么做的），所以不能只在开流时查一次。
 * 内部一次 DeviceIoControl，开销极小，可按帧调用；也可每 250ms 查一次。
 * 检测到 Format 变化时，建议下一帧强制编码成关键帧（H.264 发 IDR 并内联
 * SPS/PPS），否则主机要等到下一个 GOP 才出图。
 * 返回 0 成功；端口不存在 / cfg 为 NULL 返回 0xC000000D；
 * 双格式下驱动不支持该 IOCTL（驱动过旧）返回 0xC0000002。 */
VCAM_API LONG VCamCameraGetStreamCfg(ULONG port, VCAM_STREAM_CFG *cfg);

/* 返回帧缓冲字节数：YUY2 = W*H*2；MJPEG/H.264 = W*H（压缩帧上界，分配缓冲用）。
 * 端口不存在返回 0。 */
VCAM_API ULONG VCamCameraFrameBytes(ULONG port);

/* 返回 1=彩条线程推送中；0=未推送；负值=端口不存在 */
VCAM_API LONG VCamCameraIsStreaming(ULONG port);

#ifdef __cplusplus
}
#endif
#endif /* VCAM_CAMERA_H */
