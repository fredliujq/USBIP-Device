//
//  vcambus_device.h
//  VNewCamBackend - 本地摄像头 vcambus 后端
//
//  通过 VCamBus 自研总线 SDK（SDK\Include\vcam_camera.h + camera-D.dll，DLL 形态）
//  在 VCAMBUS 虚拟 USB 总线上添加/移除 UVC 摄像头，不依赖 usbip-win2 vhci。
//
//  【2026-09-08 重构】摄像头功能已全部下沉到 USBDeviceLib\Camera 静态库：
//    - vcam_camera.c      ：挂载/移除/推帧/格式协商（底层）
//    - vcam_source.cpp    ：源引擎（播放状态机、节拍、视频文件读取、解码转码、
//                           H.264 访问单元组装、背压重试）
//    - frame_source / VideoDecoder / H264Encoder / MjpegEncoder / colorbar：
//                           媒体件，此前在本 backend 下，现已搬入库内，
//                           与网络摄像头（UsbipServer）共用底层库
//                           共用同一份实现。
//  本类因此只剩"配置转换 + 调用库"：start 挂载并装载源，stop 卸载并移除设备，
//  streaming 直接问库。文件句柄随播放启停（不随挂载常驻）的行为由库保证。
//
//  对齐 H264Camera 的已验证策略（AUD / SPS-PPS 仅 IDR 前 / 首帧必须 IDR /
//  开流 IDR hold / 背压 1ms）已固化在库里，本类无需再实现。
//

#pragma once

#include <windows.h>
#include <atomic>
#include <string>

#include "ICamTransport.h"
#include "vcam_camera.h"

// 本地摄像头 vcambus 后端：一个对象 = 一个 VCamBus 摄像头端口。
// 实现 ICamTransport 接口（本地摄像头后端）。
class VcamBusDevice : public ICamTransport {
public:
    VcamBusDevice();
    ~VcamBusDevice() override;

    // ICamTransport
    bool start(const CamConfig& cfg) override;
    void stop() override;
    void detachAsync() override;
    bool running() const override { return m_running.load(); }
    bool streaming() const override;
    // 本地摄像头由系统上的应用直接播放，没有"客户端连接"概念，恒 false。
    bool clientConnected() const override { return false; }
    int  attachInfo() const override { return (int)m_port; }

    // 运行期替换视频文件播放列表（换文件 / 调顺序）。已挂载时也能调：
    // 转给库内 VCamCameraSetSourcePlaylist，从下一个文件边界生效，不打断画面。
    void setVideoPlaylist(const std::vector<std::string>& paths) override;

    // 运行期调麦克风音量（0..100）。已挂载麦克风时立即生效（库内对 PCM 施加
    // 增益）；未挂载麦克风返回 false。
    bool setMicVolume(int percent) override;

    // 指定端口挂载（供 CameraManager 的 vcambus 端口分配器使用）：
    //   vcamPort: 1..16 = 显式使用该空闲口；0 = 驱动自动分配（start 的默认路径）。
    //   返回 VCamCameraAdd 错误码：0 = 成功并已挂载；
    //   0xC0000035 = 端口被占用（本进程槽位或驱动仍占用），调用方应换一个口重试。
    //   start() 等价于 startWithPort(cfg, 0)。
    int  startWithPort(const CamConfig& cfg, int vcamPort);

    // 最后一次 start() 的失败原因（成功时为空）。控制器把它回给 UI ——
    // 挂载失败最常见的原因就是"驱动没跑"和"16 个端口占满"，两者处理方式
    // 完全不同，只回一个"挂载失败"等于让用户自己猜。
    const std::string& lastError() const { return m_lastError; }

private:
    // 卸载虚拟麦克风（VCamMicRemove + 归还端口）。同步。无麦克风时无操作。
    void RemoveMicSync();

    ULONG m_port = 0;              // VCamBus 端口（VCamCameraAdd 分配）
    ULONG m_micPort = 0;           // 虚拟麦克风端口（VCamMicAdd 分配；0 = 未挂载）
    std::atomic<bool> m_running{false};
    std::wstring m_nameW;          // UTF-16 摄像头名（VCAM_CAMERA_DESC.Name）
    std::wstring m_micNameW;       // UTF-16 麦克风名（VCAM_MIC_DESC.Name）
    int  m_width  = 640;
    int  m_height = 480;
    int  m_fps    = 30;
    std::string m_lastError;       // 见 lastError()
};
