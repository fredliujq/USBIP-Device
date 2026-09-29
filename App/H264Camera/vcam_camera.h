/* vcam_camera.h —— VCamBus 用户态 UVC 摄像头库接口
 *
 * 交付形态（Debug 输出名带 -D，Release 输出名带 -R）：
 *   静态库  SDK\Lib\camera_static-D.lib / camera_static-R.lib —— 链接进宿主程序，无运行时依赖
 *   动态库  SDK\Lib\camera-D.dll + camera-D.lib(导入库) / camera-R.dll + camera-R.lib
 *   两种形态函数名/签名完全一致（DLL 用 .def 导出，头文件无 dllimport 宏，
 *   调用方无需定义任何预处理宏）。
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

/* ---- 流格式（VCamCameraGetStreamCfg 返回；与驱动 driver.h 的 VCAM_FMT_* 一致） ---- */
#define VCAM_FMT_UNKNOWN  0   /* 未协商 / 查询失败 */
#define VCAM_FMT_YUY2     1   /* VS_FORMAT_UNCOMPRESSED (0x04) + Frame (0x05) */
#define VCAM_FMT_MJPEG    2   /* VS_FORMAT_MJPEG        (0x06) + Frame (0x07) */
#define VCAM_FMT_H264     3   /* UVC 1.5 Frame-Based：VS_FORMAT_FRAME_BASED (0x10)
                               * + guidFormat=H264 + Frame (0x11)，负载 = Annex B */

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
                                   默认取 idx1。
                                   【注意】"某个具体应用是否支持 H.264"取决于该应用自身
                                   的解码能力，未做穷举验证，不作断言。
                                   AutoBar：库内自动编码两份并按主机 COMMIT
                                   选定值切换推送。
                                   PushFrame(AutoBar=0)：调用方必须先用
                                   VCamCameraGetStreamCfg 查询 Format 并按其
                                   结果编码帧 —— 库只打格式标签，不做转码。
                               兼容：旧代码写 Mjpeg=0/1 与本字段 0/1 同义同偏移，
                               行为不变；未识别的值按 YUY2 处理。 */
    int            AutoBar; /* 非 0=库内线程按 Fps 自动推彩条（默认）
                               0 =不自动推帧，由调用方用 VCamCameraPushFrame 供帧 */
    VCAM_CAMERA_STATE_CB StateCallback; /* 状态变化回调；NULL=不通知 */
    void*                CbCtx;         /* 传给 StateCallback 的上下文 */
} VCAM_CAMERA_DESC, *PVCAM_CAMERA_DESC;

/* 增加摄像头（ATTACH + 可选启动彩条推帧线程）。
 * 成功返回 0，实际端口写入 *outPort（可传 NULL）。
 * 端口占用返回 0xC0000035 (OBJECT_NAME_COLLISION)。 */
LONG VCamCameraAdd(const VCAM_CAMERA_DESC *desc, ULONG *outPort);

/* 删除摄像头：先停推帧线程，再 REMOVE_DEVICE IOCTL，失败回退 VcamDetach，
 * 最后 devcon(VID_BB10*) 兜底。Port=0 表示移除本进程添加的全部摄像头。 */
LONG VCamCameraRemove(ULONG port);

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
LONG VCamCameraPushFrame(ULONG port, const void *frame, ULONG bytes);

/* 查询主机当前协商选定的流格式（驱动 1.0.18.109+）。
 * 双格式（Format=3）下应用层【必须】用它的 Format 字段决定该推 MJPEG 还是
 * H.264 —— 主机可能在不重新 SELECT_INTERFACE 的情况下重新 COMMIT 换格式
 * （相机应用里切格式就是这么做的），所以不能只在开流时查一次。
 * 内部一次 DeviceIoControl，开销极小，可按帧调用；也可每 250ms 查一次。
 * 检测到 Format 变化时，建议下一帧强制编码成关键帧（H.264 发 IDR 并内联
 * SPS/PPS），否则主机要等到下一个 GOP 才出图。
 * 返回 0 成功；端口不存在 / cfg 为 NULL 返回 0xC000000D；
 * 双格式下驱动不支持该 IOCTL（驱动过旧）返回 0xC0000002。 */
LONG VCamCameraGetStreamCfg(ULONG port, VCAM_STREAM_CFG *cfg);

/* 返回帧缓冲字节数：YUY2 = W*H*2；MJPEG/H.264 = W*H（压缩帧上界，分配缓冲用）。
 * 端口不存在返回 0。 */
ULONG VCamCameraFrameBytes(ULONG port);

/* 返回 1=彩条线程推送中；0=未推送；负值=端口不存在 */
LONG VCamCameraIsStreaming(ULONG port);

#ifdef __cplusplus
}
#endif
#endif /* VCAM_CAMERA_H */
