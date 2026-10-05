// Config.h - 配置持久化
// 配置文件：%ProgramData%\VNewCam\config.json
#pragma once

#include <mutex>
#include <string>
#include <vector>

namespace vcam {

// 每摄像头【独立】的编码参数：只有 MJPEG 画质、H.264 质量(CRF)、H.264 码率
// 这三项按摄像头区分，其余（GOP / 单帧预算 / IDR / 推帧周期）一律用全局的
// CodecCfg —— 那些是"链路层"参数，逐摄像头调没有意义，只会让配置难维护。
//
// -1 = 跟随全局（设置 → 编解码参数）；>=0 = 本摄像头单独设置的值。
struct CamCodecCfg {
    int mjpegQuality = -1;   // MJPEG 画质 1..100
    int h264Crf      = -1;   // H.264 恒定质量 1..51，越小越清晰
    int h264BrKbps   = -1;   // H.264 平均码率 kbps；>0 走定码率，0 = 用 CRF 质量模式
};

struct CameraCfg {
    int         id = 0;
    std::string type;        // "local" / "net"
    std::string name;
    int         width = 640;
    int         height = 480;
    int         fps = 30;
    std::string format;      // "yuy2" / "mjpeg"
    // 视频文件播放列表（按顺序循环播放）；空 = 彩条。
    // 只有一个文件时与旧的单文件配置等价；旧配置里的 "videoPath" 字符串在读取
    // 时会收进这里（见 Config::Load），写回时也会保留 videoPath 作为首项镜像。
    std::vector<std::string> videoPaths;
    std::string vid;
    std::string pid;
    std::string uvcVersion;
    std::string usbVersion;
    std::string driver;      // 本地挂载用驱动："auto" / "vcambus" / "usbip-win2"（空 = auto）
    // 本地挂载的媒体源引擎：现在只有复合库（composite-D.dll，源 + 推流自
    // FilterGraph 移植）：音视频同源同播放头，支持播放列表与彩条。
    // 字段保留只为兼容旧配置（旧值 "vcambus" 会被忽略）。
    std::string engine = "composite";
    CamCodecCfg codec;       // 本摄像头独立的编码参数（-1 = 跟随全局）

    // ---- 虚拟麦克风（UAC，可选）----
    // 视频文件【含音轨】且用户勾选"是否添加声音"时才为 true；挂载时额外挂一台
    // CC20 音频设备（音源 = 视频文件的音轨）。
    bool        audioEnabled = false;
    int         audioRate = 48000;   // 采样率 Hz（48000 / 24000 / 8000）
    int         audioChannels = 1;   // 声道数（1 单声道 / 2 立体声）
    int         audioVolume = 100;   // 音量 0..100（100 = 原始；列表里可拖动调节）

    // ---- 纯麦克风（type == "mic"）的音源文件 ----
    // 音频文件（wav/mp3/aac/flac…）路径；空 = 用新麦克风库内的合成音（440Hz 测试音）。
    // 挂载时由 MicDevice 交给 micdev 库（VCamMicDevSetFile）解码播放，读完自动从头循环。
    std::string audioFile;

    // ---- 设备 GUID（每台设备一个；驱动拿它当实例 ID）----
    // 添加配置时由上层生成并长期固定，改配置不变；空串 = 未提供（驱动退回随机的
    // 旧实例 ID）。视频设备（CC10）一个，音频设备（CC20）再单独一个，两者不共用。
    // 详情见 docs/GUID-上层接入指南.md。
    std::string videoGuid;   // 视频设备 GUID
    std::string audioGuid;   // 音频设备 GUID（未启用音频时为空）
};

// 编解码参数（"设置 -> 编解码参数"页读写）。
//
// 这些参数原先只能靠进程环境变量设置（VCAM_H264_CRF 等），普通用户在界面上
// 看不到、也改不了。现在落到配置文件里持久化。
//
// 传递链路：CodecCfg ->（CameraManager）-> CamConfig ->（引擎）->
// VCAM_SOURCE_DESC / H264Encoder::open()，全程显式传参，不经环境变量。
//
// 取值约定：一律用 -1 表示"未设置"，即沿用库内默认值。
// 注意 0 在多项上是合法值（VbvKbps=0 表示关闭 VBV 上限、IdrHoldMs=0 表示关闭
// 开流重复推帧、BrKbps=0 表示走 CRF 模式），所以"未设置"不能用 0 表示。
struct CodecCfg {
    int h264KeyInt    = -1;   // H.264 GOP（帧）；>0 生效，未设置 = 每秒一个 IDR
    int h264Crf       = -1;   // H.264 CRF 0..51，越小越清晰；未设置 = 库内默认 28
    int h264BrKbps    = -1;   // H.264 平均码率 kbps；>0 走 ABR，0 = CRF 模式
    int h264VbvKbps   = -1;   // H.264 单帧预算 kbps；>0 固定值，0 = 关闭上限，
                              // 未设置 = 按分辨率自动(0.40 bit/px，4K 约 415KB/帧)
    int mjpegQuality  = -1;   // MJPEG 质量 1..100；未设置 = 库内默认 95
    int idrHoldMs     = -1;   // 开流后重复推首帧的时长 ms；0 = 关闭
    int idrBurstMs    = -1;   // 开流后"按墙钟每秒强制一个 IDR"的窗口长度 ms；
                              // 0 = 关闭；未设置 = 库内默认 3000
    int pushPeriodPct = -1;   // 推帧周期百分比 50..400；未设置 = 100
    int dumpH264      = -1;   // 1 = 把推给驱动的 H.264 码流落盘做诊断
};

class Config {
public:
    static std::string ConfigDir();
    static std::string ConfigFile();

    // Load / Save 内部加锁：IPC 的每个客户端跑在各自的线程上，两个客户端同时
    // setConfig 会并发读写这些字段（数据竞争）。
    //
    // 注意：这只覆盖 Load/Save 自身。直接读写 cfg 字段的地方（Handlers 的
    // getConfig / setConfig）由调用方加锁 —— 见 Handlers.cpp 的 ConfigMutex()。
    bool Load();
    bool Save() const;

    // 把 codec 各项收进合法取值区间（越界值要么归为"未设置"，要么钳到端点）。
    //
    // 后端以前完全不校验：UI 有校验时还能挡住，但 config.json 可以被手工编辑，
    // 老版本配置 / 手写错的值会一路传到库里被静默截断（典型：usbipPort 填 65536
    // 被 (uint16_t) 截断成 0，服务器监听端口 0 却报"已保存"）。
    // 在 Load() 末尾与 setConfig 改值之后各调用一次，保证内存里与落盘的都是合法值。
    void SanitizeCodec();

    // 把单个数值收进 [lo, hi]；v < 0 一律保持 -1（"未设置 / 跟随全局"）。
    // 摄像头级与全局级参数共用同一套范围，避免两处各写一遍。
    static int ClampOpt(int v, int lo, int hi);

    // 等时数据传输模式只接受这两个值；其它（空 / 手工改错 / 旧版本遗留）
    // 一律回落 "push"，保证不会因为一个错字就把所有摄像头变成不可用。
    static constexpr const char* kIsoModePush = "push";
    static constexpr const char* kIsoModePull = "pull";
    static std::string SanitizeIsoMode(const std::string& v);
    // 钳制摄像头自带的编码参数（mjpegQuality / h264Crf / h264BrKbps）
    static void SanitizeCameraCodec(CamCodecCfg& cc);

    // 网络服务器端口的合法区间（与 UI 一致，1..65535）
    static constexpr int kUsbipPortMin = 1;
    static constexpr int kUsbipPortMax = 65535;
    static constexpr int kUsbipPortDefault = 3240;

    // 持久化字段
    std::vector<CameraCfg> cameras;
    std::vector<std::string> pendingInstall;  // 重启后续跑的驱动安装（vcambus）
    bool driverPromptRemembered = false;      // 首启"记住选择，不再提示"
    int  usbipPort = 3240;                    // 网络摄像头服务器端口
    // 等时数据传输模式（全局，对所有本地摄像头生效）：
    //   "push"（默认）= 上层按自己的节拍推帧（现行行为）
    //   "pull"        = 驱动按 URB 到达向上层取数据，节奏由主机 URB 驱动
    // 放在全局而不是每个摄像头一项：它是链路层行为，逐摄像头调没有意义，
    // 只会让配置难维护（同 CodecCfg 里那些全局项的取舍）。
    std::string isoMode = "push";
    // 卸载设备（删除摄像头 / 后台退出）后是否清理"幽灵节点"。
    //
    // 幽灵节点 = PnP 里已移除但实例键还留着的历史设备（设备管理器"显示隐藏设备"
    // 里的灰色节点）。它们会一直堆在设备管理器和声音设置里，所以默认清；但清理是
    // 对系统做设备删除（需要管理员权限），不需要的话可以关掉，由用户自己处理。
    //
    // 只管【设备卸载后】这三处：删除单个摄像头、后台退出、驱动卸载流程仍照旧清理
    // （那是卸载的一部分，不清会挡住重装）。注意：固定设备 GUID 生效时重挂会复用
    // 同一实例，本来就不产生幽灵，这里清的是历史遗留。
    bool purgeGhosts = true;
    CodecCfg codec;                           // 编解码参数

private:
    mutable std::mutex m_mx;                  // 保护上面全部字段（Load/Save 内使用）
};

} // namespace vcam
