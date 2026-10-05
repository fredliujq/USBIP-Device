// CameraManager.cpp - 摄像头列表管理 + 引擎操作实现
// 本地挂载：vcambus -> VcamBusDevice（VCamBus SDK，CameraApp 同款）
//   （usbip-win2 本地 vhci 模式已移除：只保留它的网络摄像头模式）
// 网络挂载：UsbipServer + FrameSource（USB/IP 服务器，参考 VCamUSBIP）。
#include "CameraManager.h"

#include <cstdlib>   // strtoul
#include <chrono>
#include <thread>

#include "DriverManager.h"
#include "Log.h"
#include "engine/local/composite_device.h"   // 复合库后端（源 + 视频设备 + 音频设备）
#include "engine/local/mic_device.h"         // 纯麦克风设备（type=mic，MicDevice 库）
#include "engine/local/vcam_device_common.h" // vcam::Utf8ToWide（清幽灵时认领音频端点用）

namespace vcam {

using nlohmann::json;

namespace {

// CodecCfg -> CamConfig 的编解码参数。
//
// 两套结构对"未设置"的表达不同，必须在这里换算，不能原样搬运：
//   CodecCfg（配置层）：-1 = 未设置；0 在多项上是合法的显式值
//                      （VbvKbps=0 不限制、IdrHoldMs=0 关闭、IdrBurstMs=0 关闭）
//   CamConfig（引擎层）：与 VCAM_SOURCE_DESC 同契约 —— Crf<=0 = 库内默认，
//                      VbvKbps / IdrHoldMs / IdrBurstMs <0 = 库内默认
// 所以只有 VbvKbps / IdrHoldMs / IdrBurstMs 这三项可以直接透传（含 0），
// 其余要先把 -1 归到"引擎默认值"。
// 全局编解码参数 -> CamConfig。
void ApplyCodecToCamConfig(CamConfig& cfg, const CodecCfg& codec)
{
    cfg.mjpegQuality  = codec.mjpegQuality > 0 ? codec.mjpegQuality : 0;
    cfg.h264KeyInt    = codec.h264KeyInt    > 0 ? codec.h264KeyInt : 0;
    cfg.h264Crf       = codec.h264Crf       > 0 ? codec.h264Crf    : 0;
    cfg.h264BrKbps    = codec.h264BrKbps    > 0 ? codec.h264BrKbps : 0;
    cfg.pushPeriodPct = codec.pushPeriodPct > 0 ? codec.pushPeriodPct : 0;
    cfg.dumpH264      = codec.dumpH264      > 0 ? 1 : 0;
    // 这三项的 -1 / 0 / >0 在两层语义一致，直接透传
    cfg.h264VbvKbps   = codec.h264VbvKbps;
    cfg.idrHoldMs     = codec.idrHoldMs;
    cfg.idrBurstMs    = codec.idrBurstMs;
}

// 用【摄像头自己的】编码参数覆盖 cam 级结果。
//
// 只有三项可按摄像头区分（见 Config.h 的 CamCodecCfg）：
//   MJPEG 画质 / H.264 质量(CRF) / H.264 码率；其余一律用全局值。
// -1 表示"跟随全局"，此时保留 ApplyCodecToCamConfig 已经填好的全局结果。
//
// 注意 h264BrKbps 的 0 是【有意义的显式值】（0 = 用 CRF 质量模式），
// 不能当成"未设置"跳过 —— 否则摄像头永远改不回质量模式。
void ApplyCameraCodecOverride(CamConfig& cfg, const CamCodecCfg& cc)
{
    if (cc.mjpegQuality >= 0)
        cfg.mjpegQuality = cc.mjpegQuality;
    if (cc.h264Crf >= 0)
        cfg.h264Crf = cc.h264Crf;
    if (cc.h264BrKbps >= 0)
        cfg.h264BrKbps = cc.h264BrKbps;
}

// 播放列表首项（videoPath 兼容镜像用；列表为空返回空串）
std::string FirstVideoPath(const std::vector<std::string>& v)
{
    return v.empty() ? std::string() : v.front();
}

// 本地引擎配置（VCamLocalGUI 的 CamConfig）
// isoMode 是全局项（Config::isoMode → CameraManager::m_isoMode），只对本地
// 有意义：网络 USB/IP 路径由 usbip 自己的机制决定数据方向。
CamConfig ToLocalConfig(const Cam& c, const CodecCfg& codec,
                        const std::string& isoMode, bool purgeGhosts)
{
    CamConfig cfg;
    // 卸载后是否清幽灵节点（全局配置 → CamConfig → 引擎，卸载线程用它决定做不做）
    cfg.purgeGhosts = purgeGhosts;
    cfg.name      = c.name.empty() ? "VCam Local Camera" : c.name;
    cfg.width     = c.width;
    cfg.height    = c.height;
    cfg.fps       = c.fps;
    cfg.format    = c.format.empty() ? "yuy2" : c.format;
    cfg.vid       = c.vid.empty() ? "0xBB20" : c.vid;
    cfg.pid       = c.pid.empty() ? "0xCC10" : c.pid;
    cfg.videoPaths = c.videoPaths;                  // 播放列表（顺序即播放顺序）
    cfg.videoPath  = FirstVideoPath(c.videoPaths);  // 兼容镜像
    cfg.usbVersion = c.usbVersion.empty() ? "USB2.0" : c.usbVersion;
    /* UVC 版本号（描述符 bcdUVC）："1.0" / "1.1" / "1.5"，空 = 1.5。
     * 【必须显式填】CamConfig 的默认值是 "1.5"，漏填就会把用户的 1.1/1.0 悄悄
     * 变成 1.5 —— 表现为"界面配了 1.1，挂载日志却是 uvc=1.5"。 */
    cfg.uvcVersion = c.uvcVersion.empty() ? "1.5" : c.uvcVersion;
    cfg.isoMode    = isoMode;                   // 等时传输模式（全局项，见上）
    ApplyCodecToCamConfig(cfg, codec);          // 全局参数
    ApplyCameraCodecOverride(cfg, c.codec);     // 本摄像头覆盖这三项
    // 虚拟麦克风（UAC）+ 设备 GUID（只有本地 vcambus 路径会挂 CC20 / 用 GUID）
    cfg.audioEnabled  = c.audioEnabled;
    cfg.audioRate     = c.audioRate;
    cfg.audioChannels = c.audioChannels;
    cfg.audioVolume   = c.audioVolume;
    cfg.videoGuid     = c.videoGuid;
    cfg.audioGuid     = c.audioGuid;
    return cfg;
}

// 网络引擎配置（Cam -> CamConfig）。UVC 描述符 / 服务器注册的细节由
// UsbipCameraDevice 自己负责，控制器不再接触 UvcDevice::Config。
CamConfig ToNetCamConfig(const Cam& c, const CodecCfg& codec)
{
    CamConfig cfg;
    cfg.name       = c.name.empty() ? "VCam Net Camera" : c.name;
    cfg.width      = c.width;
    cfg.height     = c.height;
    cfg.fps        = c.fps;
    cfg.format     = c.format.empty() ? "yuy2" : c.format;
    cfg.videoPaths = c.videoPaths;                  // 播放列表
    cfg.videoPath  = FirstVideoPath(c.videoPaths);  // 兼容镜像
    cfg.vid        = c.vid.empty() ? "0xBB20" : c.vid;
    cfg.pid        = c.pid.empty() ? "0xCC10" : c.pid;
    cfg.usbVersion = c.usbVersion.empty() ? "USB2.0" : c.usbVersion;
    cfg.uvcVersion = c.uvcVersion.empty() ? "1.5" : c.uvcVersion;   // 见本地路径注释
    // 网络路径此前把 MJPEG 质量写死 50，配置对它不起作用；现在同本地一起走
    // ApplyCodecToCamConfig（未设置给 0，由库内按分辨率自动分档）。
    ApplyCodecToCamConfig(cfg, codec);          // 全局参数
    ApplyCameraCodecOverride(cfg, c.codec);     // 本摄像头覆盖这三项
    return cfg;
}

} // namespace

CameraManager::CameraManager() {}

CameraManager::~CameraManager()
{
    Shutdown();
}

void CameraManager::Shutdown()
{
    if (m_shutdownDone)
        return;              // main 已显式调过；析构时不再重复（退出期日志静态状态可能已销毁）
    m_shutdownDone = true;

    bool hadLocal = false;
    bool purgeGhosts = true;         // 锁内从配置取（见下）
    // 清幽灵时认领音频端点用的名字（端点节点不带设备线索，只能按名字匹配）：
    // 系统的音频端点名形如 "<类别名> (<设备名>)"（如 "麦克风 (1k@30-2)"），里面已含
    // 完整设备名 —— 按【裸设备名】子串匹配即可。库里不再给麦名拼 " 麦克风" 后缀，
    // 这里也就不要再拼（拼了反而匹配不上，端点名里根本没有那个后缀）。
    std::vector<std::wstring> ghostHints;
    std::vector<std::shared_ptr<ICamTransport>> devs;
    std::shared_ptr<UsbipServer> server;
    {
        std::lock_guard<std::mutex> lock(m_mx);
        purgeGhosts = m_purgeGhosts;      // 锁内取一次，锁外清理时用
        for (const auto& c : m_cams) {
            const std::wstring n = vcam::Utf8ToWide(c.name);
            if (!n.empty())
                ghostHints.push_back(n);
        }
        // 只有本地设备（复合摄像头 / 纯麦克风，都挂在 vcambus 总线上）卸载后才会
        // 留下需要清理的幽灵节点，故单独统计
        for (auto& c : m_cams) {
            if ((c.type == "local" || c.type == "mic") && m_devices.count(c.id)) {
                hadLocal = true;
                break;
            }
        }
        if (hadLocal) {
            // 逐个记日志：不写的话退出日志里看不出卸了谁，和"没卸载"无法区分。
            for (auto& kv : m_devices)
                LogLine("[Cam] 退出：卸载 camera id=%d", kv.first);
        }
        // 锁内只做"摘出来"，实际停止放到锁外（停帧源 / PnP 卸载都慢）。
        for (auto& kv : m_devices)
            devs.push_back(kv.second);
        m_devices.clear();
        server = m_server;
        m_server.reset();
        m_serverRunning = false;
        for (auto& c : m_cams)
            c.status = "idle";
    }
    // 必须先停摄像头再停服务器：网络摄像头的帧源线程会回调服务器，
    // 服务器先析构会 use-after-free。
    for (auto& d : devs)
        d->stop();
    if (server)
        server->stop();

    // 卸载会留下"非存在设备"节点（设备管理器 -> 显示隐藏设备 里的灰摄像头），
    // 与 Detach() 同样处理。这里【必须同步做】：进程马上就要退出，Detach() 那种
    // detach 线程会被 ExitProcess 直接掐掉，等于没清。
    // PnP 收尾需要时间：每轮等 500ms，有删到就再扫一轮（Parent 会在子节点删完
    // 后才变成幽灵），最多 4 轮。没有本地摄像头时直接跳过，不拖慢退出。
    // 配置里关掉"清幽灵"就到此为止：不碰系统里的任何设备节点（用户自己处理）
    if (!hadLocal || !purgeGhosts)
        return;
    DriverManager().PurgeVcamGhostsWithRetry(ghostHints);
}

void CameraManager::SetLogSink(LogSink sink, void* ctx)
{
    m_logSink = sink;
    m_logCtx = ctx;
}

void CameraManager::SetStatusLocked(int id, const std::string& status)
{
    Cam* c = FindLocked(id);
    if (c)
        c->status = status;
}

void CameraManager::EmitChangedLocked()
{
    // 状态变化事件由 Handlers 层在命令完成后广播（BroadcastCameras）。
}

Cam* CameraManager::FindLocked(int id)
{
    for (auto& c : m_cams)
        if (c.id == id)
            return &c;
    return nullptr;
}

void CameraManager::LoadFromConfig(const std::vector<CameraCfg>& cfgs)
{
    std::lock_guard<std::mutex> lock(m_mx);
    m_cams.clear();
    for (auto& c : cfgs) {
        // 重复 id 必须在这里挡掉：FindLocked 只命中第一个、Remove 只删第一个，
        // 另一个会变成"永远不可达"的僵尸项，而且每次 Save 都原样写回，
        // 形成永久残留（手工改过 config.json 时很容易踩到）。
        if (FindLocked(c.id) != nullptr) {
            LogLine("[Cam] 跳过重复 id=%d 的配置项（name=%s）", c.id, c.name.c_str());
            continue;
        }
        Cam cam;
        cam.id = c.id;
        cam.type = c.type;
        cam.name = c.name;
        cam.width = c.width;
        cam.height = c.height;
        cam.fps = c.fps;
        cam.format = c.format.empty() ? "yuy2" : c.format;
        cam.videoPaths = c.videoPaths;
        cam.vid = c.vid;
        cam.pid = c.pid;
        cam.uvcVersion = c.uvcVersion;
        cam.usbVersion = c.usbVersion;
        cam.driver     = c.driver.empty() ? "auto" : c.driver;
        cam.engine     = c.engine.empty() ? "composite" : c.engine;
        cam.codec      = c.codec;
        cam.audioEnabled  = c.audioEnabled;
        cam.audioRate     = c.audioRate > 0 ? c.audioRate : 48000;
        cam.audioChannels = c.audioChannels > 0 ? c.audioChannels : 1;
        cam.audioVolume   = (c.audioVolume >= 0 && c.audioVolume <= 100) ? c.audioVolume : 100;
        cam.videoGuid     = c.videoGuid;
        cam.audioGuid     = c.audioGuid;
        cam.audioFile     = c.audioFile;
        cam.status = "idle";
        if (cam.id >= m_nextId)
            m_nextId = cam.id + 1;
        m_cams.push_back(std::move(cam));
    }
    LogLine("[Cam] loaded %zu cameras from config", m_cams.size());
}

void CameraManager::FillConfig(std::vector<CameraCfg>& out) const
{
    std::lock_guard<std::mutex> lock(m_mx);
    out.clear();
    for (auto& c : m_cams) {
        CameraCfg cfg;
        cfg.id = c.id;
        cfg.type = c.type;
        cfg.name = c.name;
        cfg.width = c.width;
        cfg.height = c.height;
        cfg.fps = c.fps;
        cfg.format = c.format;
        cfg.videoPaths = c.videoPaths;
        cfg.vid = c.vid;
        cfg.pid = c.pid;
        cfg.uvcVersion = c.uvcVersion;
        cfg.usbVersion = c.usbVersion;
        cfg.driver     = c.driver;
        cfg.engine     = c.engine;
        cfg.codec      = c.codec;
        cfg.audioEnabled  = c.audioEnabled;
        cfg.audioRate     = c.audioRate;
        cfg.audioChannels = c.audioChannels;
        cfg.audioVolume   = c.audioVolume;
        cfg.videoGuid     = c.videoGuid;
        cfg.audioGuid     = c.audioGuid;
        cfg.audioFile     = c.audioFile;
        out.push_back(std::move(cfg));
    }
}

int CameraManager::Add(const CameraCfg& cfg)
{
    std::lock_guard<std::mutex> lock(m_mx);
    Cam cam;
    cam.id = m_nextId++;
    cam.type = cfg.type.empty() ? "local" : cfg.type;
    cam.name = cfg.name.empty()
                   ? (cam.type == "net" ? "网络摄像头"
                                        : (cam.type == "mic" ? "虚拟麦克风" : "本地摄像头"))
                   : cfg.name;
    cam.width = cfg.width > 0 ? cfg.width : 640;
    cam.height = cfg.height > 0 ? cfg.height : 480;
    cam.fps = cfg.fps > 0 ? cfg.fps : 30;
    cam.format = cfg.format.empty() ? "yuy2" : cfg.format;
    cam.videoPaths = cfg.videoPaths;
    cam.vid = cfg.vid;
    cam.pid = cfg.pid;
    cam.uvcVersion = cfg.uvcVersion;
    cam.usbVersion = cfg.usbVersion;
    cam.driver     = cfg.driver.empty() ? "auto" : cfg.driver;
    cam.engine     = cfg.engine.empty() ? "composite" : cfg.engine;
    cam.codec      = cfg.codec;
    cam.audioEnabled  = cfg.audioEnabled;
    cam.audioRate     = cfg.audioRate > 0 ? cfg.audioRate : 48000;
    cam.audioChannels = cfg.audioChannels > 0 ? cfg.audioChannels : 1;
    cam.audioVolume   = (cfg.audioVolume >= 0 && cfg.audioVolume <= 100) ? cfg.audioVolume : 100;
    cam.videoGuid     = cfg.videoGuid;
    cam.audioGuid     = cfg.audioGuid;
    cam.audioFile     = cfg.audioFile;
    cam.status = "idle";
    m_cams.push_back(std::move(cam));
    // 用户口径：界面"添加设备"的结果（中文 + 设备名）。
    // 【用 m_cams.back() 而不是 cam】上一行刚 std::move 过，cam.name 已经被搬空，
    // 原来那行打出来名字是空的（顺带修掉）。
    LogLine("[Cam] 已添加设备：%s", m_cams.back().name.c_str());
    return cam.id;
}

bool CameraManager::Remove(int id)
{
    std::lock_guard<std::mutex> lock(m_mx);
    Cam* cam = FindLocked(id);
    if (!cam)
        return false;

    // 已挂载的禁止删除。UI 层已先禁用删除按钮，这里做后端兜底（IPC 也可被
    // 其它客户端 / 脚本直接调用）。
    //
    // 【不再】走"先卸载再删除"：那条路径要触发 PnP 摘设备，慢且状态脆弱
    // （卸载一个网络摄像头曾导致其它已挂载相机一起被卸载，2026-08-28 用户反馈）。
    if (cam->status == "attached" || cam->status == "streaming") {
        LogLine("[Cam] 拒绝删除已挂载的摄像头 id=%d（请先卸载）", id);
        return false;
    }

    for (auto it = m_cams.begin(); it != m_cams.end(); ++it) {
        if (it->id == id) {
            // 用户口径：中文 + 【设备名】（不带 id —— id 对不上是哪台设备）。
            // Release 白名单里有 "已删除设备"，所以这行会显示给用户。
            LogLine("[Cam] 已删除设备：%s", it->name.c_str());
            m_cams.erase(it);
            return true;
        }
    }
    return false;
}

bool CameraManager::Update(int id, const CameraCfg& cfg)
{
    std::lock_guard<std::mutex> lock(m_mx);
    Cam* cam = FindLocked(id);
    if (!cam)
        return false;

    // 已挂载的禁止编辑。分辨率 / 格式 / 视频文件都是挂载时写进 UVC 描述符的，
    // 运行期改不动。
    //
    // 【不再】走 "卸载 -> 改参数 -> 重新挂载"：那条路径要触发 PnP 摘设备 +
    // 重新枚举，慢且脆弱 —— 命令超时会被前端判成"保存失败"并弹出模态错误框，
    // 把主窗口整片禁用（表现为"操作列按钮全灰、一个都按不了"）。
    // UI 层已先禁用编辑按钮，这里做后端兜底。
    if (cam->status == "attached" || cam->status == "streaming") {
        LogLine("[Cam] 拒绝编辑已挂载的摄像头 id=%d（请先卸载）", id);
        return false;
    }

    // 覆盖字段（与 Add 相同的规范化规则）
    if (!cfg.type.empty())
        cam->type = cfg.type;
    cam->name     = cfg.name.empty()
                        ? (cam->type == "net" ? "网络摄像头"
                                              : (cam->type == "mic" ? "虚拟麦克风"
                                                                    : "本地摄像头"))
                        : cfg.name;
    cam->width    = cfg.width  > 0 ? cfg.width  : 640;
    cam->height   = cfg.height > 0 ? cfg.height : 480;
    cam->fps      = cfg.fps    > 0 ? cfg.fps    : 30;
    cam->format   = cfg.format.empty() ? "yuy2" : cfg.format;
    cam->videoPaths = cfg.videoPaths;
    cam->vid      = cfg.vid;
    cam->pid      = cfg.pid;
    cam->uvcVersion = cfg.uvcVersion;
    cam->usbVersion = cfg.usbVersion;
    cam->driver   = cfg.driver.empty() ? "auto" : cfg.driver;
    cam->engine   = cfg.engine.empty() ? "composite" : cfg.engine;
    cam->codec    = cfg.codec;
    // 虚拟麦克风（UAC）
    cam->audioEnabled  = cfg.audioEnabled;
    cam->audioRate     = cfg.audioRate > 0 ? cfg.audioRate : 48000;
    cam->audioChannels = cfg.audioChannels > 0 ? cfg.audioChannels : 1;
    // 音量：上层没传（<=0）就保留原值 —— 编辑对话框不调音量，不能把滑块值冲回 100。
    if (cfg.audioVolume > 0)
        cam->audioVolume = cfg.audioVolume;
    // 设备 GUID：【改配置不变】—— 上层没传（空串）就保留原值，后端绝不在这里重生成。
    if (!cfg.videoGuid.empty())
        cam->videoGuid = cfg.videoGuid;
    if (!cfg.audioGuid.empty())
        cam->audioGuid = cfg.audioGuid;
    // 纯麦克风的音源文件：空串是【有意义的值】（= 改回库内合成音），所以无条件赋值；
    // 摄像头没有这一项，传空串等于不变。
    cam->audioFile = cfg.audioFile;
    cam->status   = "idle";

    // 用户口径：界面"修改设备"的结果（中文 + 设备名）
    LogLine("[Cam] 已修改设备：%s", cam->name.c_str());
    return true;
}

bool CameraManager::SetVideoPlaylist(int id, const std::vector<std::string>& paths)
{
    std::shared_ptr<ICamTransport> dev;
    {
        std::lock_guard<std::mutex> lock(m_mx);
        Cam* cam = FindLocked(id);
        if (!cam)
            return false;

        cam->videoPaths = paths;

        // 已挂载时把新列表热替换给正在跑的设备：推流库不打断当前正在播的文件，
        // 从下一个文件边界生效，所以既不用卸载重挂，也不用改 status。
        auto it = m_devices.find(id);
        if (it != m_devices.end())
            dev = it->second;              // 引用计数保证锁外有效
    }

    // 锁外调用：内部要动推流线程的列表（避免和挂载/卸载抢 m_mx）
    if (dev)
        dev->setVideoPlaylist(paths);

    LogLine("[Cam] 播放列表已更新 id=%d，共 %zu 个文件", id, paths.size());
    return true;
}

std::vector<std::string> CameraManager::AttachedNames() const
{
    std::vector<std::string> out;
    std::lock_guard<std::mutex> lock(m_mx);
    for (const auto& c : m_cams) {
        const bool busy = m_devices.count(c.id) != 0 || m_attaching.count(c.id) != 0 ||
                          c.status == "attached" || c.status == "streaming";
        if (busy)
            out.push_back(c.name.empty() ? std::string("(未命名设备)") : c.name);
    }
    return out;
}

bool CameraManager::SetMicVolume(int id, int volume)
{
    if (volume < 0)   volume = 0;
    if (volume > 100) volume = 100;

    std::shared_ptr<ICamTransport> dev;
    {
        std::lock_guard<std::mutex> lock(m_mx);
        Cam* cam = FindLocked(id);
        if (!cam)
            return false;

        cam->audioVolume = volume;

        // 已挂载且启用了麦克风时热调音量：库内增益立即生效，不打断推流。
        auto it = m_devices.find(id);
        if (it != m_devices.end())
            dev = it->second;              // 引用计数保证锁外有效
    }

    if (dev)
        dev->setMicVolume(volume);         // 锁外调用（与挂载/卸载抢锁同理）

    LogLine("[Cam] 麦克风音量已更新 id=%d volume=%d%%", id, volume);
    return true;
}

void CameraManager::OnMicVolumeChanged(int id, int percent)
{
    if (percent < 0)   percent = 0;
    if (percent > 100) percent = 100;

    MicVolumeCb cb;
    {
        std::lock_guard<std::mutex> lock(m_mx);
        Cam* cam = FindLocked(id);
        if (!cam)
            return;                        // 已经删掉了：丢弃
        if (cam->audioVolume == percent)
            return;                        // 值没变（多半是"界面改音量"的回声）：不打扰界面
        cam->audioVolume = percent;        // 记进内存：之后刷新列表 / 重新挂载都用新值
        cb = m_micVolumeCb;
    }
    // 锁外广播：回调来自设备库的控制线程，广播里要写客户端管道，别把控制器锁占住。
    // 【这里不打日志】：拖动系统音量滑块一次会来上百个 SET_CUR，逐条打印会把日志
    // 刷满（复合设备那条链路当初也是为这个屏蔽高频日志的）；界面侧另有防抖回填。
    if (cb)
        cb(id, percent);
}

json CameraManager::ListJson() const
{
    // 两段式：先在锁内取快照（含设备的 shared_ptr 副本），再在锁外查询引擎状态。
    //
    // 不能在持锁时调 streaming()：它要查库内状态（本地 composite_is_streaming
    // / 网络客户端活动检测），慢或卡住时，UI 每秒一次的 listCameras 会和所有
    // 挂载 / 卸载操作一起被堵住 —— 表现为"挂载时界面卡住、状态列不刷新"。
    struct Row {
        Cam                        cam;
        std::shared_ptr<ICamTransport> dev;   // 未挂载为空
    };
    std::vector<Row> rows;
    {
        std::lock_guard<std::mutex> lock(m_mx);
        rows.reserve(m_cams.size());
        for (auto& c : m_cams) {
            Row r;
            r.cam = c;                      // 值拷贝：锁外不再触碰 m_cams
            if (c.status == "attached") {
                auto it = m_devices.find(c.id);
                if (it != m_devices.end())
                    r.dev = it->second;     // 引用计数保证锁外有效
            }
            rows.push_back(std::move(r));
        }
    }

    json arr = json::array();
    for (auto& r : rows) {
        // 播放状态由各自实现提供（streaming = 是否正在播放；
        // clientConnected = usbip 客户端是否已 attach，本地恒 false）。
        std::string st = r.cam.status;
        bool clientConnected = false;
        if (r.dev) {
            if (r.dev->streaming())
                st = "streaming";
            clientConnected = r.dev->clientConnected();

            /* 播放 / 停止播放事件（用户口径）：主机开合流没有回调链到后端（复合库只给
             * "是否在播"查询），而界面本来就在周期性拉这个列表 —— 在这里做边沿检测，
             * 记一行 "[Cam] 开播：<设备名>" / "关播：<设备名>"（不带端口等内部字段）。
             * 日志节奏与界面显示一致；设备名从快照取，不必再查表。
             * 【锁内只更新状态表，日志放到锁外打】——日志要写文件 / 推 IPC，别占着
             * 控制器锁。 */
            const bool playing = (st == "streaming");
            bool edge = false;
            {
                std::lock_guard<std::mutex> lk2(m_mx);
                auto it = m_lastPlaying.find(r.cam.id);
                const bool before = (it != m_lastPlaying.end()) && it->second;
                if (playing != before) {
                    m_lastPlaying[r.cam.id] = playing;
                    edge = true;
                }
            }
            if (edge)
                LogLine("[Cam] %s：%s", playing ? "开播" : "关播", r.cam.name.c_str());
        }
        arr.push_back({
            {"id", r.cam.id}, {"type", r.cam.type}, {"name", r.cam.name},
            {"width", r.cam.width}, {"height", r.cam.height}, {"fps", r.cam.fps},
            {"format", r.cam.format},
            // 播放列表（顺序即播放顺序）+ videoPath 兼容镜像（= 首项）
            {"videoPaths", r.cam.videoPaths},
            {"videoPath", FirstVideoPath(r.cam.videoPaths)},
            {"engine", r.cam.engine.empty() ? "composite" : r.cam.engine},
            {"vid", r.cam.vid}, {"pid", r.cam.pid},
            {"uvcVersion", r.cam.uvcVersion}, {"usbVersion", r.cam.usbVersion},
            {"driver", r.cam.driver},
            // 虚拟麦克风（UAC）+ 设备 GUID（UI 用它显示麦克风子行、编辑时原样回传）
            {"audioEnabled", r.cam.audioEnabled},
            {"audioRate", r.cam.audioRate},
            {"audioChannels", r.cam.audioChannels},
            {"audioVolume", r.cam.audioVolume},
            {"videoGuid", r.cam.videoGuid},
            {"audioGuid", r.cam.audioGuid},
            // 纯麦克风的音源文件（空 = 库内合成音）；编辑麦克风时回填
            {"audioFile", r.cam.audioFile},
            {"status", st},
            {"clientConnected", clientConnected},
            // 本摄像头独立的编码参数（-1 = 跟随全局）；编辑对话框用它预填
            {"codec", {
                {"mjpegQuality", r.cam.codec.mjpegQuality},
                {"h264Crf",      r.cam.codec.h264Crf},
                {"h264BrKbps",   r.cam.codec.h264BrKbps},
            }},
        });
    }
    return arr;
}

// ---------------------------------------------------------------------------
// 引擎操作
// ---------------------------------------------------------------------------

bool CameraManager::Attach(int id, std::string* err)
{
    // 三段式：锁内取参数 -> 锁外做慢操作 -> 锁内写回结果。
    //
    // 挂载要做的事都很慢：驱动检测（SetupDi 全设备枚举）、启动 USB/IP 服务器、
    // 复合库的 composite_attach_camera（挂设备 + 装载画面源）。以前全程持
    // 控制器锁，一次挂载会把 UI 每秒一次的 listCameras 和所有其它操作一起堵住
    // —— 表现为"点挂载后界面卡住、状态列不刷新"。
    CamConfig cfg;
    std::string type;
    std::string audioFile;      // 纯麦克风（type=mic）的音源文件，锁外交给设备用
    std::shared_ptr<UsbipServer> server;
    {
        std::lock_guard<std::mutex> lock(m_mx);
        Cam* cam = FindLocked(id);
        if (!cam) {
            LogLine("[Cam] attach id=%d 失败：摄像头不存在", id);
            if (err) *err = "摄像头不存在（可能已被删除）";
            return false;
        }
        if (cam->status == "attached" || cam->status == "streaming" || m_devices.count(id))
            return true;   // 已挂载

        // 防并发重复挂载同一个 id（两个客户端同时发 attachCamera）
        if (!m_attaching.insert(id).second)
            return true;   // 已有一次挂载在进行，交给它

        type   = cam->type;
        // 纯麦克风的音源文件：start() 成功后要在锁外交给库，先在这里取出来
        audioFile = cam->audioFile;
        cfg  = (type == "net") ? ToNetCamConfig(*cam, m_codec)
                               : ToLocalConfig(*cam, m_codec, m_isoMode, m_purgeGhosts);
        // 网络摄像头共用一台服务器：取 shared_ptr 副本，锁外使用期间不会被
        // StopServer 析构掉。
        if (type == "net")
            server = m_server;   // 可能为空 -> 下面启动
    }

    // ---- 以下全部在锁外 ----
    std::shared_ptr<ICamTransport> dev;
    std::string why;

    if (type == "net") {
        if (!server) {
            std::string srvErr;
            {
                std::lock_guard<std::mutex> lock(m_mx);
                if (EnsureNetServerLocked(&srvErr))
                    server = m_server;
            }
            why = srvErr;
        }
        if (!server) {
            if (why.empty()) why = "USB/IP 服务器启动失败";
            LogLine("[Cam] net attach id=%d 失败：%s", id, why.c_str());
            if (err) *err = why;
            FinishAttaching(id, nullptr, "error");
            return false;
        }
        dev = std::make_shared<UsbipCameraDevice>(server);
    } else if (type == "mic") {
        // 纯麦克风设备（type=mic）：只挂一台 UAC 麦克风，不出视频。
        // 用 MicDevice 库（micdev-D.dll，VCamMicDev*）——它是 audio 库的独立副本，
        // 原库与复合后端都不受影响。
        DriverManager drv;
        if (!drv.Detect("vcambus").installed) {
            why = "本地挂载失败：vcambus 驱动未安装（设置 → 驱动管理）";
            LogLine("[Cam] attach id=%d 失败：vcambus 驱动未安装", id);
            if (err) *err = why;
            FinishAttaching(id, nullptr, "error");
            return false;
        }
        dev = std::make_shared<MicDevice>();
    } else {
        // local：本地挂载（usbip-win2 的本地 vhci 模式已移除，它只用于网络摄像头）
        // 媒体源只有一条路：复合库（源 + 推流都在 composite-D.dll 内）
        DriverManager drv;
        if (!drv.Detect("vcambus").installed) {
            why = "本地挂载失败：vcambus 驱动未安装（设置 → 驱动管理）";
            LogLine("[Cam] attach id=%d 失败：vcambus 驱动未安装", id);
            if (err) *err = why;
            FinishAttaching(id, nullptr, "error");
            return false;
        }
        dev = std::make_shared<CompositeDevice>();
    }

    if (!dev->start(cfg)) {
        if (why.empty()) {
            if (auto* comp = dynamic_cast<CompositeDevice*>(dev.get()))
                why = comp->lastError();
            else if (auto* mic = dynamic_cast<MicDevice*>(dev.get()))
                why = mic->lastError();
        }
        if (why.empty()) {
            why = (type == "net") ? "网络摄像头注册失败（详见 [Net] 日志）"
                                  : "本地挂载失败（详见 [VCamBus] 日志）";
        }
        // 用户口径：界面"加载设备"失败的结果（中文 + 设备名 + 原因）
        LogLine("[Cam] 加载设备失败：%s（%s）", cfg.name.c_str(), why.c_str());
        if (err) *err = why;
        FinishAttaching(id, nullptr, "error");
        return false;
    }

    // 纯麦克风：音源文件（可选）在设备起来后交给新麦克风库播放。
    // 走的是库的运行期接口（VCamMicDevSetFile），不必把路径塞进 CamConfig 重挂设备；
    // 失败只记日志 —— 库会保持原来的音源（合成音），麦克风本身仍然可用。
    if (type == "mic") {
        if (auto* mic = dynamic_cast<MicDevice*>(dev.get())) {
            if (!audioFile.empty())
                mic->setFile(audioFile);
        }
    }

    // 麦克风音量被【系统】改动（Windows 音量滑块 / 静音）时回报：更新配置值 +
    // 广播给界面（滑块跟着动）。两种设备的麦都在链上：复合设备的麦走设备层 Audio
    // （CompositeDevice 转发），纯麦克风走 MicDevice 库（转发同一套）。
    // 不支持音量的后端是接口里的默认空实现，不必特判。
    // 捕获 id 而不是 Cam*：设备在挂期间摄像头可能被删掉，回调里会重新查表。
    {
        const int micId = id;
        dev->setMicVolumeCallback([this, micId](int pct) { OnMicVolumeChanged(micId, pct); });
    }

    const int slot = dev->attachInfo();
    FinishAttaching(id, dev, "attached");
    // 用户口径：界面"加载设备"的结果（中文 + 设备名）。slot / type 是内部信息，
    // 只留在 Debug 的库日志里，不再暴露给用户。
    LogLine("[Cam] 已加载设备：%s", cfg.name.c_str());
    (void)slot;
    return true;
}

void CameraManager::FinishAttaching(int id, std::shared_ptr<ICamTransport> dev,
                                    const std::string& status)
{
    // 摄像头已被删除时要丢弃这台设备，而设备析构会走 stop() —— 本地要走 PnP
    // 摘设备，慢。所以把它带出锁再释放，别在锁内做慢操作。
    std::shared_ptr<ICamTransport> abandoned;
    {
        std::lock_guard<std::mutex> lock(m_mx);
        m_attaching.erase(id);
        Cam* cam = FindLocked(id);
        if (!cam) {
            LogLine("[Cam] attach id=%d 期间摄像头被删除，放弃本次挂载", id);
            abandoned = std::move(dev);
        } else {
            if (dev)
                m_devices[id] = std::move(dev);
            cam->status = status;
        }
    }
    // abandoned 在此（锁外）析构
}

bool CameraManager::Detach(int id, std::string* err)
{
    // 同 Attach：卸载要走 PnP 摘设备（本地）/ 停帧源（网络），慢，不能持锁做。
    // 先在锁内把设备摘出来（shared_ptr 保证锁外仍有效），再在锁外卸载。
    std::shared_ptr<ICamTransport> dev;
    std::string type;
    {
        std::lock_guard<std::mutex> lock(m_mx);
        Cam* cam = FindLocked(id);
        if (!cam) {
            LogLine("[Cam] detach id=%d 失败：摄像头不存在", id);
            if (err) *err = "摄像头不存在（可能已被删除）";
            return false;
        }
        // 挂载还没结束（在锁外跑着），此刻卸载会与之竞争同一个端口/槽位
        if (m_attaching.count(id)) {
            LogLine("[Cam] detach id=%d 失败：仍在挂载中", id);
            if (err) *err = "仍在挂载中，请稍候再卸载";
            return false;
        }
        type = cam->type;
        cam->status = "idle";
        auto it = m_devices.find(id);
        if (it != m_devices.end()) {
            dev = std::move(it->second);
            m_devices.erase(it);
        }
        if (!dev) {
            // 没加载过：界面点了"卸载"但当时没有设备，属于无事发生（Debug 记一笔）
            LogLine("[Cam] camera id=%d 未挂载，仅置为 idle", id);
            return true;
        }
        // 用户口径：界面"卸载设备"的结果（中文 + 设备名）。摘设备在锁外做，这里先记
        // 结果 —— detachAsync / stop 不返回失败，不存在"记了却没卸掉"的情况。
        LogLine("[Cam] 已卸载设备：%s", cam->name.c_str());
    }

    // 统一走接口：本地实现负责端口归还与幽灵节点清理，网络实现负责停帧源并
    // 释放服务器槽位；控制器不区分类型。
    dev->detachAsync();
    dev->stop();
    LogLine("[Cam] camera id=%d 已卸载 (type=%s)", id, type.c_str());
    return true;
}

bool CameraManager::StartServer(std::string* err)
{
    std::lock_guard<std::mutex> lock(m_mx);
    if (m_serverRunning)
        return true;
    if (!EnsureNetServerLocked(err)) {
        if (err && err->empty()) *err = "USB/IP 服务器启动失败";
        return false;
    }
    return true;
}

bool CameraManager::StopServer(std::string* err)
{
    (void)err;   // 停止没有已知的失败路径，保留参数是为了与 StartServer 对称

    // 同 Detach：停帧源 / 停服务器都是慢操作，锁内只做"摘出来"，锁外再停。
    std::vector<std::shared_ptr<ICamTransport>> stopping;
    std::shared_ptr<UsbipServer> server;
    {
        std::lock_guard<std::mutex> lock(m_mx);
        if (!m_serverRunning)
            return true;
        for (auto& c : m_cams) {
            if (c.type != "net")
                continue;
            auto it = m_devices.find(c.id);
            if (it != m_devices.end()) {
                stopping.push_back(std::move(it->second));
                m_devices.erase(it);
            }
            if (c.status == "attached" || c.status == "streaming")
                c.status = "idle";
        }
        server = m_server;          // 先持一份引用，锁外再 stop
        m_server.reset();
        m_serverRunning = false;
    }
    // 顺序不可颠倒：网络摄像头的帧源线程会回调服务器，必须先停摄像头
    for (auto& d : stopping)
        d->stop();
    if (server)
        server->stop();
    LogLine("[Cam] USB/IP 服务器已停止");
    return true;
}

// ---------------------------------------------------------------------------
// 网络服务器辅助
// ---------------------------------------------------------------------------

bool CameraManager::EnsureNetServerLocked(std::string* err)
{
    // 只负责启停服务器本身；摄像头的注册/注销由 Attach / Detach 经由
    // ICamTransport 增量进行（不再有"整体重建"与池索引错位问题）。
    if (m_server) {
        m_server->stop();
        m_server.reset();
    }
    m_serverRunning = false;

    auto logFn = [this](const std::string& s) {
        LogLine("[Net] %s", s.c_str());
    };

    auto server = std::make_shared<UsbipServer>((uint16_t)m_usbipPort);
    if (!server->start(logFn, /*addDefaultWhenEmpty*/ false)) {
        LogLine("[Net] USB/IP 服务器启动失败 (port=%d)", m_usbipPort);
        if (err) *err = "USB/IP 服务器启动失败（端口 " + std::to_string(m_usbipPort)
                      + " 可能被占用）";
        return false;
    }
    m_server = std::move(server);
    m_serverRunning = true;
    LogLine("[Net] USB/IP 服务器已启动，监听端口 %d", m_usbipPort);
    return true;
}

void CameraManager::StopNetLocked()
{
    // 必须先停网络摄像头再停服务器：它们的帧源线程会回调服务器
    // （onVideoFrame / hasActiveClient），服务器先析构会 use-after-free。
    for (auto& c : m_cams) {
        if (c.type != "net")
            continue;
        auto it = m_devices.find(c.id);
        if (it != m_devices.end()) {
            it->second->stop();
            m_devices.erase(it);
        }
        if (c.status == "attached" || c.status == "streaming")
            c.status = "idle";
    }
    if (m_server) {
        m_server->stop();
        m_server.reset();
    }
    m_serverRunning = false;
}

} // namespace vcam
