//
//  UsbipCameraDevice.cpp
//  VNewCamBackend - 网络摄像头（USB/IP）后端实现
//
//  原先这套逻辑散在 CameraManager 里（RegisterNetCameraLocked /
//  RemoveNetDeviceLocked 直接操作 UsbipServer + MediaPipeline），控制器必须知道
//  服务器池索引、帧源、pauseCheck 等网络细节。现在内聚到本类，控制器只调
//  ICamTransport 的 start/stop/streaming/clientConnected。
//

#include "UsbipCameraDevice.h"

#include <atomic>
#include <cstdlib>
#include <string>
#include <utility>

#include "../SDK/Include/vcam_log.h"   // 库内日志出口（不再依赖 backend 私有 Log.h）

namespace vcam {
namespace {

uint16_t ParseHex16(const std::string& s, uint16_t def)
{
    if (s.empty())
        return def;
    char* end = nullptr;
    unsigned long v = std::strtoul(s.c_str(), &end, 0);
    if (end == s.c_str())
        return def;
    return (uint16_t)(v & 0xFFFF);
}

// UVC 序列号只需在同一服务器内唯一。原先用的是配置里的摄像头 id（由控制器
// 传入），走接口后实现拿不到该 id，这里用进程内自增序号代替。
int NextSerialNo()
{
    static std::atomic<int> n{0};
    return ++n;
}

} // namespace

UsbipCameraDevice::UsbipCameraDevice(std::shared_ptr<UsbipServer> server)
    : m_server(std::move(server))
{
}

UsbipCameraDevice::~UsbipCameraDevice()
{
    stop();
}

bool UsbipCameraDevice::start(const CamConfig& cfg)
{
    if (!m_server || m_idx >= 0)
        return false;

    UvcDevice::Config uc;
    uc.name      = cfg.name.empty() ? "VCam Net Camera" : cfg.name;
    uc.width     = cfg.width;
    uc.height    = cfg.height;
    uc.fps       = cfg.fps;
    uc.format    = cfg.format.empty() ? "yuy2" : cfg.format;
    // UVC 描述符只需要一个路径做展示（帧源才负责按顺序播放整张列表）
    uc.videoPath = cfg.videoPaths.empty() ? cfg.videoPath : cfg.videoPaths.front();
    uc.idVendor  = ParseHex16(cfg.vid, 0xBB20);
    uc.idProduct = ParseHex16(cfg.pid, 0xCC10);
    uc.serial    = "VCAM-" + std::to_string(NextSerialNo());

    const int idx = m_server->addCamera(uc);
    if (idx < 0) {
        VCamLogLine("[Net] addCamera 失败（name=%s）", cfg.name.c_str());
        return false;
    }
    m_idx = idx;

    MediaPipeline::Config fc;
    fc.width     = cfg.width;
    fc.height    = cfg.height;
    fc.fps       = cfg.fps;
    fc.format    = uc.format;
    // 播放列表：帧源按顺序循环播放（顺序即数组顺序）
    fc.videoPaths = cfg.videoPaths;
    fc.videoPath  = cfg.videoPaths.empty() ? cfg.videoPath : cfg.videoPaths.front();
    // MJPEG 质量由配置传入（CamConfig::mjpegQuality）。
    // 0 = 库内按分辨率自动分档；>0 直接用配置值。
    fc.mjpegQuality = cfg.mjpegQuality;
    // 管线日志接进后台统一日志（MediaCommon 自身不依赖任何日志实现）
    fc.logSink = [](const char* msg, void*) { VCamLogLine("[fs] %s", msg); };

    auto src = std::make_unique<MediaPipeline>(fc);
    // 没有客户端正在播放时暂停解码，并让管线关闭视频文件，避免停止
    // 播放后文件句柄一直保持打开（占用文件导致无法删除/移动/重命名）。
    src->setPauseCheck([this]() {
        return !m_server || !m_server->hasActiveClient(m_idx);
    });
    src->start([this](const uint8_t* d, size_t n) {
        if (m_server)
            m_server->onVideoFrame(m_idx, d, n);
    });
    m_source = std::move(src);

    VCamLogLine("[Net] 摄像头已注册到 USB/IP 服务器 (busid 1-%d)", idx + 1);
    return true;
}

void UsbipCameraDevice::stop()
{
    // 顺序不可颠倒：先停帧源，MediaPipeline::stop() 会结束解码线程，确保之后
    // 不会再有回调引用本对象或服务器。
    if (m_source) {
        m_source->stop();
        m_source.reset();
    }
    if (m_server && m_idx >= 0)
        m_server->removeCamera(m_idx);
    m_idx = -1;
}

void UsbipCameraDevice::setVideoPlaylist(const std::vector<std::string>& paths)
{
    // 帧源支持运行期热替换：不打断当前正在播的文件，从下一个文件边界生效。
    // 未挂载时什么都不用做（下次 start 会用配置里的新列表）。
    if (m_source)
        m_source->setPlaylist(paths);
}

void UsbipCameraDevice::detachAsync()
{
    stop();   // 网络侧移除很快，不必另起线程
}

bool UsbipCameraDevice::running() const
{
    return m_idx >= 0;
}

bool UsbipCameraDevice::streaming() const
{
    return m_server && m_idx >= 0 && m_server->hasActiveClient(m_idx);
}

bool UsbipCameraDevice::clientConnected() const
{
    return m_server && m_idx >= 0 && m_server->isAttached(m_idx);
}

int UsbipCameraDevice::attachInfo() const
{
    return m_idx;
}

} // namespace vcam
