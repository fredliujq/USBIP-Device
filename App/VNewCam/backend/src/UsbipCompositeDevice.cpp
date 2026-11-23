// UsbipCompositeDevice.cpp - USB/IP 复合设备实现
#include "UsbipCompositeDevice.h"

#include <windows.h>

#include "usbip_composite.h"
#include "Log.h"

namespace {

// UTF-8 -> UTF-16。配置/UI 传来的路径与名字都是 UTF-8，中文文件名必须用
// MultiByteToWideChar 正确转换；直接 std::wstring(s.begin(), s.end()) 会把每个
// UTF-8 字节当成一个 wchar_t，中文文件名变成乱码，导致库按乱码路径找不到文件。
std::wstring ToWide(const std::string& s)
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

} // namespace

namespace vcam {

struct UsbipCompositeDevice::Impl {
    HMODULE module = nullptr;
    decltype(&UsbipCompCreate) create = nullptr;
    decltype(&UsbipCompDestroy) destroy = nullptr;
    decltype(&UsbipCompStart) start = nullptr;
    decltype(&UsbipCompStop) stop = nullptr;
    decltype(&UsbipCompGetStats) stats = nullptr;
    decltype(&UsbipCompProbeFile) probe = nullptr;

    USBIP_COMP_HANDLE handle = nullptr;
    std::wstring deviceName;
    std::wstring filePath;

    static void USBIP_COMP_CALL logCb(const char* msg, void* /*ctx*/)
    {
        if (msg != nullptr)
            LogLine("[UsbipComp] %s", msg);
    }

    bool load(std::string& err)
    {
#ifdef _DEBUG
        const char* dll = "usbip_composite-D.dll";
#else
        const char* dll = "usbip_composite-R.dll";
#endif
        module = LoadLibraryA(dll);
        if (module == nullptr) {
            err = std::string("无法加载 ") + dll + "（请把该 DLL 放到程序同目录）";
            return false;
        }
#define LOAD(m, s) m = reinterpret_cast<decltype(m)>(GetProcAddress(module, s))
        LOAD(create, "UsbipCompCreate");
        LOAD(destroy, "UsbipCompDestroy");
        LOAD(start, "UsbipCompStart");
        LOAD(stop, "UsbipCompStop");
        LOAD(stats, "UsbipCompGetStats");
        LOAD(probe, "UsbipCompProbeFile");
#undef LOAD
        if (create == nullptr || destroy == nullptr || start == nullptr || stop == nullptr) {
            err = std::string(dll) + " 导出表不完整";
            FreeLibrary(module);
            module = nullptr;
            return false;
        }
        return true;
    }

    void unload()
    {
        if (module != nullptr) {
            FreeLibrary(module);
            module = nullptr;
        }
        create = nullptr;
        destroy = nullptr;
        start = nullptr;
        stop = nullptr;
        stats = nullptr;
        probe = nullptr;
    }

    ~Impl()
    {
        if (handle != nullptr && stop != nullptr && destroy != nullptr) {
            stop(handle);
            destroy(handle);
            handle = nullptr;
        }
        unload();
    }
};

UsbipCompositeDevice::UsbipCompositeDevice() : m_impl(new Impl()) {}

UsbipCompositeDevice::~UsbipCompositeDevice() = default;

bool UsbipCompositeDevice::start(const CamConfig& cfg)
{
    m_lastError.clear();
    if (!m_impl->load(m_lastError))
        return false;

    m_impl->deviceName = ToWide(cfg.name);
    if (m_impl->deviceName.empty())
        m_impl->deviceName = L"USB/IP Composite Camera";

    // 媒体文件：优先 audioFile（麦克风对话框选的含音视频文件），否则用 videoPath/videoPaths 首项。
    std::string file = cfg.audioFile;
    if (file.empty())
        file = cfg.videoPath;
    if (file.empty() && !cfg.videoPaths.empty())
        file = cfg.videoPaths.front();
    m_impl->filePath = ToWide(file);

    m_impl->handle = m_impl->create();
    if (m_impl->handle == nullptr) {
        m_lastError = "UsbipCompCreate 失败";
        return false;
    }

    USBIP_COMP_CONFIG comp{};
    comp.structSize = sizeof(comp);
    comp.tcpPort = static_cast<uint16_t>(cfg.tcpPort > 0 ? cfg.tcpPort : 3240);
    comp.idVendor = 0xBB20;
    comp.idProduct = 0xCD10;   // 复合设备
    comp.width = cfg.width > 0 ? cfg.width : 640;
    comp.height = cfg.height > 0 ? cfg.height : 480;
    comp.fps = cfg.fps > 0 ? cfg.fps : 30;
    // 视频格式：默认 MJPEG（复合库只支持 YUY2/MJPEG）。
    comp.videoFormat = (cfg.format == "yuy2") ? USBIP_COMP_VF_YUY2 : USBIP_COMP_VF_MJPEG;
    comp.sampleRate = cfg.audioRate > 0 ? cfg.audioRate : 48000;
    comp.channels = cfg.audioChannels > 0 ? cfg.audioChannels : 2;
    comp.mjpegQuality = cfg.mjpegQuality > 0 ? cfg.mjpegQuality : 95;
    comp.deviceName = m_impl->deviceName.c_str();
    comp.filePath = m_impl->filePath.empty() ? nullptr : m_impl->filePath.c_str();
    comp.disableVideo = 0;   // 复合：视频始终开
    comp.disableAudio = 0;   // 复合：音频始终开
    comp.logCallback = &Impl::logCb;
    comp.logContext = nullptr;

    int rc = m_impl->start(m_impl->handle, &comp);
    if (rc != USBIP_COMP_OK) {
        m_impl->destroy(m_impl->handle);
        m_impl->handle = nullptr;
        m_lastError = "UsbipCompStart 失败（错误码 " + std::to_string(rc) +
                      "，检查端口 " + std::to_string(comp.tcpPort) +
                      " 是否被占用、媒体文件是否存在）";
        return false;
    }
    LogLine("[UsbipComp] 已启动复合设备：%s 端口=%d %dx%d@%d 采样率=%d 声道=%d 文件=%s",
            cfg.name.c_str(), comp.tcpPort, comp.width, comp.height, comp.fps,
            comp.sampleRate, comp.channels,
            m_impl->filePath.empty() ? "(彩条+静音)" : file.c_str());
    return true;
}

void UsbipCompositeDevice::stop()
{
    if (m_impl->handle != nullptr && m_impl->stop != nullptr)
        m_impl->stop(m_impl->handle);
}

void UsbipCompositeDevice::detachAsync()
{
    stop();
}

bool UsbipCompositeDevice::running() const
{
    return m_impl->handle != nullptr;
}

bool UsbipCompositeDevice::clientConnected() const
{
    if (m_impl->handle == nullptr || m_impl->stats == nullptr)
        return false;
    USBIP_COMP_STATS st{};
    st.structSize = sizeof(st);
    if (m_impl->stats(m_impl->handle, &st) != USBIP_COMP_OK)
        return false;
    return st.attached != 0;
}

int UsbipCompositeDevice::attachInfo() const
{
    return m_impl->handle != nullptr ? 0 : -1;
}

bool UsbipCompositeDevice::probeFile(const std::string& pathUtf8,
                                     int* hasVideo, int* hasAudio,
                                     int* width, int* height, int* fps,
                                     int* rate, int* channels,
                                     std::string* videoCodec)
{
#ifdef _DEBUG
    const char* dll = "usbip_composite-D.dll";
#else
    const char* dll = "usbip_composite-R.dll";
#endif
    HMODULE mod = LoadLibraryA(dll);
    if (mod == nullptr)
        return false;
    auto probe = reinterpret_cast<decltype(&UsbipCompProbeFile)>(GetProcAddress(mod, "UsbipCompProbeFile"));
    if (probe == nullptr) {
        FreeLibrary(mod);
        return false;
    }
    std::wstring wpath = ToWide(pathUtf8);
    USBIP_COMP_FILE_INFO info{};
    info.structSize = sizeof(info);
    bool ok = (probe(wpath.c_str(), &info) == USBIP_COMP_OK);
    if (ok) {
        if (hasVideo) *hasVideo = info.hasVideo;
        if (hasAudio) *hasAudio = info.hasAudio;
        if (width) *width = info.width;
        if (height) *height = info.height;
        if (fps) *fps = info.fps > 0 ? info.fps : 30;
        if (rate) *rate = info.sampleRate;
        if (channels) *channels = info.channels;
        if (videoCodec) *videoCodec = info.videoCodec;
    }
    FreeLibrary(mod);
    return ok;
}

} // namespace vcam
