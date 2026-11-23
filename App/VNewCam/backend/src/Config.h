// Config.h - 配置持久化
// 配置文件：%ProgramData%\USBIPCAM\usbipcam-config.json
#pragma once

#include <mutex>
#include <string>
#include <vector>

namespace vcam {

// 每摄像头独立的编码参数：MJPEG 画质。
// -1 = 未设置（用库内默认 95）；>=0 = 本摄像头单独设置的值。
struct CamCodecCfg {
    int mjpegQuality = -1;   // MJPEG 画质 1..100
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
    CamCodecCfg codec;       // 本摄像头独立的编码参数（-1 = 用库内默认）

    // ---- 虚拟麦克风（UAC，可选）----
    // 视频文件【含音轨】且用户勾选"是否添加声音"时才为 true；挂载时额外挂一台
    // CC20 音频设备（音源 = 视频文件的音轨）。
    bool        audioEnabled = false;
    int         audioRate = 48000;   // 采样率 Hz（48000 / 24000 / 8000）
    int         audioChannels = 1;   // 声道数（1 单声道 / 2 立体声）
    int         audioVolume = 100;   // 音量 0..100（100 = 原始；列表里可拖动调节）

    // ---- 纯麦克风（type == "usbip-mic"）的音源文件 ----
    // 音频文件（wav/mp3/aac/flac…）路径；空 = 用库内合成音（440Hz 测试音）。
    // 挂载时由复合设备库解码播放，读完自动从头循环。
    std::string audioFile;

    // ---- 设备 GUID（每台设备一个；驱动拿它当实例 ID）----
    // 添加配置时由上层生成并长期固定，改配置不变；空串 = 未提供（驱动退回随机的
    // 旧实例 ID）。视频设备（CC10）一个，音频设备（CC20）再单独一个，两者不共用。
    // 详情见 docs/GUID-上层接入指南.md。
    std::string videoGuid;   // 视频设备 GUID
    std::string audioGuid;   // 音频设备 GUID（未启用音频时为空）
};

class Config {
public:
    static std::string ConfigDir();
    static std::string ConfigFile();

    // Load / Save 内部加锁：IPC 的每个客户端跑在各自的线程上，两个客户端同时
    // setConfig 会并发读写这些字段（数据竞争）。
    //
    // 注意：这只覆盖 Load/Save 自身。直接读写 cfg 字段的地方（CoreApi 的
    // getConfig / setConfig）由调用方加锁 —— 见 CoreApi.cpp 的 g_configMx。
    bool Load();
    bool Save() const;

    // 把单个数值收进 [lo, hi]；v < 0 一律保持 -1（未设置）。
    static int ClampOpt(int v, int lo, int hi);

    // 帧格式："yuy2"（未压缩）/ "mjpeg"（压缩）。其他值一律收敛为 "mjpeg"
    //（复合库按"非 yuy2 即 MJPEG"出图）；空串按 "yuy2" 处理。
    static constexpr const char* kVideoFormatYuy2  = "yuy2";
    static constexpr const char* kVideoFormatMjpeg = "mjpeg";
    static std::string SanitizeVideoFormat(const std::string& v);
    // 钳制摄像头自带的编码参数（mjpegQuality）
    static void SanitizeCameraCodec(CamCodecCfg& cc);

    // 网络服务器端口的合法区间（与 UI 一致，1..65535）
    static constexpr int kUsbipPortMin = 1;
    static constexpr int kUsbipPortMax = 65535;
    static constexpr int kUsbipPortDefault = 3240;

    // 持久化字段
    std::vector<CameraCfg> cameras;
    int  usbipPort = 3240;                    // 网络摄像头服务器端口

private:
    mutable std::mutex m_mx;                  // 保护上面全部字段（Load/Save 内使用）
};

} // namespace vcam
