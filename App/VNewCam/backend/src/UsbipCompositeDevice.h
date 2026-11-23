// UsbipCompositeDevice.h - USB/IP 复合设备（摄像头 + 麦克风，单端口单 busid）
//
// 封装 usbip_composite-D/R.dll 的 C API（动态加载）。
// 一台复合设备 = 一个 USB/IP busid，一次 attach 同时得到 UVC 摄像头 + UAC 麦克风
// （Windows 用 IAD 拆成两个功能）。所有 USB/IP 设备共用同一个服务端口（usbipPort）。
#pragma once

#include "ICamTransport.h"

#include <memory>
#include <string>

namespace vcam {

class UsbipCompositeDevice : public ICamTransport {
public:
    UsbipCompositeDevice();
    ~UsbipCompositeDevice() override;

    bool start(const CamConfig& cfg) override;
    void stop() override;
    void detachAsync() override;

    bool running() const override;
    bool clientConnected() const override;
    int  attachInfo() const override;

    // 最近一次失败原因（供 Attach 回给 UI）。
    const std::string& lastError() const { return m_lastError; }

    // 探测媒体文件（含视频/音频），返回是否识别以及流参数（0 = 未知）。
    static bool probeFile(const std::string& pathUtf8,
                          int* hasVideo, int* hasAudio,
                          int* width, int* height, int* fps, int* rate, int* channels,
                          std::string* videoCodec = nullptr);

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    std::string m_lastError;
};

} // namespace vcam
