//
//  UsbipCameraDevice.h
//  VNewCamBackend - 网络摄像头（USB/IP）后端
//
//  与本地 VcamBusDevice 对称：同样实现 ICamTransport，控制器只按接口操作，
//  不感知"USB/IP 服务器 / 服务器池索引 / 帧源"这些网络细节。
//
//  一个对象 = USB/IP 服务器池里的一个摄像头槽位。多个网络摄像头共用同一个
//  UsbipServer（由控制器持有并启停），因此这里持有它的 shared_ptr：控制器
//  停止服务器时对象不会立刻析构，避免帧源线程仍在回调而服务器已被销毁
//  （此前 pauseCheck / onVideoFrame 回调跨线程裸读 m_server 是 use-after-free）。
//

#pragma once

#include <memory>

#include "../SDK/Include/ICamTransport.h"
#include "vcam_usbip_export.h"
#include "../SDK/Include/MediaPipeline.h"
#include "UsbipServer.h"

namespace vcam {

// 类本身【不】导出（否则 STL 成员触发 C4251、基类触发 C4275），
// 只导出调用方需要的成员函数。
class UsbipCameraDevice : public ICamTransport {
public:
    // server: 共享的 USB/IP 服务器（不可为空；启停由控制器负责）
    explicit VCAM_USBIP_API UsbipCameraDevice(std::shared_ptr<UsbipServer> server);
    VCAM_USBIP_API ~UsbipCameraDevice() override;

    // 注册槽位并启动帧源
    VCAM_USBIP_API bool start(const CamConfig& cfg) override;
    // 停帧源并释放槽位（先停帧源：确保不再有回调引用本对象/服务器）
    VCAM_USBIP_API void stop() override;
    // 网络侧移除很快，无需异步，直接走 stop()
    VCAM_USBIP_API void detachAsync() override;

    // 运行期替换视频文件播放列表（换文件 / 调顺序）：转给帧源热替换，
    // 从下一个文件边界生效，不打断正在播的画面。
    VCAM_USBIP_API void setVideoPlaylist(const std::vector<std::string>& paths) override;

    VCAM_USBIP_API bool running() const override;          // 是否已注册到服务器池
    VCAM_USBIP_API bool streaming() const override;        // 是否有客户端正在播放
    VCAM_USBIP_API bool clientConnected() const override;  // 客户端是否已 attach
    VCAM_USBIP_API int  attachInfo() const override;       // 服务器池索引（-1 = 未注册）

private:
    std::shared_ptr<UsbipServer> m_server;
    int  m_idx = -1;
    std::unique_ptr<MediaPipeline> m_source;
};

} // namespace vcam
