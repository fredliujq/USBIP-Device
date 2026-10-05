//
//  ICamTransport.h
//  VNewCamBackend - 摄像头传输后端抽象接口
//
//  为本地（vcambus 总线）与网络（USB/IP 服务器）两种摄像头提供统一接口。
//
//  架构：
//    [控制器 CameraManager]  只依赖 ICamTransport，不感知底层是本地还是网络；
//                            只在"按类型创建实现"这一处知道具体类型。
//    [后端]  CompositeDevice    = 本地 vcambus 总线（engine/local，复合库）
//            UsbipCameraDevice  = 网络 USB/IP（engine/net）
//
//  新增一种后端只需实现 ICamTransport，控制器无需改动。
//
//  【2026-09-15】本文件原为 engine/local/transport.h：
//    - 位置在 local/ 下，语义上像是"只属于本地"的接口；
//    - 网络后端一直没接入，控制器仍在用 if(local)/else(net) 直接操作
//      UsbipServer / FrameSource 具体类型。
//  现提升到 engine/ 作为公共抽象，并补上 clientConnected()，供网络后端上报
//  "usbip 客户端是否已 attach"（本地无此概念，恒 false）。
//

#pragma once

#include <string>
#include <memory>
#include <functional>
#include <vector>

// 摄像头配置（与传输无关，供控制器和后端共用）
struct CamConfig {
    std::string name    = "VCam Virtual Camera";
    int         width   = 640;
    int         height  = 480;
    int         fps     = 30;
    std::string format  = "mjpeg";  // "mjpeg"（默认） / "yuy2"

    // 等时数据传输模式（全局配置 Config::isoMode 注入）：
    //   "push"（默认）= 上层按自己的节拍推帧（现行行为）
    //   "pull"        = 驱动按 URB 到达向库取帧，节奏由主机 URB 驱动
    // 只对本地 vcambus 后端生效（网络 USB/IP 路径由 usbip 自己的机制决定）。
    std::string isoMode = "push";

    // UVC 描述符里的 VID/PID。
    // 【只对网络摄像头生效】UsbipCameraDevice 用它填 UVC 描述符（默认 0xBB20/0xCC10）。
    // 本地 vcambus 摄像头【不用这两个字段】—— 它的 VID/PID 由驱动的 UVC 描述符
    // 决定（BB10/CC10），改这里对本地挂载没有任何效果，改 ID 必须改驱动侧。
    std::string vid     = "0xBB20";
    std::string pid     = "0xCC10";
    // 视频文件播放列表（按顺序循环播放）；空 = 彩条/测试图案。
    // videoPath 是兼容镜像 = 列表首项：旧的单文件调用方仍可只填 videoPath。
    std::vector<std::string> videoPaths;
    std::string videoPath = "";
    std::string usbVersion = "USB2.0"; // "USB2.0" / "USB3.0"（决定 bcdUSB 与带宽）
    // UVC 版本号 → 描述符 VC Header 的 bcdUVC："1.5"（默认）/ "1.1" / "1.0"。
    // 帧基格式（H.264 / H.265）与版本无关：1.0 / 1.1 下实测同样可用（见
    // vcam_camera.h 的 UvcVersion 说明）。Win7 的 USB 视频栈只认到 1.1 ——
    // 按系统版本限制的是【可用版本上限】，不是帧格式。
    std::string uvcVersion = "1.5";

    // 设备卸载后是否清理幽灵节点（PnP 里已移除、实例键还留着的历史设备）。
    // 由 backend 从配置（Config::purgeGhosts）填入。false = 卸载后不做任何清理。
    bool purgeGhosts = true;

    // MJPEG 质量 1..100。0 = 交给库内自动决定（按分辨率分档：分辨率越大越保守，
    // 以保证单帧塞得进一个 ISO URB）。>0 则直接用该值，分档不再生效。
    // 由 backend 从配置（CodecCfg::mjpegQuality）填入，不要再写死在引擎里。
    int mjpegQuality = 0;

    // ---- 编解码参数：全部由 backend 从配置（CodecCfg）显式填入 ----
    // 引擎不读 VCAM_* 环境变量，参数一律显式传入。
    // 各字段"未设置"的取值与 VCAM_SOURCE_DESC 保持一致（见 vcam_source.h）。
    int h264KeyInt    = 0;    // H.264 GOP（帧）；0 = 每秒一个 IDR
    int h264Crf       = 0;    // 1..51，越小越清晰；<=0 = 库内默认 28
    int h264BrKbps    = 0;    // >0 走 ABR；0 = CRF 质量模式
    int h264VbvKbps   = -1;   // 单帧预算 kbps：<0 = 按分辨率自动；0 = 不限制；>0 = 固定
    int idrHoldMs     = -1;   // 开流后重复推首帧的时长：<0 = 库内默认 300ms；0 = 关闭
    int idrBurstMs    = -1;   // 开流后密集 IDR 窗口：<0 = 库内默认 3000ms；0 = 关闭
    int pushPeriodPct = 0;    // 推帧周期百分比：0 = 100（精确帧周期）
    int dumpH264      = 0;    // 非 0 = 把推给驱动的 H.264 码流落盘（诊断用）

    // 预留：库内当前恒按 0 处理（预读要求文件句柄随挂载常驻，与"文件随播放
    // 启停"的既有行为冲突）。保留字段以便后续需要零开流延迟时补齐。
    int prebufferFrames = 0;

    // 纯麦克风设备（MicDevice 库）用的测试音频率：>0 = 库内正弦音（默认 440Hz），
    // 0 = 静音。只对"只挂麦克风"的设备类型（type=mic）有意义。
    int  micToneHz = 440;

    // ---- 虚拟麦克风（UAC，可选）----
    // 仅本地（复合设备）使用：audioEnabled=1 时额外挂一台 CC20 音频设备，
    // 音源与视频同源同播放头（未配视频文件 = 彩条 + 静音）。
    bool audioEnabled  = false;
    int  audioRate     = 48000;   // 采样率 Hz
    int  audioChannels = 1;       // 声道数（1/2）
    int  audioVolume   = 100;     // 音量 0..100（100 = 原始；挂载时应用，可运行期热调）

    // ---- 设备 GUID（每台设备一个，驱动当实例 ID；空 = 未提供）----
    // 视频设备（CC10）与音频设备（CC20）各自独立，不共用。见 docs/GUID-上层接入指南.md。
    std::string videoGuid;
    std::string audioGuid;
};

// 传输后端接口
class ICamTransport {
public:
    virtual ~ICamTransport() = default;

    // 挂载一个摄像头（本地：attach 到 VCamBus 总线；网络：注册到 usbip server）。
    // 返回 true 表示成功且开始工作。
    virtual bool start(const CamConfig& cfg) = 0;

    // 停止当前摄像头（不阻塞，安全）。
    virtual void stop() = 0;

    // 卸载/移除设备（异步，不阻塞调用者）。
    virtual void detachAsync() = 0;

    // 是否正在运行/已挂载
    virtual bool running() const = 0;

    // 是否正在播放（usbvideo 已发 STREAM START / VS_COMMIT，ISO 流活跃）。
    virtual bool streaming() const { return false; }

    // 是否有客户端连接：网络后端 = usbip 客户端是否已 attach；
    // 本地后端没有"客户端"概念，恒 false。
    virtual bool clientConnected() const { return false; }

    // 附加信息（本地 = vcambus 端口号 1..16；网络 = 服务器池索引；未挂载 -1）
    virtual int  attachInfo() const { return -1; }

    // 运行期替换视频文件播放列表（换文件 / 调顺序）。
    // 与 start() 不同：这在【已挂载时也能调】，不需要卸载重挂 —— 推流库支持
    // 热替换，新列表从"下一个文件边界"生效，所以调用很轻、不打断正在播的画面。
    // 默认空实现：不支持热替换的后端保持原样即可。
    virtual void setVideoPlaylist(const std::vector<std::string>& paths) { (void)paths; }

    // 运行期调麦克风音量（0..100，100 = 原始）。与 setVideoPlaylist 同语义：
    // 已挂载时也能调（库内增益立即生效）；未挂载麦克风 / 不支持时返回 false。
    virtual bool setMicVolume(int percent) { (void)percent; return false; }

    // 麦克风音量被【外部】改动（Windows 音量滑块 / 静音）时的通知：控制器在挂载后
    // 注册，值经后端广播给界面（界面音量滑块跟着动）。纯麦克风与复合设备的麦都实现。
    // 【回调在设备库的线程上触发】实现里只做转发，不要再回调本设备 / 本库接口。
    // 默认空实现：没有麦克风的后端不用管。
    virtual void setMicVolumeCallback(std::function<void(int)> cb) { (void)cb; }
};
