//
//  vcambus_device.cpp
//  VNewCamBackend - 本地摄像头 vcambus 后端（薄适配层）
//
//  【2026-09-08 重构】原先这里的 700+ 行推流逻辑（播放状态机、节拍、
//  视频文件读取、解码转码、H.264 访问单元组装、背压重试、彩条回退、诊断 dump）
//  已整体下沉到 USBDeviceLib\Camera 静态库（vcam_source.cpp + 媒体件）。
//
//  本文件现在只做三件事：
//    1) 把 CamConfig 翻译成库的两组参数（VCAM_CAMERA_DESC / VCAM_SOURCE_DESC）；
//    2) 调 VCamCameraAdd + VCamCameraOpenSource 挂载并装载画面源；
//    3) 调 VCamCameraCloseSource + VCamCameraRemove 停止并移除。
//
//  画面质量相关的策略（AUD 注入、SPS/PPS 仅在 IDR 前内联、开流首帧必须 IDR、
//  开流后重复推首帧 IDR、背压重试间隔）全部由库负责，见
//  USBDeviceLib\SDK\Include\vcam_source.h 的注释。
//

#include "vcambus_device.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#include "../../DriverManager.h"  // vcam::DriverManager（卸载后清理幽灵节点）
#include "Log.h"             // vcam::LogLine（%ProgramData%\VNewCam\logs）
#include "vcam_camera.h"     // VCamBus SDK（CameraDll：camera-D.dll / camera-R.dll）
#include "vcam_audio.h"      // 虚拟麦克风库（AudioDll：audio-D.dll / audio-R.dll）
#include "vcam_source.h"     // 摄像头源引擎（同上，DLL 形态）
#include "vcam_log.h"        // 库内日志出口 -> 接到本进程日志

namespace {

// SDK 状态回调（运行在库内部 EvtThread，须 <100ms 返回）：仅用于日志。
// 推流状态由库内源引擎按 SET_INTERFACE 事件自行感知（库内订阅，见
// vcam_source.cpp），本类不再自己维护播放状态机。
void CALLBACK VcamOnCamState(ULONG port, VCAM_CAMERA_STATE state, void* ctx)
{
    (void)ctx;
    vcam::LogLine("[VCamBus] port=%u 播放状态 = %s",
                  port, state == VCAM_CAM_STATE_OPENED ? "OPENED" : "CLOSED");
}

// 把库内日志（frame_source / vcam_source …）接到 backend 的日志体系。
// 不注册时库会走 OutputDebugStringA，日志就丢在 backend 之外了。
void CALLBACK VcamLogSink(const char* msgUtf8, void* ctx)
{
    (void)ctx;
    if (msgUtf8 != nullptr)
        vcam::LogLine("%s", msgUtf8);
}

// UTF-8 -> UTF-16（摄像头名，VCAM_CAMERA_DESC.Name 为 wchar_t*）
std::wstring Utf8ToWide(const std::string& s)
{
    if (s.empty())
        return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    if (n <= 0)
        return {};
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

// 配置里的格式串 -> SDK desc.Format
//   0=YUY2 1=MJPEG 2=H.264 3=MJPEG+H.264（旧双格式，保留兼容旧配置）
//   4=NV12 5=H.265
//   6=MJPEG+H.264 / 7=MJPEG+H.265 —— 双格式：MJPEG 放 idx1，压缩格式放 idx2
//     （UVC 里不指定格式的应用默认取 idx1。哪些应用支持 / 不支持 H.264、H.265
//      未做穷举验证，不作断言。
//      兼容腿用 MJPEG 而不是 NV12：MJPEG 是压缩帧，没有"未压缩行宽必须 256 对齐"
//      的约束 —— NV12 在 DShow/GraphEdit 上 1920x1080 / 640x480 会逐行错位，
//      1280x720 才正常。）
int FmtStringToCode(const std::string& s)
{
    if (s == "mjpeg")      return 1;
    if (s == "h264")       return 2;
    if (s == "dual")       return 3;   // 旧：MJPEG + H.264
    if (s == "nv12")       return 4;   // VS_FORMAT_UNCOMPRESSED + guidFormat=NV12
    if (s == "h265")       return 5;   // VS_FORMAT_FRAME_BASED  + guidFormat=H265（仅直通）
    if (s == "h264+mjpeg") return 6;   // MJPEG(idx1) + H.264(idx2)
    if (s == "h265+mjpeg") return 7;   // MJPEG(idx1) + H.265(idx2)
    // 兼容早期写出去的 "+nv12" 配置：那时 idx1 是 NV12，现在一律按 MJPEG 双格式处理
    if (s == "h264+nv12")  return 6;
    if (s == "h265+nv12")  return 7;
    return 0;                     // yuy2
}

// ---- vcambus 端口分配器（进程级，跨 VcamBusDevice 实例共享）----
// 这套状态原先在 CameraManager 里（m_vcamPortBusy / m_vcamNextPort），但"端口"
// 是本地 vcambus 才有的概念：控制器不该知道它，故内聚到本实现内部。
//
// 驱动在 REMOVE 后就认为端口可复用，但 PnP 仍在收尾，立即复用同一口会 Code10。
// 因此记住本进程已占用的口，挂载时从环形游标起挑一个空闲口；该口若被其它进程
// / 清理中的设备占用（VCamCameraAdd 返回 0xC0000035）就换下一个。
std::mutex  g_portMx;
uint32_t   g_portBusy   = 0;   // bit(n-1)=1：port n 已被本进程占用
int        g_portCursor = 1;   // 环形游标（1..16，卸载后不回退）

// 取下一个"本进程未占用"的口号（不标记占用）。须持有 g_portMx。
int NextFreePortLocked()
{
    for (int i = 0; i < 16; ++i) {
        const int p = g_portCursor;
        g_portCursor = (g_portCursor % 16) + 1;
        if ((g_portBusy & (1u << (p - 1))) == 0)
            return p;
    }
    return 0;   // 16 口全被本进程占用
}

// 标记端口占用并把游标推到它之后：卸载后不立即复用，避开 PnP 收尾期。
void MarkBusyLocked(int port)
{
    if (port >= 1 && port <= 16) {
        g_portBusy |= (1u << (port - 1));
        g_portCursor = (port % 16) + 1;
    }
}

void ReleasePortLocked(int port)
{
    if (port >= 1 && port <= 16)
        g_portBusy &= ~(1u << (port - 1));
}

// 从共享分配器再取一个空闲口（同一摄像头的音频设备用），保证 != camPort。
// 相机口在 start() 里是 startWithPort 返回后才标记占用的，那时本函数已跑完，
// 所以必须显式排除 camPort，否则可能选到相机自己的口。
int PickExtraPort(ULONG camPort)
{
    std::lock_guard<std::mutex> lk(g_portMx);
    for (int i = 0; i < 16; ++i) {
        const int p = NextFreePortLocked();
        if (p == 0)
            return 0;
        if ((ULONG)p != camPort)
            return p;
    }
    return 0;
}

// ---- 设备 GUID：字符串 -> GUID（驱动拿它当实例 ID）----
int HexNibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// 解析 "xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx"（允许花括号）。成功且非全零返回 true。
//
// 【字节序】GUID 结构体的 Data1/Data2/Data3 是【数值】字段，字符串里的前三段就是
// 它们的十六进制数值本身（不是小端字节流）—— 所以这里必须按"数值"解析，绝不能把
// 前 8 个十六进制数字当成 4 个小端字节去拼（那样 Data1 会被字节反转，例如
// 6b91c7bb-… 会被搞成 bbc7916b-…，注册表实例名就和配置字符串对不上）。
// 只有最后的 Data4[8] 是"8 个字节按顺序"。
bool ParseGuidString(const std::string& s, GUID* out)
{
    if (s.empty() || out == nullptr)
        return false;
    unsigned char hex[32];
    int n = 0;
    for (char ch : s) {
        if (ch == '-' || ch == '{' || ch == '}')
            continue;
        const int v = HexNibble(ch);
        if (v < 0 || n >= 32)
            return false;
        hex[n++] = (unsigned char)v;
    }
    if (n != 32)
        return false;

    auto num = [&](int from, int len) -> unsigned long {
        unsigned long x = 0;
        for (int i = 0; i < len; ++i)
            x = (x << 4) | (unsigned long)hex[from + i];
        return x;
    };

    GUID g;
    g.Data1 = (unsigned long)num(0, 8);      // 前三段按数值解析（不反转）
    g.Data2 = (unsigned short)num(8, 4);
    g.Data3 = (unsigned short)num(12, 4);
    for (int i = 0; i < 8; ++i)              // 后 16 位 = Data4[0..7]，按顺序
        g.Data4[i] = (unsigned char)((hex[16 + i * 2] << 4) | hex[16 + i * 2 + 1]);

    if (g.Data1 == 0 && g.Data2 == 0 && g.Data3 == 0) {
        bool allZero = true;
        for (int i = 0; i < 8; ++i)
            if (g.Data4[i] != 0) { allZero = false; break; }
        if (allZero)
            return false;   // 全零 = 未提供，退回随机实例 ID
    }
    *out = g;
    return true;
}

// 麦克风 PCM 回调：音源改由【摄像头源引擎统一解码】（同一文件、同一播放头），
// 麦克风推流线程每 1ms 调用一次。ctx = 该摄像头的 VCamBus 端口。
int CALLBACK MicPcmFromCamera(void* ctx, unsigned char* dst, int bytes)
{
    const ULONG camPort = (ULONG)(ULONG_PTR)ctx;
    return (int)VCamCameraAudioRead(camPort, dst, bytes);
}

} // namespace

VcamBusDevice::VcamBusDevice() = default;

VcamBusDevice::~VcamBusDevice()
{
    stop();
}

bool VcamBusDevice::start(const CamConfig& cfg)
{
    m_lastError.clear();
    if (m_running.load())
        return true;                     // 已挂载

    // 端口分配 + 重试（原逻辑在 CameraManager 的 16 口循环里）：属本地 vcambus
    // 的实现细节，内聚到此后控制器只需 start(cfg)，不再感知"端口"这个概念。
    // 保证新增摄像头落在空端口上，避免第二个摄像头 Code10（黄色感叹号）。
    int rc = 0xC0000001;                 // 仅占位；最终失败码用于日志
    for (int i = 0; i < 16; ++i) {
        int p = 0;
        {
            std::lock_guard<std::mutex> lk(g_portMx);
            p = NextFreePortLocked();
        }
        if (p == 0)
            break;                       // 本进程 16 口全被占用

        rc = startWithPort(cfg, p);
        if (rc == 0) {
            const int realPort = attachInfo();
            {
                std::lock_guard<std::mutex> lk(g_portMx);
                MarkBusyLocked(realPort);
            }
            return true;
        }
        if (rc != 0xC0000035)
            break;                       // 非端口占用错误：换口没有意义
        // 0xC0000035：该口被占用，试下一个空闲口（startWithPort 失败已置 m_port=0）
    }

    vcam::LogLine("[VCamBus] 挂载失败（rc=0x%08X%s）", (unsigned)rc,
                  rc == 0xC0000035 ? "：全部端口被占用" : "：驱动未运行/不可用");

    if (m_lastError.empty()) {   // 更具体的原因（如画面源装载失败）已在下面填过
        char buf[160];
        if (rc == 0xC0000035)
            snprintf(buf, sizeof buf, "本地挂载失败：16 个端口已全部占用（先卸载其它摄像头）");
        else
            snprintf(buf, sizeof buf, "本地挂载失败：vcambus 驱动未运行或不可用（rc=0x%08X）",
                     (unsigned)rc);
        m_lastError = buf;
    }
    return false;
}

int VcamBusDevice::startWithPort(const CamConfig& cfg, int vcamPort)
{
    if (m_running.load())
        return 0;                    // 已挂载：视为成功

    int width  = (cfg.width  > 0 ? cfg.width  : 640) & ~1;
    int height = (cfg.height > 0 ? cfg.height : 480) & ~1;
    int fps    = (cfg.fps    > 0 ? cfg.fps    : 30);
    const int fmtCode = FmtStringToCode(cfg.format);

    m_width  = width;
    m_height = height;
    m_fps    = fps;

    // 库内日志接到本进程
    VCamLogSetSink(&VcamLogSink, nullptr);

    // ---- 1) 挂载摄像头 ----
    VCAM_CAMERA_DESC d;
    std::memset(&d, 0, sizeof(d));
    // 端口：多摄像头并存 / 快速卸了再加时，驱动在 REMOVE 后就认为端口可复用，
    // 但 PnP 仍在收尾，立即复用同一口会 Code10。因此显式走 CameraManager
    // 端口分配器给的空闲口；被占用时 VCamCameraAdd 返回 0xC0000035 由分配器换口。
    d.Port   = vcamPort;
    d.Usb3   = (cfg.usbVersion.find("3") != std::string::npos) ? 1 : 0;
    d.Width  = width;
    d.Height = height;
    d.Fps    = fps;
    d.Format = fmtCode;
    // AutoBar=0：画面一律由库内源引擎供给（有视频文件推视频，无视频文件推
    // 彩条），与"彩条交给库"的旧行为等价，但两条路径共用同一套 AU 组装策略。
    d.AutoBar = 0;
    // UVC 版本号 → 描述符 VC Header 的 bcdUVC（"1.0"/"1.1"/"1.5"；空或认不出 = 1.5）。
    // 帧基格式（H.264 / H.265）只在 1.5 下有意义：声明 1.0/1.1 时主机不会按帧基
    // 格式解析，这类组合以后由上层按系统版本规避（Win7 只允许 1.1 + 未压缩/MJPEG）。
    d.UvcVersion = (cfg.uvcVersion == "1.0") ? 100
                 : (cfg.uvcVersion == "1.1") ? 110
                 : 150;

    m_nameW = cfg.name.empty() ? L"VCam Virtual Camera" : Utf8ToWide(cfg.name);
    if (m_nameW.empty())
        m_nameW = L"VCam Virtual Camera";
    d.Name = m_nameW.c_str();

    d.StateCallback = &VcamOnCamState;   // 仅日志
    d.CbCtx = nullptr;

    // 等时数据模式（全局配置 → CamConfig::isoMode）：
    //   PUSH = 库内源引擎按自己的节拍推帧（现行行为，默认）
    //   PULL = 驱动按 URB 到达向库取帧，库回调 VCamSourceFetchFrame 供帧 ——
    //          节奏完全由主机 URB 驱动，没有背压/定时等待。
    // 必须与下面 VCAM_SOURCE_DESC.IsoMode 用同一个值，否则会出现
    // "驱动来取但引擎还在推"（或反之）的死局。
    if (cfg.isoMode == "pull") {
        d.IsoMode       = 1;
        d.FetchCallback = &VCamSourceFetchFrame;
        d.FetchCtx      = nullptr;   // 回调内部按端口查找源引擎
    } else {
        d.IsoMode = 0;
    }

    /* 挂载参数快照：排查"同样配置，CameraApp 能出图、VNewCam 报 Code 10"这类
     * 差异时，把两边这行日志各抓一份对比即可（字段应完全一致）。 */
    /* 注意：desc.UvcVersion 存的是十进制 100/110/150，这里换算成描述符里真正
     * 的 bcdUVC（0x0100 / 0x0110 / 0x0150）再打印，避免 "150 打成 0x0096"。 */
    const int bcdUvc = (d.UvcVersion == 100) ? 0x0100
                     : (d.UvcVersion == 110) ? 0x0110
                                             : 0x0150;
    VCamLogLine("[VCamBus] 挂载参数: port=%d fmt=%d uvc=%s->bcdUVC=0x%04X "
                "autoBar=%d isoMode=%d usb3=%d 文件数=%d name=\"%ls\"",
                d.Port, d.Format, cfg.uvcVersion.c_str(), (unsigned)bcdUvc,
                d.AutoBar, d.IsoMode, d.Usb3,
                (int)cfg.videoPaths.size(), d.Name ? d.Name : L"");

    // 设备 GUID：上层固定传入时驱动据此固定实例 ID（重插 / 改配置都认作同一台设备）。
    // 空串 / 全零 = 未提供，d.HasDeviceGuid 保持 0，驱动退回随机实例 ID。
    if (ParseGuidString(cfg.videoGuid, &d.DeviceGuid))
        d.HasDeviceGuid = 1;

    ULONG realPort = 0;
    LONG r = VCamCameraAdd(&d, &realPort);
    if (r != 0) {
        m_port = 0;
        m_running.store(false);
        return (int)r;
    }
    m_port = realPort;

    // ---- 2) 装载画面源（库内启推流线程）----
    VCAM_SOURCE_DESC s;
    std::memset(&s, 0, sizeof(s));
    s.Width  = width;
    s.Height = height;
    s.Fps    = fps;
    s.Format = fmtCode;
    s.VideoPath = nullptr;               // 由下面的 vpaths / wpPtr 提供

    // 视频文件播放列表（顺序即播放顺序，库内循环播放）。
    //   vpaths : UTF-8 副本，只用于日志（VCamLogLine 是 printf 风格，吃 char*）
    //   wpList : UTF-16 副本，其 c_str() 组成 wpPtr 传给库
    // 库内会立刻把列表转存成 UTF-8（不保留这些指针），但本函数返回前 wpList /
    // wpPtr 必须一直有效 —— 下面 VCamCameraOpenSource 是同步调用，没问题。
    std::vector<std::string> vpaths = cfg.videoPaths;
    if (vpaths.empty() && !cfg.videoPath.empty())
        vpaths.push_back(cfg.videoPath);          // 兼容：只填了单值
    std::vector<std::wstring> wpList;
    std::vector<const wchar_t*> wpPtr;
    wpList.reserve(vpaths.size());
    for (const auto& p : vpaths)
        wpList.push_back(Utf8ToWide(p));
    wpPtr.reserve(wpList.size());
    for (const auto& w : wpList)
        if (!w.empty()) wpPtr.push_back(w.c_str());
    if (!wpPtr.empty()) {
        s.VideoPaths     = wpPtr.data();
        s.VideoPathCount = (int)wpPtr.size();
        s.VideoPath      = wpPtr.front();         // 兼容镜像：列表首项
    }

    // 编码参数：一律来自 CamConfig（由控制器从 CodecCfg 填入），语义见
    // vcam_source.h 的 VCAM_SOURCE_DESC。这里不读 VCAM_* 环境变量，改为显式传参。
    s.KeyInterval     = cfg.h264KeyInt > 0 ? cfg.h264KeyInt : fps;  // 0 = 每秒一个 IDR
    s.BitrateKbps     = cfg.h264BrKbps > 0 ? cfg.h264BrKbps : 0;    // 0 = CRF 模式
    s.Crf             = cfg.h264Crf;                                // <=0 = 库内默认 28
    s.VbvKbps         = cfg.h264VbvKbps;                            // <0 = 按分辨率自动
    s.MjpegQuality    = cfg.mjpegQuality;                           // <=0 = 库内默认 95
    s.IdrHoldMs       = cfg.idrHoldMs;                              // <0 = 默认 300ms
    s.IdrBurstMs      = cfg.idrBurstMs;                             // <0 = 默认 3000ms
    s.PushPeriodPct   = cfg.pushPeriodPct;                          // 0 = 100
    s.PrebufferFrames = cfg.prebufferFrames;                        // 预留，库内恒按 0
    s.DumpH264        = cfg.dumpH264;
    s.ColourRange = s.ColourMatrix = s.ColourPrim = s.ColourTrc = -1; // 从源继承
    s.IsoMode         = (cfg.isoMode == "pull") ? 1 : 0;            // 与 d.IsoMode 一致
    // 音频（可选）：让源引擎顺带解出【同一文件】的音轨，供虚拟麦克风取用。
    // 与视频共用同一播放头 —— 这是音视频同步的关键。
    s.AudioEnabled  = cfg.audioEnabled ? 1 : 0;
    s.AudioRate     = cfg.audioRate > 0 ? cfg.audioRate : 48000;
    s.AudioChannels = cfg.audioChannels > 0 ? cfg.audioChannels : 2;

    LONG rs = VCamCameraOpenSource(m_port, &s);
    if (rs != 0) {
        vcam::LogLine("[VCamBus] port=%u 画面源装载失败 rc=0x%08lX", m_port, (ULONG)rs);
        char buf[160];
        snprintf(buf, sizeof buf, "本地挂载失败：画面源装载失败（rc=0x%08lX，视频文件可能打不开）",
                 (ULONG)rs);
        m_lastError = buf;
        VCamCameraRemove(m_port);
        m_port = 0;
        m_running.store(false);
        return (int)rs;
    }

    m_running.store(true);

    // ---- 3) 可选：挂一台虚拟麦克风（UAC / CC20）----
    // 音源 = 视频文件播放列表首项的【音轨】（VCamMicSetFile 内部用 ffmpeg 取音频流，
    // mp4/mkv 等容器亦可）。无视频文件（彩条）时不设文件，保持库内合成音 / 静音。
    // 音频设备失败不影响摄像头本身（只是没有麦克风），只记日志。
    if (cfg.audioEnabled) {
        const int mp = PickExtraPort((ULONG)vcamPort);
        if (mp == 0) {
            vcam::LogLine("[VCamBus] port=%u 音频设备跳过：无空闲端口", m_port);
        } else {
            VCAM_MIC_DESC md;
            std::memset(&md, 0, sizeof(md));
            md.Port        = (ULONG)mp;
            md.Usb3        = (ULONG)d.Usb3;
            md.SampleRate  = (ULONG)(cfg.audioRate > 0 ? cfg.audioRate : 48000);
            md.Channels    = (ULONG)(cfg.audioChannels > 0 ? cfg.audioChannels : 1);
            md.Bits        = 16;
            md.IsoMode     = (cfg.isoMode == "pull") ? VCAM_MIC_ISO_PULL : VCAM_MIC_ISO_PUSH;
            md.ToneHz      = 0;      // 0 = 静音（有视频文件时下面用文件音轨覆盖）
            md.TonePercent = 30;
            // 设备名：摄像头名 + " 麦克风"（"录音设备"里能认出是同一台设备的音频）
            m_micNameW = m_nameW + L" 麦克风";
            md.Name = m_micNameW.c_str();
            // 设备 GUID：每台设备一个，音频与视频【不共用】
            if (ParseGuidString(cfg.audioGuid, &md.DeviceGuid))
                md.HasDeviceGuid = 1;

            ULONG realMic = 0;
            const LONG rm = VCamMicAdd(&md, &realMic);
            if (rm == 0) {
                m_micPort = (realMic != 0) ? realMic : (ULONG)mp;
                {
                    std::lock_guard<std::mutex> lk(g_portMx);
                    MarkBusyLocked((int)m_micPort);
                }
                // 音源 = 摄像头源引擎统一解码的音频（同一文件、同一播放头）：
                // 注册回调，麦克风每 1ms 从它取与视频对齐的 PCM。ctx 传摄像头端口。
                // 【不再】用 VCamMicSetFile 让麦克风自己解文件 —— 那是两个独立
                // 解码器 + 两条时间轴，必然音视频不同步。
                const LONG rp = VCamMicSetPcmProvider(
                    m_micPort, &MicPcmFromCamera, (void*)(ULONG_PTR)m_port);
                if (rp != 0)
                    vcam::LogLine("[VCamBus] port=%u 麦克风 PCM 回调注册失败 rc=0x%08lX",
                                  m_port, (unsigned long)rp);
                vcam::LogLine("[VCamBus] port=%u 已挂载虚拟麦克风 %luHz/%luch（mic port=%lu）",
                              m_port, md.SampleRate, md.Channels, (unsigned long)m_micPort);
                // 配置里保存的音量（列表滑块可运行期热调，这里保证重挂后还原）
                {
                    const int v = cfg.audioVolume;
                    if (VCamMicSetVolume(m_micPort, v) == 0 && v != 100)
                        vcam::LogLine("[VCamBus] port=%u 麦克风音量=%d%%", m_port, v);
                }
            } else {
                vcam::LogLine("[VCamBus] port=%u 麦克风挂载失败 rc=0x%08lX", m_port, (unsigned long)rm);
                m_micPort = 0;
            }
        }
    }

    // 参数实际下发值（替代原先"注入环境变量后读回确认"的那条日志）：
    // 显式传参后这里打出来的就是库真正拿到的值，不用再去猜环境变量有没有生效。
    vcam::LogLine("[VCamBus] port=%u 编解码参数: GOP=%d CRF=%d BR_KBPS=%d VBV_KBPS=%d "
                  "MJPEG_Q=%d IDR_HOLD=%d IDR_BURST=%d PERIOD=%d%% DUMP=%d",
                  m_port, s.KeyInterval, s.Crf, s.BitrateKbps, s.VbvKbps,
                  s.MjpegQuality, s.IdrHoldMs, s.IdrBurstMs, s.PushPeriodPct, s.DumpH264);

    if (vpaths.empty())
        vcam::LogLine("[VCamBus] port=%u 摄像头已挂载 %dx%d@%d fmt=%d (彩条)，等待外部应用播放",
                      m_port, width, height, fps, fmtCode);
    else if (vpaths.size() > 1)
        vcam::LogLine("[VCamBus] port=%u 摄像头已挂载 %dx%d@%d fmt=%d "
                      "播放列表 %zu 个文件（首个 %s），等待外部应用播放",
                      m_port, width, height, fps, fmtCode, vpaths.size(),
                      vpaths.front().c_str());
    else
        vcam::LogLine("[VCamBus] port=%u 摄像头已挂载 %dx%d@%d fmt=%d %s，等待外部应用播放",
                      m_port, width, height, fps, fmtCode, vpaths.front().c_str());
    return 0;
}

bool VcamBusDevice::setMicVolume(int percent)
{
    const ULONG mp = m_micPort;
    if (mp == 0)
        return false;    // 未挂载麦克风：CameraManager 已把值存进配置，重挂后生效
    return VCamMicSetVolume(mp, percent) == 0;
}

void VcamBusDevice::setVideoPlaylist(const std::vector<std::string>& paths)
{
    if (m_port == 0)
        return;      // 未挂载：下次 startWithPort 自然用配置里的新列表

    // 转成 UTF-16；库内会立刻转存成 UTF-8，这些指针只需在本次调用内有效
    std::vector<std::wstring> wlist;
    std::vector<const wchar_t*> wptr;
    wlist.reserve(paths.size());
    for (const auto& p : paths)
        wlist.push_back(Utf8ToWide(p));
    wptr.reserve(wlist.size());
    for (const auto& w : wlist)
        if (!w.empty()) wptr.push_back(w.c_str());

    LONG r = VCamCameraSetSourcePlaylist(
        m_port, wptr.empty() ? nullptr : wptr.data(), (int)wptr.size());
    if (r != 0)
        vcam::LogLine("[VCamBus] port=%u 播放列表更新失败 rc=0x%08lX", m_port, (ULONG)r);
    else
        vcam::LogLine("[VCamBus] port=%u 播放列表已更新：%zu 个文件（下一个文件生效）",
                      m_port, wptr.size());
}

void VcamBusDevice::stop()
{
    RemoveMicSync();                     // 先卸麦克风（独立设备）
    if (m_port != 0) {
        VCamCameraCloseSource(m_port);   // 停推流线程 + 关视频文件
        VCamCameraRemove(m_port);        // 停彩条线程 + REMOVE_DEVICE（失败回退 VcamDetach）
        std::lock_guard<std::mutex> lk(g_portMx);
        ReleasePortLocked((int)m_port);
    }
    m_port = 0;
    m_running.store(false);
}

// 卸载虚拟麦克风：VCamMicRemove + 归还端口。同步，无麦克风时无操作。
void VcamBusDevice::RemoveMicSync()
{
    const ULONG mp = m_micPort;
    m_micPort = 0;
    if (mp == 0)
        return;
    VCamMicRemove(mp);
    std::lock_guard<std::mutex> lk(g_portMx);
    ReleasePortLocked((int)mp);
}

void VcamBusDevice::detachAsync()
{
    // 先同步停源（含 join 推流线程、关闭视频文件），再异步移除设备端口。
    // 顺序不可颠倒：若在推流线程仍在 PushFrame 时并发 Remove 同一端口，
    // 驱动侧状态异常，视频文件也永远不会关闭。
    // （推流线程的背压重试已有 run / 主机停流双重退出条件，join 不会挂死。）
    // 端口位【不能】在这里释放：本函数把设备移除放到独立线程里做，而端口分配器
    // 只看进程内位图判断空闲，看不到"这个口正在被移除"的状态。若此刻就清位，
    // 期间新挂载可能拿到同一个口，随后被这个线程里的 VCamCameraRemove(port) 摘掉
    // （表现为"刚刚挂上的摄像头莫名消失"）。所以释放放在线程里、移除完成之后。
    const ULONG port = m_port;
    const ULONG micPort = m_micPort;
    m_micPort = 0;
    if (port != 0)
        VCamCameraCloseSource(port);   // 先同步停源（含 join 推流线程、关视频文件）

    m_port = 0;
    m_running.store(false);

    if (port != 0 || micPort != 0) {
        // 设备 PnP 移除较慢，放独立线程（不阻塞调用者）。
        // 顺带清掉这次卸载留下的幽灵节点（摄像头功能 + 复合设备父节点）：不清
        // 的话每次挂载/卸载都会在"显示隐藏设备"里多一个同名灰摄像头，堆积后
        // dshow/MF 可能枚举到残留实例（播放器黑屏/花屏）。PnP 收尾需要时间：
        // 延迟一小段再扫，有删到就再扫一轮（Parent 会在子节点删完后才变成幽灵）。
        std::thread([port, micPort]() {
            // 先卸麦克风（独立设备，独立端口）
            if (micPort != 0) {
                VCamMicRemove(micPort);
                {
                    std::lock_guard<std::mutex> lk(g_portMx);
                    ReleasePortLocked((int)micPort);
                }
            }
            if (port == 0)
                return;
            VCamCameraRemove(port);
            // 设备真正移除之后才归还端口位：在此之前这个口仍被驱动视为占用，
            // 提前归还会让新挂载撞上同一个口（见 detachAsync 开头注释）。
            {
                std::lock_guard<std::mutex> lk(g_portMx);
                ReleasePortLocked((int)port);
            }
            for (int i = 0; i < 4; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                if (vcam::DriverManager().PurgeVcamGhosts() == 0)
                    break;
            }
        }).detach();
    }
}

bool VcamBusDevice::streaming() const
{
    // 列表"推流中"= 外部相机应用正在播放本虚拟摄像头。
    // 直接问库即可，无需本类再维护状态机。
    if (!m_running.load() || m_port == 0)
        return false;
    return VCamCameraSourcePlaying(m_port) > 0;
}
