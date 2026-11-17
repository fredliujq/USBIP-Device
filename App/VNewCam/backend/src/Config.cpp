// Config.cpp - 配置持久化实现（nlohmann/json）
#include "Config.h"

#include <windows.h>
#include <shlobj.h>

#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>

#include "vendor/nlohmann/json.hpp"
#include "Log.h"

namespace vcam {

using nlohmann::json;

std::string Config::ConfigDir()
{
    char buf[MAX_PATH] = {};
    if (GetEnvironmentVariableA("ProgramData", buf, sizeof buf) == 0)
        strcpy_s(buf, "C:\\ProgramData");
    std::string dir = std::string(buf) + "\\USBIPCAM";
    CreateDirectoryA(dir.c_str(), nullptr);
    return dir;
}

std::string Config::ConfigFile()
{
    return ConfigDir() + "\\usbipcam-config.json";
}

bool Config::Load()
{
    std::lock_guard<std::mutex> lock(m_mx);
    try {
        std::ifstream in(ConfigFile());
        if (!in.is_open())
            return false;
        json j;
        in >> j;

        cameras.clear();
        if (j.contains("cameras") && j["cameras"].is_array()) {
            for (auto& c : j["cameras"]) {
                CameraCfg cfg;
                cfg.id          = c.value("id", 0);
                cfg.type        = c.value("type", std::string("local"));
                cfg.name        = c.value("name", std::string());
                cfg.width       = c.value("width", 640);
                cfg.height      = c.value("height", 480);
                cfg.fps         = c.value("fps", 30);
                // 帧格式：只留 yuy2 / mjpeg（老配置里的 nv12 / h264 / 双格式等收敛为 mjpeg）
                cfg.format      = SanitizeVideoFormat(
                    c.value("format", std::string(kVideoFormatYuy2)));
                // 视频文件播放列表：新键 videoPaths（数组）优先；旧配置是单个
                // videoPath 字符串，按"只有一个元素的列表"读进来（老配置无需手改）
                cfg.videoPaths.clear();
                if (c.contains("videoPaths") && c["videoPaths"].is_array()) {
                    for (const auto& v : c["videoPaths"]) {
                        if (v.is_string()) {
                            const std::string one = v.get<std::string>();
                            if (!one.empty()) cfg.videoPaths.push_back(one);
                        }
                    }
                }
                if (cfg.videoPaths.empty()) {
                    const std::string one = c.value("videoPath", std::string());
                    if (!one.empty()) cfg.videoPaths.push_back(one);
                }
                cfg.vid         = c.value("vid", std::string());
                cfg.pid         = c.value("pid", std::string());
                cfg.uvcVersion  = c.value("uvcVersion", std::string());
                cfg.usbVersion  = c.value("usbVersion", std::string());
                cfg.driver      = c.value("driver", std::string("auto"));
                // 媒体源引擎：只有"composite"（旧配置里的其它值被忽略）
                cfg.engine      = c.value("engine", std::string("composite"));
                // 虚拟麦克风（UAC）+ 设备 GUID（缺省 = 未启用 / 未提供）
                cfg.audioEnabled  = c.value("audioEnabled", false);
                cfg.audioRate     = c.value("audioRate", 48000);
                cfg.audioChannels = c.value("audioChannels", 1);
                cfg.audioVolume   = c.value("audioVolume", 100);
                cfg.videoGuid     = c.value("videoGuid", std::string());
                cfg.audioGuid     = c.value("audioGuid", std::string());
                // 纯麦克风的音源文件（空 = 库内合成音）：缺省无此键，老配置不受影响
                cfg.audioFile     = c.value("audioFile", std::string());
                // 每摄像头独立的编码参数（只有 MJPEG 画质）：缺省 -1 = 跟随全局。
                // 老配置里残留的 h264Crf / h264BrKbps 键直接忽略（字段已移除）。
                if (c.contains("codec") && c["codec"].is_object())
                    cfg.codec.mjpegQuality = c["codec"].value("mjpegQuality", -1);
                SanitizeCameraCodec(cfg.codec);
                cameras.push_back(std::move(cfg));
            }
        }

        driverPromptRemembered = j.value("driverPromptRemembered", false);
        usbipPort             = j.value("usbipPort", 3240);

        // 网络服务器端口：越界值一律回到默认。以前不做校验，(uint16_t) 会把
        // 65536 截断成 0，服务器监听在端口 0 上却报"已保存"。
        if (usbipPort < kUsbipPortMin || usbipPort > kUsbipPortMax)
            usbipPort = kUsbipPortDefault;

        // 编解码参数：缺失/为 null 一律回到 -1（未设置）。用 -1 而不是 0 作默认，
        // 是因为 0 在多项上是有意义的显式值（IdrHoldMs=0 关闭 hold、IdrBurstMs=0 关闭）。
        // 老配置里残留的 h264KeyInt / h264Crf / h264BrKbps / h264VbvKbps 键直接忽略。
        codec = CodecCfg{};
        if (j.contains("codec") && j["codec"].is_object()) {
            const auto& c = j["codec"];
            codec.mjpegQuality  = c.value("mjpegQuality",  -1);
            codec.idrHoldMs     = c.value("idrHoldMs",     -1);
            codec.idrBurstMs    = c.value("idrBurstMs",    -1);
            codec.pushPeriodPct = c.value("pushPeriodPct", -1);
        }
        SanitizeCodec();   // 手工编辑过的 usbipcam-config.json 也可能有越界值
        return true;
    } catch (const std::exception& e) {
        LogLine("[Config] load failed: %s", e.what());
        return false;
    }
}

void Config::SanitizeCodec()
{
    // 值 <=0 表示"未设置 / 用库内默认"（0 对这几项没有独立含义）
    auto opt = [](int v, int lo, int hi) {
        if (v <= 0) return -1;
        return v < lo ? lo : (v > hi ? hi : v);
    };
    // 0 在这几项上是【有意义的显式值】（关闭上限 / 关闭 hold / 关闭密集 IDR），
    // 只有 <0 才是"未设置"
    auto flag = [](int v, int lo, int hi) {
        if (v < 0) return -1;
        return v < lo ? lo : (v > hi ? hi : v);
    };

    codec.mjpegQuality  = opt (codec.mjpegQuality,  1, 100);
    codec.idrHoldMs     = flag(codec.idrHoldMs,     0, 60000);     // 0 = 关闭
    codec.idrBurstMs    = flag(codec.idrBurstMs,    0, 60000);     // 0 = 关闭
    codec.pushPeriodPct = opt (codec.pushPeriodPct, 50, 400);      // 库内也钳到 50..400
}

std::string Config::SanitizeVideoFormat(const std::string& v)
{
    // 只有明确写 "yuy2" 才走未压缩；其余（mjpeg / 历史值 nv12、h264、h265、
    // "h264+mjpeg"…/ 拼错）一律 MJPEG —— 和复合库"非 yuy2 即 MJPEG"的既有行为
    // 完全一致，所以收敛本身不改变任何一路的实际出图格式。
    if (v.empty())
        return std::string(kVideoFormatYuy2);
    std::string low;
    low.reserve(v.size());
    for (char ch : v)
        low.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    return (low == kVideoFormatYuy2) ? std::string(kVideoFormatYuy2)
                                     : std::string(kVideoFormatMjpeg);
}

int Config::ClampOpt(int v, int lo, int hi)
{
    if (v < 0)
        return -1;                 // 未设置 / 跟随全局
    return v < lo ? lo : (v > hi ? hi : v);
}

void Config::SanitizeCameraCodec(CamCodecCfg& cc)
{
    // 现在只剩 MJPEG 画质一项（H.264 的 CRF / 码率覆盖已移除）。
    // 越界一律归到 -1（跟随全局）或钳到端点，见 ClampOpt。
    cc.mjpegQuality = ClampOpt(cc.mjpegQuality, 1, 100);
}

bool Config::Save() const
{
    std::lock_guard<std::mutex> lock(m_mx);
    try {
        json j;
        j["driverPromptRemembered"] = driverPromptRemembered;
        j["usbipPort"]             = usbipPort;
        j["codec"] = {
            {"mjpegQuality",  codec.mjpegQuality},
            {"idrHoldMs",     codec.idrHoldMs},
            {"idrBurstMs",    codec.idrBurstMs},
            {"pushPeriodPct", codec.pushPeriodPct},
        };

        json carr = json::array();
        for (auto& c : cameras) {
            carr.push_back({
                {"id", c.id}, {"type", c.type}, {"name", c.name},
                {"width", c.width}, {"height", c.height}, {"fps", c.fps},
                {"format", c.format},
                // 播放列表（新键）+ videoPath 兼容镜像（= 首项；旧读取方/排障时可见）
                {"videoPaths", c.videoPaths},
                {"videoPath", c.videoPaths.empty() ? std::string() : c.videoPaths.front()},
                {"vid", c.vid}, {"pid", c.pid},
                {"uvcVersion", c.uvcVersion}, {"usbVersion", c.usbVersion},
                {"engine", c.engine.empty() ? "composite" : c.engine},
                // 虚拟麦克风（UAC）+ 设备 GUID（添加配置时生成、之后不变）
                {"audioEnabled", c.audioEnabled},
                {"audioRate", c.audioRate},
                {"audioChannels", c.audioChannels},
                {"audioVolume", c.audioVolume},
                {"videoGuid", c.videoGuid},
                {"audioGuid", c.audioGuid},
                // 纯麦克风的音源文件（空 = 库内合成音）
                {"audioFile", c.audioFile},
                // 每摄像头独立的编码参数（-1 = 跟随全局）
                {"codec", {
                    {"mjpegQuality", c.codec.mjpegQuality},
                }},
            });
        }
        j["cameras"] = carr;

        // 先写临时文件再原子替换：直接覆盖写时若进程崩溃 / 被强杀，配置会停在
        // 写了一半的状态（JSON 截断 -> 下次 Load 解析失败 -> 摄像头列表全丢）。
        //
        // 临时文件名必须带 pid：IPC 的每个客户端跑在各自线程上，两个客户端同时
        // setConfig 会写【同一个】.tmp 路径并交叉 MoveFileEx，可能落盘出被截断的
        // JSON —— 下次 Load 直接失败，摄像头列表 / 编解码参数全丢。
        const std::string finalPath = ConfigFile();
        const std::string tmpPath = finalPath + "." +
                                    std::to_string(GetCurrentProcessId()) + ".tmp";
        {
            std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
            if (!out.is_open())
                return false;
            out << j.dump(2);
            out.flush();
            if (!out.good())
                return false;
        }
        if (MoveFileExA(tmpPath.c_str(), finalPath.c_str(),
                        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
            LogLine("[Config] 配置替换失败 err=%lu", GetLastError());
            std::remove(tmpPath.c_str());
            return false;
        }
        return true;
    } catch (const std::exception& e) {
        LogLine("[Config] save failed: %s", e.what());
        return false;
    }
}

} // namespace vcam
