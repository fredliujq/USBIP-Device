// Config.cpp - 配置持久化实现（nlohmann/json）
#include "Config.h"

#include <windows.h>
#include <shlobj.h>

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
    std::string dir = std::string(buf) + "\\VNewCam";
    CreateDirectoryA(dir.c_str(), nullptr);
    return dir;
}

std::string Config::ConfigFile()
{
    return ConfigDir() + "\\config.json";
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
                cfg.format      = c.value("format", std::string("yuy2"));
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
                // 本地媒体源引擎：只有"composite"（旧配置里的 "vcambus" 被忽略）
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
                // 每摄像头独立的编码参数：缺省 -1 = 跟随全局
                if (c.contains("codec") && c["codec"].is_object()) {
                    const auto& cc = c["codec"];
                    cfg.codec.mjpegQuality = cc.value("mjpegQuality", -1);
                    cfg.codec.h264Crf      = cc.value("h264Crf",      -1);
                    cfg.codec.h264BrKbps   = cc.value("h264BrKbps",   -1);
                }
                SanitizeCameraCodec(cfg.codec);
                cameras.push_back(std::move(cfg));
            }
        }

        pendingInstall.clear();
        if (j.contains("pendingInstall") && j["pendingInstall"].is_array())
            for (auto& d : j["pendingInstall"])
                pendingInstall.push_back(d.get<std::string>());

        driverPromptRemembered = j.value("driverPromptRemembered", false);
        usbipPort             = j.value("usbipPort", 3240);

        // 网络服务器端口：越界值一律回到默认。以前不做校验，(uint16_t) 会把
        // 65536 截断成 0，服务器监听在端口 0 上却报"已保存"。
        if (usbipPort < kUsbipPortMin || usbipPort > kUsbipPortMax)
            usbipPort = kUsbipPortDefault;

        isoMode = SanitizeIsoMode(j.value("isoMode", std::string(kIsoModePush)));

        // 卸载后是否清幽灵节点：默认 true（与加这个键之前的行为一致）
        purgeGhosts = j.value("purgeGhosts", true);

        // 编解码参数：缺失/为 null 一律回到 -1（未设置）。用 -1 而不是 0 作默认，
        // 是因为 0 在多项上是有意义的显式值（VbvKbps=0 关闭上限、IdrHoldMs=0 关闭 hold）。
        codec = CodecCfg{};
        if (j.contains("codec") && j["codec"].is_object()) {
            const auto& c = j["codec"];
            codec.h264KeyInt    = c.value("h264KeyInt",    -1);
            codec.h264Crf       = c.value("h264Crf",       -1);
            codec.h264BrKbps    = c.value("h264BrKbps",    -1);
            codec.h264VbvKbps   = c.value("h264VbvKbps",   -1);
            codec.mjpegQuality  = c.value("mjpegQuality",  -1);
            codec.idrHoldMs     = c.value("idrHoldMs",     -1);
            codec.idrBurstMs    = c.value("idrBurstMs",    -1);
            codec.pushPeriodPct = c.value("pushPeriodPct", -1);
            codec.dumpH264      = c.value("dumpH264",      -1);
        }
        SanitizeCodec();   // 手工编辑过的 config.json 也可能有越界值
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

    codec.h264KeyInt    = opt (codec.h264KeyInt,    1, 3600);      // 帧；取 1 帧~2 分钟
    codec.h264Crf       = opt (codec.h264Crf,       1, 51);        // x264 CRF 1..51
    codec.h264BrKbps    = opt (codec.h264BrKbps,    1, 1000000);   // kbps
    codec.h264VbvKbps   = flag(codec.h264VbvKbps,   0, 1000000);   // 0 = 不限制
    codec.mjpegQuality  = opt (codec.mjpegQuality,  1, 100);
    codec.idrHoldMs     = flag(codec.idrHoldMs,     0, 60000);     // 0 = 关闭
    codec.idrBurstMs    = flag(codec.idrBurstMs,    0, 60000);     // 0 = 关闭
    codec.pushPeriodPct = opt (codec.pushPeriodPct, 50, 400);      // 库内也钳到 50..400
    codec.dumpH264      = flag(codec.dumpH264,      0, 1);         // 0/1 开关
}

std::string Config::SanitizeIsoMode(const std::string& v)
{
    // 只有明确写 "pull" 才走 PULL；其余（空串 / 拼错 / 旧版本没有这个键）
    // 一律 PUSH —— 默认必须是那个一定可用的模式。
    return (v == kIsoModePull) ? std::string(kIsoModePull)
                               : std::string(kIsoModePush);
}

int Config::ClampOpt(int v, int lo, int hi)
{
    if (v < 0)
        return -1;                 // 未设置 / 跟随全局
    return v < lo ? lo : (v > hi ? hi : v);
}

void Config::SanitizeCameraCodec(CamCodecCfg& cc)
{
    // h264BrKbps 的 0 是【有意义的显式值】（0 = 用上面的 CRF 质量模式），
    // 所以只有 <0 才表示"跟随全局"，不能和另外两项一样归到 -1。
    cc.mjpegQuality = ClampOpt(cc.mjpegQuality, 1, 100);
    cc.h264Crf      = ClampOpt(cc.h264Crf,      1, 51);
    if (cc.h264BrKbps >= 0)
        cc.h264BrKbps = cc.h264BrKbps > 1000000 ? 1000000 : cc.h264BrKbps;
}

bool Config::Save() const
{
    std::lock_guard<std::mutex> lock(m_mx);
    try {
        json j;
        j["driverPromptRemembered"] = driverPromptRemembered;
        j["usbipPort"]             = usbipPort;
        j["isoMode"]               = isoMode;
        j["purgeGhosts"]           = purgeGhosts;
        j["codec"] = {
            {"h264KeyInt",    codec.h264KeyInt},
            {"h264Crf",       codec.h264Crf},
            {"h264BrKbps",    codec.h264BrKbps},
            {"h264VbvKbps",   codec.h264VbvKbps},
            {"mjpegQuality",  codec.mjpegQuality},
            {"idrHoldMs",     codec.idrHoldMs},
            {"idrBurstMs",    codec.idrBurstMs},
            {"pushPeriodPct", codec.pushPeriodPct},
            {"dumpH264",      codec.dumpH264},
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
                {"driver", c.driver.empty() ? "auto" : c.driver},
                {"engine", c.engine.empty() ? "vcambus" : c.engine},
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
                    {"h264Crf",      c.codec.h264Crf},
                    {"h264BrKbps",   c.codec.h264BrKbps},
                }},
            });
        }
        j["cameras"] = carr;

        json pia = json::array();
        for (auto& d : pendingInstall)
            pia.push_back(d);
        j["pendingInstall"] = pia;

        // 先写临时文件再原子替换：直接覆盖写时若进程崩溃 / 被强杀，配置会停在
        // 写了一半的状态（JSON 截断 -> 下次 Load 解析失败 -> 摄像头列表全丢）。
        //
        // 临时文件名必须带 pid：IPC 的每个客户端跑在各自线程上，两个客户端同时
        // setConfig 会写【同一个】.tmp 路径并交叉 MoveFileEx，可能落盘出被截断的
        // JSON —— 下次 Load 直接失败，摄像头列表 / 编解码参数 / pendingInstall 全丢。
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
