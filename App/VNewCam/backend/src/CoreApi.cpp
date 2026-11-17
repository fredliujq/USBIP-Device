// CoreApi.cpp - 进程内核心引擎实现
#define CORE_API_EXPORTS
#include "CoreApi.h"

#include <mutex>
#include <string>
#include <vector>

#include "vendor/nlohmann/json.hpp"

#include "CameraManager.h"
#include "Config.h"
#include "DriverManager.h"
#include "frame_source.h"         // frame_source_probe_video C 接口
#include "Log.h"
#include "UsbipCompositeDevice.h" // probeFile
#include "vcam_log.h"

namespace {

using nlohmann::json;

const char* kVersion = "0.1.8";

// ---- 进程内单例（生命周期 = UI 进程）----
vcam::Config         g_config;
vcam::DriverManager  g_drivers;
vcam::CameraManager  g_cams;
std::mutex           g_configMx;

CoreEventCallback    g_eventCb = nullptr;
std::mutex           g_eventCbMx;

// 日志 sink（vcam_log -> 核心日志体系），须早于任何挂载注册。
void CALLBACK BackendLogSink(const char* msgUtf8, void* ctx)
{
    (void)ctx;
    if (msgUtf8) vcam::LogLine("%s", msgUtf8);
}

// 事件推送：把 event + payload(JSON) 投递给 UI 回调。回调线程安全由 UI 负责。
void Emit(const char* event, const json& payload)
{
    CoreEventCallback cb;
    {
        std::lock_guard<std::mutex> lock(g_eventCbMx);
        cb = g_eventCb;
    }
    if (!cb) return;
    std::string s = payload.dump(-1, ' ', false, json::error_handler_t::replace);
    cb(event, s.c_str());
}

void EmitCameras()
{
    Emit("cameras", {{"list", g_cams.ListJson()}});
}

void EmitDriverState()
{
    json arr = json::array();
    for (auto& s : g_drivers.DetectAll())
        arr.push_back({{"id", s.id}, {"name", s.name},
                       {"installed", s.installed}, {"running", s.running}});
    Emit("driverState", {{"drivers", arr}});
}

void SaveAll()
{
    std::vector<vcam::CameraCfg> cfgs;
    g_cams.FillConfig(cfgs);
    g_config.cameras = std::move(cfgs);
    g_config.Save();
}

// 重启后续跑安装
void RunPendingInstall()
{
    if (g_config.pendingInstall.empty()) return;
    for (auto& d : g_config.pendingInstall) {
        vcam::LogLine("[Core] resume install driver: %s", d.c_str());
        std::string err;
        g_drivers.InstallDriver(d, &err);
        vcam::LogLine("[Core] install %s done, err=%s", d.c_str(), err.c_str());
    }
    g_config.pendingInstall.clear();
    g_config.Save();
}

// UI -> 核心的摄像头参数
vcam::CameraCfg ParseCameraCfg(const json& p)
{
    vcam::CameraCfg c;
    c.type       = p.value("type", std::string("local"));
    c.name       = p.value("name", std::string());
    c.width      = p.value("width", 640);
    c.height     = p.value("height", 480);
    c.fps        = p.value("fps", 30);
    c.format     = p.value("format", std::string("yuy2"));
    c.videoPaths.clear();
    if (p.contains("videoPaths") && p["videoPaths"].is_array()) {
        for (const auto& v : p["videoPaths"]) {
            if (v.is_string()) {
                const std::string one = v.get<std::string>();
                if (!one.empty()) c.videoPaths.push_back(one);
            }
        }
    }
    if (c.videoPaths.empty()) {
        const std::string one = p.value("videoPath", std::string());
        if (!one.empty()) c.videoPaths.push_back(one);
    }
    c.vid        = p.value("vid", std::string());
    c.pid        = p.value("pid", std::string());
    c.uvcVersion = p.value("uvcVersion", std::string());
    c.usbVersion = p.value("usbVersion", std::string());
    c.driver     = p.value("driver", std::string("auto"));
    c.engine     = "composite";
    c.audioEnabled  = p.value("audioEnabled", false);
    c.audioRate     = p.value("audioRate", 48000);
    c.audioChannels = p.value("audioChannels", 1);
    c.audioVolume   = p.value("audioVolume", 100);
    c.videoGuid     = p.value("videoGuid", std::string());
    c.audioGuid     = p.value("audioGuid", std::string());
    c.audioFile     = p.value("audioFile", std::string());
    if (p.contains("codec") && p["codec"].is_object())
        c.codec.mjpegQuality = p["codec"].value("mjpegQuality", -1);
    vcam::Config::SanitizeCameraCodec(c.codec);
    return c;
}

// 探测结果 -> JSON（定义在下方，供 Dispatch 的 probeVideo/probeAudio 复用）
json ProbeVideoJson(const std::string& path, std::string& err);
json ProbeAudioJson(const std::string& path, std::string& err);

// ---- 方法分派：返回 result，错误写入 err ----
json Dispatch(const std::string& method, const json& p, std::string& err)
{
    if (method == "ping") {
        return {{"pong", true}, {"version", kVersion}};
    }
    if (method == "queryDrivers") {
        json arr = json::array();
        for (auto& s : g_drivers.DetectAll())
            arr.push_back({{"id", s.id}, {"name", s.name},
                           {"installed", s.installed}, {"running", s.running}});
        return {{"drivers", arr}};
    }
    if (method == "listCameras") {
        return {{"cameras", g_cams.ListJson()}};
    }
    if (method == "addCamera") {
        int id;
        {
            std::lock_guard<std::mutex> lk(g_configMx);
            id = g_cams.Add(ParseCameraCfg(p));
            SaveAll();
        }
        EmitCameras();
        return {{"id", id}};
    }
    if (method == "updateCamera") {
        int id = p.value("id", -1);
        {
            std::lock_guard<std::mutex> lk(g_configMx);
            if (id < 0 || !g_cams.Update(id, ParseCameraCfg(p))) {
                err = "摄像头不存在、已挂载（请先卸载）或更新失败";
                return {};
            }
            SaveAll();
        }
        EmitCameras();
        return {{"updated", true}};
    }
    if (method == "setCameraPlaylist") {
        int id = p.value("id", -1);
        if (id < 0) { err = "缺少 id 参数"; return {}; }
        std::vector<std::string> paths;
        if (p.contains("videoPaths") && p["videoPaths"].is_array()) {
            for (const auto& v : p["videoPaths"]) {
                if (v.is_string()) {
                    const std::string one = v.get<std::string>();
                    if (!one.empty()) paths.push_back(one);
                }
            }
        } else if (p.contains("videoPath") && p["videoPath"].is_string()) {
            const std::string one = p["videoPath"].get<std::string>();
            if (!one.empty()) paths.push_back(one);
        }
        {
            std::lock_guard<std::mutex> lk(g_configMx);
            if (!g_cams.SetVideoPlaylist(id, paths)) { err = "摄像头不存在"; return {}; }
            SaveAll();
        }
        EmitCameras();
        return {{"updated", true}, {"count", (int)paths.size()}};
    }
    if (method == "setMicVolume") {
        const int id = p.value("id", -1);
        const int volume = p.value("volume", 100);
        if (id < 0) { err = "缺少 id 参数"; return {}; }
        {
            std::lock_guard<std::mutex> lk(g_configMx);
            if (!g_cams.SetMicVolume(id, volume)) { err = "摄像头不存在"; return {}; }
            SaveAll();
        }
        return {{"volume", volume}};
    }
    if (method == "removeCamera") {
        int id = p.value("id", -1);
        {
            std::lock_guard<std::mutex> lk(g_configMx);
            if (id < 0 || !g_cams.Remove(id)) {
                err = "摄像头不存在、已挂载（请先卸载）或移除失败";
                return {};
            }
            SaveAll();
        }
        EmitCameras();
        return {{"removed", true}};
    }
    if (method == "attachCamera") {
        std::string why;
        if (!g_cams.Attach(p.value("id", -1), &why)) {
            err = why.empty() ? "挂载失败（原因未知，详见日志）" : why;
            return {};
        }
        EmitCameras();
        return {};
    }
    if (method == "detachCamera") {
        std::string why;
        if (!g_cams.Detach(p.value("id", -1), &why)) {
            err = why.empty() ? "卸载失败（原因未知，详见日志）" : why;
            return {};
        }
        EmitCameras();
        return {};
    }
    if (method == "startServer") {
        std::string why;
        if (!g_cams.StartServer(&why)) {
            err = why.empty() ? "启动服务失败（原因未知，详见日志）" : why;
            return {};
        }
        Emit("serverState", {{"running", true}});
        return {};
    }
    if (method == "stopServer") {
        std::string why;
        if (!g_cams.StopServer(&why)) {
            err = why.empty() ? "停止服务失败（原因未知，详见日志）" : why;
            return {};
        }
        Emit("serverState", {{"running", false}});
        return {};
    }
    if (method == "installDriver") {
        std::string drvId = p.value("driver", std::string());
        if (drvId.empty()) { err = "缺少 driver 参数"; return {}; }
        bool ok = g_drivers.InstallDriver(drvId, &err);
        if (ok) vcam::LogLine("[Drv] 驱动安装成功：%s", drvId.c_str());
        else    vcam::LogLine("[Drv] 驱动安装失败：%s（%s）", drvId.c_str(), err.empty() ? "原因未知" : err.c_str());
        EmitDriverState();
        return {{"ok", ok}};
    }
    if (method == "uninstallDriver") {
        const std::string drvId = p.value("driver", std::string());
        {
            std::vector<std::string> loaded = g_cams.AttachedNames();
            if (!loaded.empty()) {
                std::string names;
                for (size_t i = 0; i < loaded.size() && i < 5; ++i) {
                    if (i) names += "、";
                    names += loaded[i];
                }
                if (loaded.size() > 5) names += " 等";
                err = "还有已加载的设备（" + names + "），请先卸载设备再卸载驱动";
                return {};
            }
        }
        bool ok = g_drivers.UninstallDriver(drvId, &err);
        if (ok) vcam::LogLine("[Drv] 驱动卸载成功：%s", drvId.c_str());
        else    vcam::LogLine("[Drv] 驱动卸载失败：%s（%s）", drvId.c_str(), err.empty() ? "原因未知" : err.c_str());
        EmitDriverState();
        return {{"ok", ok}};
    }
    if (method == "checkTestSigning") {
        return {{"enabled", g_drivers.IsTestSigningEnabled()}};
    }
    if (method == "enableTestSigningAndReboot") {
        if (!g_drivers.SetTestSigning(true)) { err = "设置测试签名失败"; return {}; }
        {
            std::lock_guard<std::mutex> lk(g_configMx);
            if (p.contains("driver"))
                g_config.pendingInstall.push_back(p["driver"].get<std::string>());
            SaveAll();
        }
        if (!g_drivers.RebootNow()) { err = "发起重启失败，请手动重启"; return {}; }
        return {{"rebooting", true}};
    }
    if (method == "getConfig") {
        std::lock_guard<std::mutex> lk(g_configMx);
        json pi = json::array();
        for (auto& d : g_config.pendingInstall) pi.push_back(d);
        return {{"driverPromptRemembered", g_config.driverPromptRemembered},
                {"usbipPort", g_config.usbipPort},
                {"isoMode", g_config.isoMode},
                {"purgeGhosts", g_config.purgeGhosts},
                {"pendingInstall", pi},
                {"codec", {
                    {"mjpegQuality",  g_config.codec.mjpegQuality},
                    {"idrHoldMs",     g_config.codec.idrHoldMs},
                    {"idrBurstMs",    g_config.codec.idrBurstMs},
                    {"pushPeriodPct", g_config.codec.pushPeriodPct},
                    {"dumpH264",      g_config.codec.dumpH264},
                }}};
    }
    if (method == "setConfig") {
        std::lock_guard<std::mutex> lk(g_configMx);
        if (p.contains("driverPromptRemembered"))
            g_config.driverPromptRemembered = p["driverPromptRemembered"].get<bool>();
        bool portChanged = false;
        if (p.contains("usbipPort")) {
            const int port = p["usbipPort"].get<int>();
            if (port < vcam::Config::kUsbipPortMin || port > vcam::Config::kUsbipPortMax) {
                err = "端口必须是 " + std::to_string(vcam::Config::kUsbipPortMin) + "-"
                    + std::to_string(vcam::Config::kUsbipPortMax) + " 之间的整数";
                return {};
            }
            portChanged = (port != g_config.usbipPort);
            g_config.usbipPort = port;
        }
        if (p.contains("isoMode") && p["isoMode"].is_string())
            g_config.isoMode = vcam::Config::SanitizeIsoMode(p["isoMode"].get<std::string>());
        if (p.contains("purgeGhosts") && p["purgeGhosts"].is_boolean())
            g_config.purgeGhosts = p["purgeGhosts"].get<bool>();
        if (p.contains("codec") && p["codec"].is_object()) {
            const auto& c = p["codec"];
            if (c.contains("mjpegQuality"))  g_config.codec.mjpegQuality  = c["mjpegQuality"].get<int>();
            if (c.contains("idrHoldMs"))     g_config.codec.idrHoldMs     = c["idrHoldMs"].get<int>();
            if (c.contains("idrBurstMs"))    g_config.codec.idrBurstMs    = c["idrBurstMs"].get<int>();
            if (c.contains("pushPeriodPct")) g_config.codec.pushPeriodPct = c["pushPeriodPct"].get<int>();
            if (c.contains("dumpH264"))      g_config.codec.dumpH264      = c["dumpH264"].get<int>();
        }
        g_config.SanitizeCodec();
        SaveAll();
        g_cams.SetIsoMode(g_config.isoMode);
        g_cams.SetPurgeGhosts(g_config.purgeGhosts);
        g_cams.SetCodec(g_config.codec);
        return {{"saved", true}, {"serverPortPending", portChanged && g_cams.ServerRunning()}};
    }
    if (method == "probeVideo")
        return ProbeVideoJson(p.value("path", std::string()), err);
    if (method == "probeAudio")
        return ProbeAudioJson(p.value("path", std::string()), err);
    err = "未知方法: " + method;
    return {};
}

// 探测结果 -> JSON（供 UI 自动填充）
json ProbeVideoJson(const std::string& path, std::string& err)
{
    if (path.empty()) { err = "缺少 path 参数"; return {}; }
    VCAM_VIDEO_INFO info;
    if (!frame_source_probe_video(path.c_str(), &info)) { err = "无法打开视频文件"; return {}; }
    json out = {{"width", info.width}, {"height", info.height}, {"fps", info.fps}};
    const std::string codec = info.codec;
    if (codec == "mjpeg")             out["format"] = "mjpeg";
    else if (codec == "h264")         out["format"] = "h264";
    else if (codec == "hevc")         out["format"] = "h265";
    else if (codec == "rawvideo" || codec == "yuyv422") out["format"] = "yuy2";
    else                              out["format"] = codec;
    out["hasAudio"]      = (info.hasAudio != 0);
    out["audioRate"]     = info.audioRate;
    out["audioChannels"] = info.audioChannels;
    return out;
}

json ProbeAudioJson(const std::string& path, std::string& err)
{
    if (path.empty()) { err = "缺少 path 参数"; return {}; }
    int hasVideo = 0, hasAudio = 0, width = 0, height = 0, fps = 0, rate = 0, channels = 0;
    if (!vcam::UsbipCompositeDevice::probeFile(path, &hasVideo, &hasAudio,
                                               &width, &height, &fps, &rate, &channels)
        || !hasAudio) {
        err = "打不开该文件（或文件里没有音频流）";
        return {};
    }
    return {{"rate", rate}, {"channels", channels}, {"bits", 16}};
}

char* ToJsonString(const json& j)
{
    std::string s = j.dump(-1, ' ', false, json::error_handler_t::replace);
    char* out = (char*)malloc(s.size() + 1);
    if (out) { memcpy(out, s.data(), s.size()); out[s.size()] = '\0'; }
    return out;
}

} // namespace

// ==================== 导出 API ====================

extern "C" int CoreInitialize()
{
    vcam::LogOpen();
    vcam::LogLine("=== VNewCam v%s start ===", kVersion);

    g_config.Load();
    VCamLogSetSink(&BackendLogSink, nullptr);
    vcam::LogLine("[Core] usbipPort=%d", g_config.usbipPort);

    g_drivers.DetectAll();
    RunPendingInstall();

    g_cams.LoadFromConfig(g_config.cameras);
    g_cams.SetUsbipPort(g_config.usbipPort);
    g_cams.SetCodec(g_config.codec);
    g_cams.SetIsoMode(g_config.isoMode);
    g_cams.SetPurgeGhosts(g_config.purgeGhosts);

    // 驱动安装进度 -> 事件
    g_drivers.SetProgressCallback([](const char* id, int step, int total, const char* desc) {
        Emit("driverProgress", {{"id", id}, {"step", step}, {"total", total}, {"desc", desc}});
    });
    // 麦克风音量变更 -> 事件
    g_cams.SetMicVolumeCb([](int id, int percent) {
        Emit("micVolume", {{"id", id}, {"volume", percent}});
    });
    // 日志 -> 事件（异步语义由 UI 回调侧保证不阻塞本线程）
    vcam::SetLogSink([](const std::string& line) {
        Emit("log", {{"line", line}});
    });

    vcam::LogLine("[Core] ready");
    return 1;
}

extern "C" void CoreShutdown()
{
    g_cams.Shutdown();
    vcam::LogLine("=== VNewCam exit ===");
    vcam::LogClose();
}

extern "C" const char* CoreVersion()
{
    return kVersion;
}

extern "C" void CoreSetEventCallback(CoreEventCallback cb)
{
    std::lock_guard<std::mutex> lock(g_eventCbMx);
    g_eventCb = cb;
}

extern "C" void CoreFreeString(char* s)
{
    free(s);
}

extern "C" char* CoreInvoke(const char* method, const char* params)
{
    json resp;
    try {
        json p = json::object();
        if (params && *params) {
            try { p = json::parse(params); }
            catch (...) { p = json::object(); }
        }
        std::string err;
        json result = Dispatch(method ? method : "", p, err);
        if (err.empty()) {
            resp = {{"ok", true}, {"result", result}};
        } else {
            resp = {{"ok", false}, {"error", err}};
        }
    } catch (const std::exception& e) {
        resp = {{"ok", false}, {"error", std::string("内部错误: ") + e.what()}};
    }
    return ToJsonString(resp);
}

extern "C" char* CoreProbeVideo(const char* pathUtf8)
{
    json resp;
    try {
        std::string err;
        json result = ProbeVideoJson(pathUtf8 ? pathUtf8 : "", err);
        if (err.empty()) resp = {{"ok", true}, {"result", result}};
        else             resp = {{"ok", false}, {"error", err}};
    } catch (const std::exception& e) {
        resp = {{"ok", false}, {"error", e.what()}};
    }
    return ToJsonString(resp);
}

extern "C" char* CoreProbeAudio(const char* pathUtf8)
{
    json resp;
    try {
        std::string err;
        json result = ProbeAudioJson(pathUtf8 ? pathUtf8 : "", err);
        if (err.empty()) resp = {{"ok", true}, {"result", result}};
        else             resp = {{"ok", false}, {"error", err}};
    } catch (const std::exception& e) {
        resp = {{"ok", false}, {"error", e.what()}};
    }
    return ToJsonString(resp);
}
