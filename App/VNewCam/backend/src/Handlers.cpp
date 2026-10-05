// Handlers.cpp - IPC 命令实现
#include "Handlers.h"

#include <mutex>

#include "Log.h"
#include "Protocol.h"
#include "frame_source.h"   // 视频文件探测走 C 接口（不要在 exe 里构造 DLL 的 C++ 类）
#include "micdev.h"                 // 新麦克风设备库（VCamMicDevProbeFile，只读探测）
#include "vcam_device_common.h"     // vcam::Utf8ToWide

// 后端版本号（main.cpp 全局命名空间定义）。声明必须在 namespace vcam 之外，
// 与定义处命名空间一致，否则链接器找不到 vcam::kVersion。
extern const char* kVersion;

namespace vcam {

using nlohmann::json;

// 配置读写锁。
//
// IPC 的每个客户端跑在各自线程上：两个 UI / 脚本同时 setConfig（或一边
// setConfig 一边 addCamera）就会并发改写 cfg 的字段（usbipPort / codec /
// pendingInstall / cameras）。Config 内部的锁只覆盖 Load/Save 自身，管不到
// handler 里对这些字段的直接读写，所以这里再补一层：凡是"读改 cfg 再落盘"
// 的命令都串行化。
static std::mutex& ConfigMutex()
{
    static std::mutex m;
    return m;
}

void SaveAll(Config& cfg, CameraManager& cams)
{
    std::vector<CameraCfg> cfgs;
    cams.FillConfig(cfgs);
    cfg.cameras = std::move(cfgs);
    cfg.Save();
}

static void BroadcastCameras(IpcServer& ipc, CameraManager& cams)
{
    ipc.Broadcast({{"evt", kEvtCameras}, {"list", cams.ListJson()}});
}

// main.cpp 注册的退出回调。放在文件作用域而非 RegisterHandlers 捕获，是为了让
// "谁请求退出" 与 "怎么退出" 解耦：Handlers 不持有 main 的进程级句柄。
static std::function<void()> g_shutdownFn;

void SetShutdownHandler(std::function<void()> fn)
{
    g_shutdownFn = std::move(fn);
}

// UI -> 后台的摄像头参数（addCamera / updateCamera 共用）
static CameraCfg ParseCameraCfg(const json& p)
{
    CameraCfg c;
    c.type      = p.value("type", std::string("local"));
    c.name      = p.value("name", std::string());
    c.width     = p.value("width", 640);
    c.height    = p.value("height", 480);
    c.fps       = p.value("fps", 30);
    c.format    = p.value("format", std::string("yuy2"));
    // 视频文件：新键 videoPaths（字符串数组，顺序即播放顺序）优先；
    // 旧客户端只发 videoPath（单个字符串）时按"只有一个元素的列表"处理。
    // 空数组/空串 = 彩条。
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
    c.vid       = p.value("vid", std::string());
    c.pid       = p.value("pid", std::string());
    c.uvcVersion= p.value("uvcVersion", std::string());
    c.usbVersion= p.value("usbVersion", std::string());
    c.driver    = p.value("driver", std::string(kDrvAuto));
    // 本地媒体源引擎：只有"composite"（复合库：源 + 推流自 FilterGraph 移植）
    c.engine    = p.value("engine", std::string("composite"));
    c.engine    = "composite";   // 只认这一个值（旧配置里的 vcambus 忽略）
    // 虚拟麦克风（UAC）+ 设备 GUID（添加配置时由 UI 生成并下发；缺省 = 未启用 / 未提供）
    c.audioEnabled  = p.value("audioEnabled", false);
    c.audioRate     = p.value("audioRate", 48000);
    c.audioChannels = p.value("audioChannels", 1);
    c.audioVolume   = p.value("audioVolume", 100);
    c.videoGuid     = p.value("videoGuid", std::string());
    c.audioGuid     = p.value("audioGuid", std::string());
    // 纯麦克风（type=mic）的音源音频文件；空 = 库内合成音（440Hz 测试音）
    c.audioFile     = p.value("audioFile", std::string());
    // 本摄像头独立的编码参数：-1 = 跟随全局。范围在这里就收一次，
    // 免得越界值一路落到库里被静默截断。
    if (p.contains("codec") && p["codec"].is_object()) {
        const auto& cc = p["codec"];
        c.codec.mjpegQuality = cc.value("mjpegQuality", -1);
        c.codec.h264Crf      = cc.value("h264Crf",      -1);
        c.codec.h264BrKbps   = cc.value("h264BrKbps",   -1);
    }
    Config::SanitizeCameraCodec(c.codec);
    return c;
}

static void BroadcastDriverState(IpcServer& ipc, DriverManager& drv)
{
    json arr = json::array();
    for (auto& s : drv.DetectAll())
        arr.push_back({{"id", s.id}, {"name", s.name},
                       {"installed", s.installed}, {"running", s.running}});
    ipc.Broadcast({{"evt", kEvtDriverState}, {"drivers", arr}});
}

void RegisterHandlers(IpcServer& ipc, Config& cfg, CameraManager& cams, DriverManager& drv)
{
    // 驱动安装进度 -> driverProgress 事件广播给所有 UI。
    // 安装里有 3s + 10s 的固定等待，不上报进度的话 UI 会显示一句"正在安装"后
    // 长时间没反应，看起来像卡死。
    drv.SetProgressCallback([&ipc](const char* id, int step, int total, const char* desc) {
        ipc.Broadcast({{"evt", kEvtDriverProgress},
                       {"id", id}, {"step", step}, {"total", total}, {"desc", desc}});
    });

    // 麦克风音量被 Windows 音量滑块改动 -> micVolume 事件广播给所有 UI：
    // 界面音量滑块跟着动（库内增益此刻已经生效，这里只把新值同步出去）。
    cams.SetMicVolumeCb([&ipc](int id, int percent) {
        ipc.Broadcast({{"evt", kEvtMicVolume}, {"id", id}, {"volume", percent}});
    });

    ipc.SetHandler(kCmdPing, [](const json&, std::string&) -> json {
        return {{"pong", true}, {"version", kVersion}};
    });

    // 优雅退出：只置退出事件，实际收尾（卸载摄像头 / 停 IPC / 关日志）由 main 做。
    // 应答由 IpcServer 在 handler 返回后写入管道，main 侧会短暂等待再 Stop()，
    // 保证 UI 能收到这一帧应答；即便收到前管道就断了也不影响退出本身。
    ipc.SetHandler(kCmdShutdown, [](const json&, std::string&) -> json {
        if (g_shutdownFn) g_shutdownFn();
        return {{"ok", true}};
    });

    ipc.SetHandler(kCmdQueryDrivers, [&drv](const json&, std::string&) -> json {
        json arr = json::array();
        for (auto& s : drv.DetectAll())
            arr.push_back({{"id", s.id}, {"name", s.name},
                           {"installed", s.installed}, {"running", s.running}});
        return {{"drivers", arr}};
    });

    ipc.SetHandler(kCmdListCameras, [&cams](const json&, std::string&) -> json {
        return {{"cameras", cams.ListJson()}};
    });

    ipc.SetHandler(kCmdAddCamera, [&](const json& p, std::string&) -> json {
        int id;
        {
            std::lock_guard<std::mutex> lk(ConfigMutex());
            id = cams.Add(ParseCameraCfg(p));
            SaveAll(cfg, cams);
        }
        BroadcastCameras(ipc, cams);
        return {{"id", id}};
    });

    // 编辑摄像头参数：已挂载的会被拒绝（见 CameraManager::Update）
    ipc.SetHandler(kCmdUpdateCamera, [&](const json& p, std::string& err) -> json {
        int id = p.value("id", -1);
        {
            std::lock_guard<std::mutex> lk(ConfigMutex());
            if (id < 0 || !cams.Update(id, ParseCameraCfg(p))) {
                err = "摄像头不存在、已挂载（请先卸载）或更新失败";
                return {};
            }
            SaveAll(cfg, cams);
        }
        BroadcastCameras(ipc, cams);
        return {{"updated", true}};
    });

    // 只改视频文件播放列表（换文件 / 调顺序）。与 updateCamera 分开是因为它
    // 【允许在摄像头已挂载时调用】：推流库支持运行期热替换，从下一个文件边界
    // 生效，不需要先卸载。UI 双击摄像头行就走这条命令。
    ipc.SetHandler(kCmdSetCameraPlaylist, [&](const json& p, std::string& err) -> json {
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
            const std::string one = p["videoPath"].get<std::string>();   // 兼容单值写法
            if (!one.empty()) paths.push_back(one);
        }

        {
            std::lock_guard<std::mutex> lk(ConfigMutex());
            if (!cams.SetVideoPlaylist(id, paths)) {
                err = "摄像头不存在";
                return {};
            }
            SaveAll(cfg, cams);
        }
        BroadcastCameras(ipc, cams);
        return {{"updated", true}, {"count", (int)paths.size()}};
    });

    // 手动调节虚拟麦克风音量（0..100）。已挂载时立即生效（库内增益），并持久化。
    // UI 列表"麦克风"子行的拖动滑块走这条命令（滑动时有防抖，只在停手后发）。
    ipc.SetHandler(kCmdSetMicVolume, [&](const json& p, std::string& err) -> json {
        const int id = p.value("id", -1);
        const int volume = p.value("volume", 100);
        if (id < 0) { err = "缺少 id 参数"; return {}; }
        {
            std::lock_guard<std::mutex> lk(ConfigMutex());
            if (!cams.SetMicVolume(id, volume)) {
                err = "摄像头不存在";
                return {};
            }
            SaveAll(cfg, cams);
        }
        return {{"volume", volume}};
    });

    ipc.SetHandler(kCmdRemoveCamera, [&](const json& p, std::string& err) -> json {
        int id = p.value("id", -1);
        {
            std::lock_guard<std::mutex> lk(ConfigMutex());
            if (id < 0 || !cams.Remove(id)) {
                err = "摄像头不存在、已挂载（请先卸载）或移除失败";
                return {};
            }
            SaveAll(cfg, cams);
        }
        BroadcastCameras(ipc, cams);
        return {{"removed", true}};
    });

    ipc.SetHandler(kCmdAttachCamera, [&](const json& p, std::string& err) -> json {
        std::string why;
        if (!cams.Attach(p.value("id", -1), &why)) {
            // 真实原因由控制器给出（驱动未安装 / 端口占满 / 服务器起不来…）。
            // 旧文案是"本地引擎 M3 开发中"，与实际原因无关，会带偏排查方向。
            err = why.empty() ? "挂载失败（原因未知，详见后台日志）" : why;
            return {};
        }
        BroadcastCameras(ipc, cams);
        return {};
    });

    ipc.SetHandler(kCmdDetachCamera, [&](const json& p, std::string& err) -> json {
        std::string why;
        if (!cams.Detach(p.value("id", -1), &why)) {
            err = why.empty() ? "卸载失败（原因未知，详见后台日志）" : why;
            return {};
        }
        BroadcastCameras(ipc, cams);
        return {};
    });

    ipc.SetHandler(kCmdStartServer, [&](const json&, std::string& err) -> json {
        std::string why;
        if (!cams.StartServer(&why)) {
            err = why.empty() ? "启动网络服务器失败（原因未知，详见后台日志）" : why;
            return {};
        }
        ipc.Broadcast({{"evt", kEvtServerState}, {"running", true}});
        return {};
    });

    ipc.SetHandler(kCmdStopServer, [&](const json&, std::string& err) -> json {
        std::string why;
        if (!cams.StopServer(&why)) {
            err = why.empty() ? "停止网络服务器失败（原因未知，详见后台日志）" : why;
            return {};
        }
        ipc.Broadcast({{"evt", kEvtServerState}, {"running", false}});
        return {};
    });

    ipc.SetHandler(kCmdInstallDriver, [&](const json& p, std::string& err) -> json {
        std::string drvId = p.value("driver", std::string());
        if (drvId.empty()) {
            err = "缺少 driver 参数";
            return {};
        }
        bool ok = drv.InstallDriver(drvId, &err);
        /* 用户口径的驱动结果：Release 日志只显示这一行；DriverManager 里那些带计数的
         * 详细行（"install OK（纯 API）"、"uninstall: 幽灵清理=0 …"）属开发口径，
         * 只在 Debug 出现。 */
        if (ok)
            LogLine("[Drv] 驱动安装成功：%s", drvId.c_str());
        else
            LogLine("[Drv] 驱动安装失败：%s（%s）", drvId.c_str(),
                    err.empty() ? "原因未知" : err.c_str());
        BroadcastDriverState(ipc, drv);   // 安装后状态可能变化，推送给 UI
        return {{"ok", ok}};
    });

    ipc.SetHandler(kCmdUninstallDriver, [&](const json& p, std::string& err) -> json {
        const std::string drvId = p.value("driver", std::string());

        /* 【卸载驱动前先检查设备】还有已加载的设备时，那些设备节点占着驱动包，
         * 卸载必然失败（用户只会看到一个语焉不详的失败）。这里先拦住并说清楚。 */
        {
            std::vector<std::string> loaded = cams.AttachedNames();
            if (!loaded.empty()) {
                std::string names;
                for (size_t i = 0; i < loaded.size() && i < 5; ++i) {
                    if (i) names += "、";
                    names += loaded[i];
                }
                if (loaded.size() > 5) names += " 等";
                err = "还有已加载的设备（" + names + "），请先卸载设备再卸载驱动";
                LogLine("[Drv] 驱动卸载失败：%s（仍有已加载的设备：%s）",
                        drvId.c_str(), names.c_str());
                return {};
            }
        }

        bool ok = drv.UninstallDriver(drvId, &err);
        // 同上：给用户看的只有这一行
        if (ok)
            LogLine("[Drv] 驱动卸载成功：%s", drvId.c_str());
        else
            LogLine("[Drv] 驱动卸载失败：%s（%s）", drvId.c_str(),
                    err.empty() ? "原因未知" : err.c_str());
        BroadcastDriverState(ipc, drv);   // 卸载后状态可能变化，推送给 UI
        return {{"ok", ok}};
    });

    ipc.SetHandler(kCmdCheckTestSigning, [&drv](const json&, std::string&) -> json {
        return {{"enabled", drv.IsTestSigningEnabled()}};
    });

    ipc.SetHandler(kCmdEnableTestSigningAndReboot, [&](const json& p, std::string& err) -> json {
        if (!drv.SetTestSigning(true)) {
            err = "设置测试签名失败";
            return {};
        }
        {
            std::lock_guard<std::mutex> lk(ConfigMutex());
            if (p.contains("driver"))
                cfg.pendingInstall.push_back(p["driver"].get<std::string>());
            SaveAll(cfg, cams);
        }
        if (!drv.RebootNow()) {
            err = "发起重启失败，请手动重启";
            return {};
        }
        return {{"rebooting", true}};
    });

    ipc.SetHandler(kCmdGetConfig, [&cfg](const json&, std::string&) -> json {
        std::lock_guard<std::mutex> lk(ConfigMutex());
        json pi = json::array();
        for (auto& d : cfg.pendingInstall)
            pi.push_back(d);
        return {{"driverPromptRemembered", cfg.driverPromptRemembered},
                {"usbipPort", cfg.usbipPort},
                {"isoMode", cfg.isoMode},
                {"purgeGhosts", cfg.purgeGhosts},
                {"pendingInstall", pi},
                // 编解码参数：-1 表示"未设置"（沿用库内默认/环境变量），UI 显示为空
                {"codec", {
                    {"h264KeyInt",    cfg.codec.h264KeyInt},
                    {"h264Crf",       cfg.codec.h264Crf},
                    {"h264BrKbps",    cfg.codec.h264BrKbps},
                    {"h264VbvKbps",   cfg.codec.h264VbvKbps},
                    {"mjpegQuality",  cfg.codec.mjpegQuality},
                    {"idrHoldMs",     cfg.codec.idrHoldMs},
                    {"idrBurstMs",    cfg.codec.idrBurstMs},
                    {"pushPeriodPct", cfg.codec.pushPeriodPct},
                    {"dumpH264",      cfg.codec.dumpH264},
                }}};
    });

    ipc.SetHandler(kCmdSetConfig, [&](const json& p, std::string& err) -> json {
        std::lock_guard<std::mutex> lk(ConfigMutex());
        if (p.contains("driverPromptRemembered"))
            cfg.driverPromptRemembered = p["driverPromptRemembered"].get<bool>();

        // 端口必须校验：越界值以前会被 (uint16_t) 静默截断（65536 -> 0），
        // 服务器监听在端口 0 上却报"已保存"，排查时完全看不出是这里填错。
        bool portChanged = false;
        if (p.contains("usbipPort")) {
            const int port = p["usbipPort"].get<int>();
            if (port < vcam::Config::kUsbipPortMin || port > vcam::Config::kUsbipPortMax) {
                err = "端口必须是 " + std::to_string(vcam::Config::kUsbipPortMin) + "-"
                    + std::to_string(vcam::Config::kUsbipPortMax) + " 之间的整数";
                return {};
            }
            portChanged = (port != cfg.usbipPort);
            cfg.usbipPort = port;
        }

        // 等时数据传输模式（全局）：只认 "push" / "pull"，其它值回落 "push"。
        // 改完对【下一次挂载】生效 —— 模式是 ATTACH 时告知驱动的，已经在跑的
        // 摄像头不受影响（要生效需重新挂载）。
        if (p.contains("isoMode") && p["isoMode"].is_string()) {
            cfg.isoMode = vcam::Config::SanitizeIsoMode(
                p["isoMode"].get<std::string>());
        }

        // 卸载后是否清幽灵节点（全局）。缺省不动（保持配置文件里的值）。
        if (p.contains("purgeGhosts") && p["purgeGhosts"].is_boolean())
            cfg.purgeGhosts = p["purgeGhosts"].get<bool>();

        if (p.contains("codec") && p["codec"].is_object()) {
            const auto& c = p["codec"];
            if (c.contains("h264KeyInt"))    cfg.codec.h264KeyInt    = c["h264KeyInt"].get<int>();
            if (c.contains("h264Crf"))       cfg.codec.h264Crf       = c["h264Crf"].get<int>();
            if (c.contains("h264BrKbps"))    cfg.codec.h264BrKbps    = c["h264BrKbps"].get<int>();
            if (c.contains("h264VbvKbps"))   cfg.codec.h264VbvKbps   = c["h264VbvKbps"].get<int>();
            if (c.contains("mjpegQuality"))  cfg.codec.mjpegQuality  = c["mjpegQuality"].get<int>();
            if (c.contains("idrHoldMs"))     cfg.codec.idrHoldMs     = c["idrHoldMs"].get<int>();
            if (c.contains("idrBurstMs"))    cfg.codec.idrBurstMs    = c["idrBurstMs"].get<int>();
            if (c.contains("pushPeriodPct")) cfg.codec.pushPeriodPct = c["pushPeriodPct"].get<int>();
            if (c.contains("dumpH264"))      cfg.codec.dumpH264      = c["dumpH264"].get<int>();
        }

        cfg.SanitizeCodec();   // 越界值在落盘前收进合法区间
        SaveAll(cfg, cams);
        // 等时传输模式立即下发：同 SetCodec，挂载时才被读取，改完对下一次
        // 挂载生效（已在跑的摄像头要重新挂载才会换模式）。
        cams.SetIsoMode(cfg.isoMode);
        // 卸载后是否清幽灵节点：同 SetIsoMode，改完立即生效（卸载路径读它）
        cams.SetPurgeGhosts(cfg.purgeGhosts);
        // 立即下发到控制器：挂载时经 CamConfig 传给引擎（唯一通路，不再有
        // 环境变量）。参数在"挂载/开始播放"时才被读取，所以改完对下一次
        // 挂载生效，不必重启后台。
        cams.SetCodec(cfg.codec);

        // 端口只在服务器【创建】时被读取（EnsureNetServerLocked），已经在跑的
        // 服务器不会改用新端口。以前界面一律提示"已保存"，用户以为改了就生效。
        // 这里把"需要重启服务器"这件事明确回给前端。
        return {{"saved", true}, {"serverPortPending", portChanged && cams.ServerRunning()}};
    });

    // 探测视频文件：返回 {width, height, fps, format}，供"添加摄像头"自动填充
    // （参考 VCamLocalGUI LocalCameraController::probeVideo）
    ipc.SetHandler(kCmdProbeVideo, [](const json& p, std::string& err) -> json {
        std::string path = p.value("path", std::string());
        if (path.empty()) {
            err = "缺少 path 参数";
            return {};
        }
        // 【必须走库内 C 接口】以前这里直接构造 VideoDecoder（DLL 导出的 C++ 类）：
        // 静态 CRT 下每个模块各一套堆，跨模块的 C++ 对象会在 Debug 下命中
        // debug_heap.cpp:996 `_acrt_first_block == header`。详见 frame_source.h。
        VCAM_VIDEO_INFO info;
        if (!frame_source_probe_video(path.c_str(), &info)) {
            err = "无法打开视频文件";
            return {};
        }
        const int w = info.width;
        const int h = info.height;
        json out = {{"width", w}, {"height", h}, {"fps", info.fps}};
        const std::string codec = info.codec;
        if (codec == "mjpeg")             out["format"] = "mjpeg";
        else if (codec == "h264")         out["format"] = "h264";
        else if (codec == "hevc")         out["format"] = "h265";
        else if (codec == "rawvideo" ||
                 codec == "yuyv422")      out["format"] = "yuy2";
        else                              out["format"] = codec;
        // 文件是否含音频流 + 真实音频参数：UI 据此决定是否出现"是否添加声音"勾选框，
        // 并把采样率/声道自动填进配置（与文件一致可避免运行期重采样导致的不同步）
        out["hasAudio"]      = (info.hasAudio != 0);
        out["audioRate"]     = info.audioRate;
        out["audioChannels"] = info.audioChannels;
        return out;
    });

    // 探测音频文件：返回 {rate, channels, bits}，供"添加麦克风"选完文件自动回填
    // 采样率 / 声道。走新麦克风库的 VCamMicDevProbeFile —— 只读容器 / 流信息、
    // 不解码，很快；而且与库内实际播放是同一套解析，回填值一定对得上。
    ipc.SetHandler(kCmdProbeAudio, [](const json& p, std::string& err) -> json {
        const std::string path = p.value("path", std::string());
        if (path.empty()) {
            err = "缺少 path 参数";
            return {};
        }
        ULONG rate = 0, channels = 0, bits = 0;
        const std::wstring wpath = vcam::Utf8ToWide(path);
        if (VCamMicDevProbeFile(wpath.c_str(), &rate, &channels, &bits) != 0) {
            err = "打不开该音频文件（或文件里没有音频流）";
            return {};
        }
        return {{"rate", (int)rate}, {"channels", (int)channels}, {"bits", (int)bits}};
    });
}

} // namespace vcam
