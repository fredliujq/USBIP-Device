//
//  composite_device.cpp
//  VNewCamBackend - 本地摄像头【复合库】后端（见 composite_device.h 的说明）
//
//  与已删除的 vcambus 后端（VcamBusDevice）的对应关系：
//    VCamCameraAdd            -> composite_attach_camera（库内在做同一件事）
//    源引擎（VCamCameraOpenSource 等）-> 复合库自带（composite_open/set_*/start）
//    VCamMicAdd + PcmProvider -> 相同，只把供数方换成 composite_get_audio
//    （复合设备的【业务层】就是复合库自己：它解码、取音轨；麦克风【设备层】用 Audio）
//    VCamCameraRemove 等      -> composite_detach_camera / composite_stop / close
//  端口分配、GUID 解析、日志出口、幽灵节点清理都复用同一套（vm 共用模块）。
//
#include "composite_device.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "../../DriverManager.h"   // vcam::DriverManager（卸载后清理幽灵节点）
#include "Log.h"                   // vcam::LogLine
#include "vcam_audio.h"            // 虚拟麦克风【设备层】（复合设备的麦直接用设备层）
#include "vcam_camera.h"           // 摄像头设备层（复合库内部调用）
#include "vcam_device_common.h"    // Utf8ToWide / ParseGuidString / VcamLogSink
#include "vcam_port_pool.h"        // 进程级端口分配器

namespace {

// 麦克风 PCM 回调：从【复合源】取 PCM（与视频同一播放头）。
// 麦克风库每 1ms 调一次；ctx = composite_source_t*。
int CALLBACK MicPcmFromComposite(void* ctx, unsigned char* dst, int bytes)
{
    composite_source_t* src = (composite_source_t*)ctx;
    if (src == nullptr || dst == nullptr || bytes <= 0)
        return 0;
    return composite_get_audio(src, dst, bytes);
}

// 配置里的格式串 -> 复合库输出格式（COMP_VF_*）。
// 单格式：yuy2 / mjpeg / h264 / h265。
// 双格式：描述符声明两路，主机 COMMIT 自选一路 —— 本库支持设备层的三种组合
// （H.264+MJPEG / MJPEG+H.264 / H.265+MJPEG），idx1 走返回值、idx2 走 *fmt2。
//   · 老配置的 h264+nv12 / h265+nv12：UI 显示口径就是 MJPEG 双格式
//     （见 ui/ViewModels/Models.cs），这里同样按 MJPEG 处理；
//   · nv12 单独出现：复合库不出 NV12（彩条与出口编码器都没有 NV12）→ 退化成
//     MJPEG 单格式并置 degraded，让调用方记一条日志。
// 未识别按 YUY2（与 camera 库一致）。
int FmtStringToCompFmt(const std::string& s, int* fmt2, bool* degraded)
{
    if (fmt2)     *fmt2 = -1;
    if (degraded) *degraded = false;
    if (s == "yuy2")  return COMP_VF_YUY2;
    if (s == "mjpeg") return COMP_VF_MJPEG;
    if (s == "h264")  return COMP_VF_H264;
    if (s == "h265")  return COMP_VF_H265;
    if (s == "dual" || s == "h264+mjpeg" || s == "h264+nv12") {
        if (fmt2) *fmt2 = COMP_VF_MJPEG;
        return COMP_VF_H264;
    }
    if (s == "h265+mjpeg" || s == "h265+nv12") {
        if (fmt2) *fmt2 = COMP_VF_MJPEG;
        return COMP_VF_H265;
    }
    if (s == "nv12") {
        if (degraded) *degraded = true;   /* 复合库不支持 NV12 */
        return COMP_VF_MJPEG;
    }
    return COMP_VF_YUY2;           /* 未识别按 YUY2（与 camera 库一致） */
}

// UTF-8 -> UTF-8（复合库 composite_open 要 UTF-8 路径，配置里本来就是，这里只做空检查）
} // namespace

CompositeDevice::CompositeDevice() = default;

CompositeDevice::~CompositeDevice()
{
    stop();
}

bool CompositeDevice::start(const CamConfig& cfg)
{
    m_lastError.clear();
    if (m_running.load())
        return true;                 // 已挂载

    // 卸载后是否清幽灵节点：挂载时记下来，detachAsync 的清理线程用它
    m_purgeGhosts = cfg.purgeGhosts;

    const int width  = (cfg.width  > 0 ? cfg.width  : 640) & ~1;
    const int height = (cfg.height > 0 ? cfg.height : 480) & ~1;
    const int fps    = (cfg.fps    > 0 ? cfg.fps    : 30);
    m_width = width; m_height = height; m_fps = fps;

    bool degraded = false;
    int  vfmt2 = -1;                       /* >=0 = 双格式的第二路（idx2） */
    const int vfmt = FmtStringToCompFmt(cfg.format, &vfmt2, &degraded);
    if (degraded) {
        vcam::LogLine("[Composite] 格式 \"%s\" 复合库不支持（只有 yuy2/mjpeg/h264/h265，"
                      "双格式支持 h264+mjpeg / h265+mjpeg），已按 mjpeg 处理", cfg.format.c_str());
    }

    /* 视频文件：整份播放列表交给复合库（顺序即播放顺序，循环播放）。
     * 没有文件 = 【彩条模式】—— 与 vcambus 后端一致（未配文件出动态彩条，
     * 不是黑屏），也不是错误。 */
    std::vector<std::string> vpaths = cfg.videoPaths;
    if (vpaths.empty() && !cfg.videoPath.empty())
        vpaths.push_back(cfg.videoPath);
    std::vector<const char*> vptr;
    vptr.reserve(vpaths.size());
    for (const auto& p : vpaths)
        if (!p.empty()) vptr.push_back(p.c_str());

    vcam::RegisterLibLogSink();      // 库内日志接到本进程

    // ---- 1) 打开复合源并按输出参数准备（composite_start 只准备，开播等主机）----
    m_src = composite_open(vptr.empty() ? nullptr : vptr.front());
    if (m_src == nullptr) {
        m_lastError = "复合源打开失败（视频文件可能打不开）：" +
                      (vptr.empty() ? std::string("(彩条)") : vpaths.front());
        vcam::LogLine("[Composite] %s", m_lastError.c_str());
        return false;
    }
    /* 整份列表（composite_open 只收了首项）：多文件按顺序循环播 */
    composite_set_playlist(m_src, vptr.empty() ? nullptr : vptr.data(), (int)vptr.size());
    composite_set_video_out(m_src, width, height, fps, vfmt);
    /* 双格式：描述符声明两路（idx1 = vfmt，idx2 = vfmt2），主机 COMMIT 选一路。
     * 库按选中的那一路出帧；必须在 composite_attach_camera 之前设。 */
    if (vfmt2 >= 0) {
        composite_set_video_out2(m_src, vfmt2);
        vcam::LogLine("[Composite] 双格式：idx1=%d idx2=%d（主机按自身解码能力选一路）",
                      vfmt, vfmt2);
    }
    composite_set_audio_out(m_src, cfg.audioRate > 0 ? cfg.audioRate : 48000,
                            cfg.audioChannels > 0 ? cfg.audioChannels : 1);
    /* MJPEG 质量：配置里的 mjpegQuality（CodecCfg，-1/0 = 未设置 → 库内默认 95）。
     * 不传的话库内虽然也是 95，但用户在"设置 → 编解码参数"改的值就白改了。 */
    if (cfg.mjpegQuality > 0)
        composite_set_mjpeg_quality(m_src, cfg.mjpegQuality);
    if (vfmt == COMP_VF_MJPEG)
        vcam::LogLine("[Composite] MJPEG 质量=%d（0 = 库内默认 95）", cfg.mjpegQuality);
    if (composite_start(m_src) != 1) {
        m_lastError = "复合源准备失败：" +
                      (vpaths.empty() ? std::string("(彩条)") : vpaths.front());
        vcam::LogLine("[Composite] %s", m_lastError.c_str());
        composite_close(m_src); m_src = nullptr;
        return false;
    }

    // ---- 2) 挂摄像头（端口分配 + 重试，与 VcamBusDevice 同一套分配器）----
    COMP_CAM_DESC cd;
    std::memset(&cd, 0, sizeof(cd));
    m_nameW = cfg.name.empty() ? L"VCam Virtual Camera (Composite)" : vcam::Utf8ToWide(cfg.name);
    if (m_nameW.empty()) m_nameW = L"VCam Virtual Camera (Composite)";
    cd.Name    = m_nameW.c_str();
    cd.Width   = width;
    cd.Height  = height;
    cd.Fps     = fps;
    cd.Usb3    = (cfg.usbVersion.find("3") != std::string::npos) ? 1 : 0;
    cd.UvcVersion = (cfg.uvcVersion == "1.0") ? 100
                  : (cfg.uvcVersion == "1.1") ? 110 : 150;
    GUID vguid;
    if (vcam::ParseGuidString(cfg.videoGuid, &vguid)) {
        std::memcpy(cd.DeviceGuidBytes, &vguid, sizeof(vguid));
        cd.HasDeviceGuid = 1;
    }

    int rc = -1;
    ULONG camPort = 0;
    for (int i = 0; i < 16; ++i) {
        const int p = vcam::PortNextFree();
        if (p == 0) break;                       // 本进程 16 口全占用
        cd.Port = p;
        rc = composite_attach_camera(m_src, &cd, nullptr);
        if (rc == 0) {
            camPort = (ULONG)p;
            vcam::PortMarkBusy(p);
            break;
        }
        if ((ULONG)rc != 0xC0000035) break;      // 非端口占用：换口没意义
    }
    if (camPort == 0) {
        char buf[192];
        snprintf(buf, sizeof buf,
                 "复合后端挂载失败：%s（rc=0x%08X）",
                 (ULONG)rc == 0xC0000035 ? "16 个端口已全部占用" : "驱动未运行或不可用",
                 (unsigned)rc);
        m_lastError = buf;
        vcam::LogLine("[Composite] %s", m_lastError.c_str());
        composite_stop(m_src); composite_close(m_src); m_src = nullptr;
        return false;
    }
    m_port = camPort;

    // ---- 3) 可选：虚拟麦克风，PCM 由复合源供（与视频同源、同播放头）----
    if (cfg.audioEnabled) {
        const int mp = vcam::PortPickExtra(m_port);
        if (mp == 0) {
            vcam::LogLine("[Composite] port=%u 音频设备跳过：无空闲端口", m_port);
        } else {
            VCAM_MIC_DESC md;
            std::memset(&md, 0, sizeof(md));
            md.Port        = (ULONG)mp;
            md.Usb3        = (ULONG)cd.Usb3;
            md.SampleRate  = (ULONG)(cfg.audioRate > 0 ? cfg.audioRate : 48000);
            md.Channels    = (ULONG)(cfg.audioChannels > 0 ? cfg.audioChannels : 1);
            md.Bits        = 16;
            /* 等时传输模式跟随全局配置（原来写死 PUSH，与纯麦克风那条路不一致）：
             * PUSH = 上层按自己的 1ms 节拍主动推，驱动侧有【背压】—— 主机 URB 跟不上
             * 时每包都返回 ERROR_BUSY(170)，内容全丢（日志刷满 "PushIso 失败 err=170"，
             * 实测 Win7 上就是这样）。PULL = 驱动按 URB 到达来取，没有背压 / BUSY
             * （见 vcam_app_api.h）。 */
            md.IsoMode     = (cfg.isoMode == "pull") ? VCAM_MIC_ISO_PULL
                                                     : VCAM_MIC_ISO_PUSH;
            m_micNameW = m_nameW;
            md.Name = m_micNameW.c_str();
            GUID aguid;
            if (vcam::ParseGuidString(cfg.audioGuid, &aguid)) {
                md.DeviceGuid = aguid;
                md.HasDeviceGuid = 1;
            }
            /* 初始音量：必须在挂载【前】给 —— 主机只在设备枚举那一刻读一次音量，
             * 挂载后再下发的话系统音量面板会一直显示默认的 100%（实测）。 */
            md.HasVolumePercent = 1;
            md.VolumePercent    = cfg.audioVolume;

            ULONG realMic = 0;
            const LONG rm = VCamMicAdd(&md, &realMic);
            if (rm == 0) {
                m_micPort = (realMic != 0) ? realMic : (ULONG)mp;
                vcam::PortMarkBusy((int)m_micPort);
                const LONG rp = VCamMicSetPcmProvider(m_micPort, &MicPcmFromComposite, m_src);
                if (rp != 0)
                    vcam::LogLine("[Composite] port=%u 麦克风 PCM 回调注册失败 rc=0x%08lX",
                                  m_port, (unsigned long)rp);
                if (cfg.audioVolume != 100)
                    VCamMicSetVolume(m_micPort, cfg.audioVolume);
                /* 音量被系统改动（Windows 音量滑块）时回报给上层：设备层已按实测曲线
                 * 把增益折算好，这里只把新值转出去（控制器再广播给界面，滑块跟着动）。 */
                VCamMicSetVolumeCallback(m_micPort, &CompositeDevice::MicVolumeTrampoline, this);
                vcam::LogLine("[Composite] port=%u 已挂载虚拟麦克风 %luHz/%luch（mic port=%lu）",
                              m_port, md.SampleRate, md.Channels, (unsigned long)m_micPort);
            } else {
                vcam::LogLine("[Composite] port=%u 麦克风挂载失败 rc=0x%08lX",
                              m_port, (unsigned long)rm);
                m_micPort = 0;
            }
        }
    }

    // ---- 4) 起推流线程（开流判断 / 接入窗口 / 背压在库内）----
    // 此刻主机还没打开摄像头，库内推流线程会等开流事件，然后才开文件、起解码
    //（= "打开摄像头才开始播放"）。
    if (composite_start_push(m_src) != 0) {
        m_lastError = "复合推流启动失败";
        vcam::LogLine("[Composite] %s", m_lastError.c_str());
        RemoveMicSync();
        composite_detach_camera(m_src);
        vcam::PortRelease((int)m_port);
        m_port = 0;
        composite_stop(m_src); composite_close(m_src); m_src = nullptr;
        return false;
    }

    m_running.store(true);
    if (vpaths.empty())
        vcam::LogLine("[Composite] port=%u 摄像头已挂载 %dx%d@%d fmt=%d（未配视频文件 → 彩条源），等待外部应用播放",
                      m_port, width, height, fps, vfmt);
    else if (vpaths.size() > 1)
        vcam::LogLine("[Composite] port=%u 摄像头已挂载 %dx%d@%d fmt=%d 播放列表 %zu 个文件（首个 %s，循环），等待外部应用播放",
                      m_port, width, height, fps, vfmt, vpaths.size(), vpaths.front().c_str());
    else
        vcam::LogLine("[Composite] port=%u 摄像头已挂载 %dx%d@%d fmt=%d %s，等待外部应用播放",
                      m_port, width, height, fps, vfmt, vpaths.front().c_str());
    return true;
}

void CompositeDevice::stop()
{
    if (m_src == nullptr && m_port == 0 && m_micPort == 0) {
        m_running.store(false);
        return;
    }
    if (m_src != nullptr)
        composite_stop_push(m_src);      // 先停推流线程（它会 join 解码线程）
    RemoveMicSync();
    if (m_src != nullptr) {
        composite_detach_camera(m_src);  // 摘摄像头（内部会先 StopPush，幂等）
        composite_stop(m_src);           // 停源（关文件 + 停解码）
        composite_close(m_src);
        m_src = nullptr;
    }
    if (m_port != 0) {
        vcam::PortRelease((int)m_port);
        m_port = 0;
    }
    m_running.store(false);
}

void CompositeDevice::RemoveMicSync()
{
    const ULONG mp = m_micPort;
    m_micPort = 0;
    if (mp == 0)
        return;
    // 先摘音量回调：设备库在移除过程中仍可能回调，别再往上层转
    setMicVolumeCallback(nullptr);
    VCamMicSetVolumeCallback(mp, nullptr, nullptr);
    VCamMicRemove(mp);
    vcam::PortRelease((int)mp);
}

void CompositeDevice::detachAsync()
{
    // 与 VcamBusDevice 同策略：先同步停源（推流线程已经在上面的 stop 里 join），
    // 设备移除放独立线程；端口位【在设备真正移除之后】才归还 —— 提前归还的话，
    // 期间新挂载可能拿到同一个口，随后被这个线程里的移除动作摘掉。
    const ULONG port = m_port;
    const ULONG micPort = m_micPort;
    m_micPort = 0;

    // 【关键】源不能在这里就 close：麦克风的 PCM 回调（MicPcmFromComposite）里存着
    // m_src 指针，而麦克风要到下面那个独立线程里才 VCamMicRemove。若这里先 delete
    // 源，"麦还活着 → 回调仍进来"这段窗口就是 use-after-free（卸载摄像头时后台猝死）。
    // 因此：停源（join 解码线程）后【保留】源，交给清理线程，等麦拔掉再释放。
    composite_source_t* src = m_src;
    m_src = nullptr;
    if (src != nullptr) {
        composite_stop_push(src);         // 停推流线程（内含 join 解码）
        composite_detach_camera(src);     // 摘摄像头（VCamCameraRemove，同步）
        composite_stop(src);              // 停源（join 解码），但【先不 close】
    }
    m_port = 0;
    m_running.store(false);

    if (port == 0 && micPort == 0) {
        // 没有设备要收尾：源此时无人引用，直接释放
        if (src != nullptr) composite_close(src);
        return;
    }
    const bool purge = m_purgeGhosts;
    // 清幽灵时认领音频端点用的名字（端点节点不带设备线索，只能按名字匹配）：
    // 系统的音频端点名形如 "<类别名> (<设备名>)"（如 "麦克风 (1k@30-2)"），已含完整
    // 设备名 —— 按【裸设备名】子串匹配即可；库里不再给麦名拼 " 麦克风" 后缀。
    std::vector<std::wstring> hints;
    if (!m_nameW.empty())
        hints.push_back(m_nameW);
    if (!m_micNameW.empty())
        hints.push_back(m_micNameW);

    /* 音量回调在【成员函数这一侧】先摘掉：下面的清理线程捕获不到 this（也不该捕获 ——
     * 对象那时可能已被释放），库里那个 C 回调则按端口单独摘。之后移除过程中即便库里
     * 再有回调，也不会转到上层。 */
    setMicVolumeCallback(nullptr);
    if (micPort != 0)
        VCamMicSetVolumeCallback(micPort, nullptr, nullptr);

    std::thread([port, micPort, purge, hints, src]() {
        // 源可安全释放的条件：没有麦，或麦已确认拔掉（回调不可能再进来）。
        bool micSafe = (micPort == 0);
        if (micPort != 0) {
            // ① 先摘回调：即使后面 VCamMicRemove 失败，也不再让库回调进源
            //   （库内 fn==NULL 会回落自带音源，不再引用 composite 源指针）。
            if (VCamMicSetPcmProvider(micPort, nullptr, nullptr) != 0)
                vcam::LogLine("[Composite] mic port=%u 摘回调失败（继续尝试拔麦）", (unsigned)micPort);
            // ② 拔麦并【判返回值】：只有成功才代表该槽的推流线程已同步停掉、
            //    之后不会再回调 —— 此时释放源才是绝对安全的。
            const LONG rm = VCamMicRemove(micPort);
            if (rm == 0) {
                micSafe = true;
            } else {
                vcam::LogLine("[Composite] VCamMicRemove(port=%u) 失败 rc=0x%08lX："
                              "保留源不释放，避免回调踩已释放内存（仅本次泄漏）",
                              (unsigned)micPort, (unsigned long)rm);
            }
            vcam::PortRelease((int)micPort);
        }
        // 只有确认"回调不会再来"时才释放源，否则宁可泄漏也不 UAF
        if (src != nullptr && micSafe)
            composite_close(src);
        if (port == 0)
            return;
        vcam::PortRelease((int)port);
        // 配置里关掉"清幽灵"：设备已经卸了，到此为止（不碰系统里的设备节点）
        if (!purge)
            return;
        vcam::DriverManager().PurgeVcamGhostsWithRetry(hints);
    }).detach();
}

bool CompositeDevice::streaming() const
{
    if (!m_running.load() || m_port == 0 || m_src == nullptr)
        return false;
    // 外部相机应用是否在播本虚拟摄像头：问复合库自己的 UVC 开/关流状态
    // （camera 库现在只剩设备层，不再维护"是否在播"）。
    return composite_is_streaming(m_src) != 0;
}

bool CompositeDevice::setMicVolume(int percent)
{
    if (m_micPort == 0)
        return false;     // 未挂载麦克风：CameraManager 已把值存进配置，重挂后生效
    return VCamMicSetVolume(m_micPort, percent) == 0;
}

void CALLBACK CompositeDevice::MicVolumeTrampoline(ULONG /*port*/, int percent, void *ctx)
{
    if (ctx != nullptr)
        static_cast<CompositeDevice *>(ctx)->NotifyMicVolume(percent);
}

void CompositeDevice::NotifyMicVolume(int percent)
{
    // 取一份副本再调：回调期间本对象可能正在 stop()（设备库在移除过程中仍会回调），
    // 持锁执行外部代码风险更大。
    std::function<void(int)> cb;
    {
        std::lock_guard<std::mutex> lock(m_volMx);
        cb = m_micVolCb;
    }
    if (cb)
        cb(percent);
}

void CompositeDevice::setMicVolumeCallback(std::function<void(int)> cb)
{
    std::lock_guard<std::mutex> lock(m_volMx);
    m_micVolCb = std::move(cb);
}

/* 运行期替换播放列表（换文件 / 调顺序）。与 VcamBusDevice 同语义：不打断当前
 * 文件，播到末尾（EOF）后才按新列表继续（复合库内 composite_set_playlist）。 */
void CompositeDevice::setVideoPlaylist(const std::vector<std::string>& paths)
{
    if (m_src == nullptr)
        return;           // 未挂载：下次 start 自然用配置里的新列表

    std::vector<const char*> p;
    p.reserve(paths.size());
    for (const auto& s : paths)
        if (!s.empty()) p.push_back(s.c_str());

    composite_set_playlist(m_src, p.empty() ? nullptr : p.data(), (int)p.size());
    if (p.empty())
        vcam::LogLine("[Composite] port=%u 播放列表已清空 → 转为彩条源（当前文件播完后生效）",
                      m_port);
    else
        vcam::LogLine("[Composite] port=%u 播放列表已更新：%zu 个文件（当前文件播完后生效）",
                      m_port, p.size());
}
