//
//  composite_device.h
//  VNewCamBackend - 本地摄像头【复合库】后端
//
//  与 VcamBusDevice 的区别：媒体源不用 camera 库自带的源引擎（VCamCameraOpenSource），
//  而用复合库（composite-D.dll，见 USBDeviceLib\SDK\Include\composite_source.h）——
//  那份源 + 推流是从 FilterGraph 的 VideoFileSource / UvcSink 原样移植来的，音视频
//  同源同播放头，同步表现与 FilterGraph 一致。
//
//  分工：
//    · 视频源 + 推流：复合库（composite_open/set_*/start/attach_camera/start_push）；
//    · 虚拟麦克风：仍由本类挂（VCamMicAdd），PCM 回调改从 composite_get_audio 取 ——
//      与 VcamBusDevice 的 MicPcmFromCamera 同一套路，只是供数方换成复合源。
//
//  播放生命周期：复合库按"主机打开摄像头才开播、关掉就停"（composite_start 只准备），
//  所以本类挂载完就处于"等主机播放"状态。
//
#pragma once

#include <windows.h>
#include <atomic>
#include <string>
#include <vector>

#include "ICamTransport.h"
#include "composite_source.h"

class CompositeDevice : public ICamTransport {
public:
    CompositeDevice();
    ~CompositeDevice() override;

    // ICamTransport
    bool start(const CamConfig& cfg) override;
    void stop() override;
    void detachAsync() override;
    bool running() const override { return m_running.load(); }
    bool streaming() const override;
    bool clientConnected() const override { return false; }
    int  attachInfo() const override { return (int)m_port; }

    // 运行期替换播放列表（换文件 / 调顺序）。与 VcamBusDevice 同语义：不打断
    // 当前文件，播到末尾后按新列表继续；清空 = 转彩条源。
    void setVideoPlaylist(const std::vector<std::string>& paths) override;

    // 运行期调麦克风音量（0..100）。与 VcamBusDevice 同语义。
    bool setMicVolume(int percent) override;

    // 最后一次 start() 的失败原因（成功时为空）。
    const std::string& lastError() const { return m_lastError; }

private:
    // 卸载虚拟麦克风（VCamMicRemove + 归还端口）。同步。无麦克风时无操作。
    void RemoveMicSync();

    composite_source_t* m_src = nullptr;   // 复合源（open 到 close 之间非空）
    ULONG m_port    = 0;                   // 摄像头端口（复合库 attach 后回报）
    ULONG m_micPort = 0;                   // 虚拟麦克风端口（0 = 未挂载）
    std::atomic<bool> m_running{ false };
    std::wstring m_nameW;
    std::wstring m_micNameW;
    int m_width  = 640;
    int m_height = 480;
    int m_fps    = 30;
    std::string m_lastError;
};
