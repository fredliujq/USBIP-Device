//
//  mic_device.h
//  VNewCamBackend - 本地【纯麦克风】设备（MicDevice 库）
//
//  与 CompositeDevice（复合库：源 + 视频设备 + 音频设备）并列的第二种本地设备：
//  它不出视频，只挂一台 UAC 麦克风 —— 用的是 MicDevice 库（micdev-D.dll，
//  API 前缀 VCamMicDev*；那份源码是 audio 库的独立副本，两者互不影响）。
//
//  用途：单独给一台虚拟麦克风（外部应用录音 / 只测音频链路），不需要复合源。
//  音源：库内测试音（CamConfig::micToneHz，默认 440Hz）；0 = 静音。
//        以后要接真实音源（外部 PCM / 文件）只需在这里再调库接口。
//
//  与 CompositeDevice 一样不持有媒体源：挂上就等主机来取流。
//  端口分配、GUID 解析、日志出口、幽灵节点清理都复用同一套共用模块。
//
#pragma once

#include <windows.h>
#include <atomic>
#include <string>

#include "ICamTransport.h"

class MicDevice : public ICamTransport {
public:
    MicDevice();
    ~MicDevice() override;

    // ICamTransport
    bool start(const CamConfig& cfg) override;
    void stop() override;
    void detachAsync() override;
    bool running() const override { return m_running.load(); }
    bool streaming() const override;
    bool clientConnected() const override { return false; }
    int  attachInfo() const override { return (int)m_port; }

    // 运行期调麦克风音量（0..100，100 = 原始）。库内增益立即生效。
    bool setMicVolume(int percent) override;

    // 最后一次 start() 的失败原因（成功时为空）。
    const std::string& lastError() const { return m_lastError; }

private:
    // 卸载麦克风（VCamMicDevRemove + 归还端口）。同步。
    void RemoveSync();

    ULONG m_port = 0;                       // 麦克风端口（库回报）
    std::atomic<bool> m_running{ false };
    // 设备移除后是否清理幽灵节点（来自 CamConfig::purgeGhosts，挂载时记录）
    bool m_purgeGhosts = true;
    std::wstring m_nameW;                   // 设备名（UTF-16，给库的 Name 字段）
    std::string m_lastError;
};
