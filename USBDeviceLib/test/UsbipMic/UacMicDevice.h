/*
 * UacMicDevice.h
 *
 * 网络麦克风（UsbipMic 库）的 UAC1 设备模型：描述符 + ep0 请求处理。
 *
 * 与本仓库同类的"设备模型"平行存在：
 *    Usbip/UvcDevice      —— 网络摄像头的 UVC 设备
 *    Audio/uac_tables.h   —— 本地麦克风的 UAC 描述符（vcambus 驱动用）
 * 本文件是网络侧的 UAC 麦克风，按 Config 动态生成描述符（多台麦克风可共存，
 * 采样率 / 声道可配），与上面两者都不共享代码。
 *
 * 为什么是 UAC1：Win7 只内置 UAC1（usbaudio.sys），UAC2（usbaudio2.sys）要 Win10。
 * 设备结构（照本地库实测可用的形态）：
 *   IAD + AudioControl(IT→FU→OT) + AudioStreaming(alt0/alt1 + 等时 IN 0x81)
 * 设备级 bDeviceClass/SubClass/Protocol 必须是 EF/02/01 —— 否则 Windows 的
 * usbccgp 会把流接口从功能里拆出去，usbaudio.sys 拿不到音频格式（"设备存在但没声"）。
 *
 * 【数据方向】等时 IN 的 PCM 由服务器从音源拉取（UsbipMicServer::setAudioPull），
 * 本类只负责"设备长什么样、主机说什么话"。
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <cstddef>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

class UacMicDevice {
public:
    struct Config {
        std::string name     = "VCam Net Microphone";
        uint32_t    rate     = 48000;   // 采样率 Hz（描述符里只声明这一个离散值）
        int         channels  = 2;      // 1 单声道 / 2 立体声
        int         bits      = 16;     // 位深（UAC1 + PCM，固定 16）
        uint16_t    idVendor  = 0xBB10; // 与本地麦克风一致（摄像头是 BB20）
        uint16_t    idProduct = 0xCC20; // 摄像头是 CC10
        uint16_t    bcdDevice = 0x0001;
        uint32_t    speed     = 3;      // USB_SPEED_HIGH
        std::string serial;             // optional iSerial
        int         volumePercent = 100; // 初始音量（0..100，100 = 不衰减）
        /* 等时 IN 端点 bmAttributes（【实测 0x05 与 0x07 均可用，效果无差别】）：
         *   0x05 = 等时 + 异步（真实 USB 麦克风最常见的声明）← 默认
         *   0x07 = 本地麦克风库（vcambus / uac_tables.h）在用的值，实测同样可用
         *   0x09 = adaptive：UAC1 只允许 OUT 端点用它（上一版误用为默认，
         *          客户端实测无声 —— 不要再用）
         * 可按客户端实测调整。 */
        uint8_t     epAttributes = 0x05;
        uint8_t     epInterval   = 4;    // HS：2^(4-1) 微帧 = 1ms
    };

    explicit UacMicDevice(Config cfg = {});
    ~UacMicDevice();

    const Config& config() const { return m_cfg; }

    /* ---- 描述符 ---- */
    const uint8_t* devDescriptor() const { return m_devDesc.data(); }
    const uint8_t* cfgDescriptor() const { return m_cfgDesc.data(); }
    size_t         cfgDescriptorLen() const { return m_cfgDesc.size(); }
    const uint8_t* stringDescriptor(uint8_t idx) const;
    size_t         stringDescriptorLen(uint8_t idx) const;

    /* ---- DEVLIST（usbip_usb_device + 每接口 4 字节）需要的字段 ---- */
    uint16_t idVendor()    const { return m_cfg.idVendor; }
    uint16_t idProduct()   const { return m_cfg.idProduct; }
    uint16_t bcdDevice()   const { return m_cfg.bcdDevice; }
    uint32_t speed()       const { return m_cfg.speed; }
    uint8_t  devClass()    const { return 0xEF; }   // Misc（IAD 要求）
    uint8_t  devSubClass() const { return 0x02; }   // Common
    uint8_t  devProtocol() const { return 0x01; }   // IAD
    int      numInterfaces() const { return 2; }    // AC + AS
    // 第 i 个接口的 {bInterfaceClass, SubClass, Protocol, padding}
    void     ifaceInfo(int i, uint8_t out[4]) const;

    /* ---- 端点与流 ---- */
    uint32_t isoInEndpoint() const { return kEpIsoIn; }   // 0x81
    uint32_t intrInEndpoint() const { return 0; }         // 无通知端点
    // 每包负载（= 每毫秒字节数），与描述符 wMaxPacketSize 一致
    uint32_t isoPacketSize() const { return m_bytesPerMs; }
    bool     isAudio() const { return true; }

    /* ---- ep0：标准请求 + UAC 类请求。返回 Linux errno（0 = 成功） ---- */
    // inData/inLen = OUT 方向控制传输的载荷（音量/静音 SET_CUR 在这里）；
    // IN 方向的结果写入 outData，长度写 *outLen。
    int handleSetup(const uint8_t setup[8], const uint8_t* inData, size_t inLen,
                    uint8_t* outData, size_t outCap, size_t* outLen);

    /* ---- "主机是否在播放"（服务器据此维护 streaming 状态） ---- */
    // 开始：标准 SET_INTERFACE(接口 1, alt 1)；停止：SET_INTERFACE(接口 1, alt 0)
    bool isStreamStart(const uint8_t setup[8]) const;
    bool isStreamStop(const uint8_t setup[8]) const;

    /* ---- 音量（0..100，100 = 不衰减） ---- */
    int  volumePercent() const { return m_volumePercent.load(); }
    bool muted() const { return m_mute.load(); }
    // 设置音量（宿主调用；不回调，避免自己设的值又绕回来）
    void setVolumePercent(int percent);
    // 主机改动音量 / 静音后的通知（在客户端线程上触发），实现里只做转发
    void setVolumeCallback(std::function<void(int)> cb);

    /* ---- 描述符里的实体/接口/端点 ID（本地库实测取值） ---- */
    enum {
        kIfAC     = 0,     // AudioControl 接口号
        kIfAS     = 1,     // AudioStreaming 接口号
        kIdIT     = 1,     // 输入端子（麦克风）
        kIdFU     = 2,     // 特性单元（静音 + 音量）
        kIdOT     = 3,     // 输出端子（USB 流）
        kEpIsoIn  = 0x81,  // 等时 IN 端点【地址】（描述符里用，含 0x80 方向位）
        /* 【USB/IP 协议的 ep 字段是"端点号"，不带方向位】方向由 header 的
         * direction 字段单独给 —— 摄像头那条路（Usbip/UsbipServer）写死
         * ep==2 / ep==3 就是这个约定。服务器路由必须用本值，拿 kEpIsoIn(0x81)
         * 去比会永远匹配不上，每个等时 URB 都被 EPIPE 掉（实测症状：主机
         * STREAM START 正常、设备也能枚举，但一条 ISO 请求都进不来 → 没声音）。 */
        kEpIsoInNum = 0x01,
    };

    // 每毫秒字节数：rate*ch*(bits/8)/1000 向上取整后再按采样帧对齐 ——
    // 44100×2/1000 = 88.2，截断成 88 会把需要 90B 的推送切成 88+2（1 个采样
    // 的病态包）；wMaxPacketSize 必须装得下最大帧。
    static uint32_t BytesPerMs(uint32_t rate, int channels, int bits);
    // 0..100 音量 ↔ UAC 音量值（1/256 dB：0 = 0dB，0x8000 = -128dB）
    static int16_t PercentToUacVolume(int percent);
    static int     UacVolumeToPercent(int16_t uac);

private:
    Config   m_cfg;
    uint32_t m_bytesPerMs = 192;   // 构造期由 rate/channels/bits 定

    std::vector<uint8_t> m_devDesc;
    std::vector<uint8_t> m_cfgDesc;
    std::vector<uint8_t> m_strLang;
    std::vector<uint8_t> m_strMfg;
    std::vector<uint8_t> m_strProd;
    std::vector<uint8_t> m_strSerial;

    // 运行期状态（ep0 在客户端线程写，音频线程读 → 原子量）
    std::atomic<int16_t>  m_volumeRaw{0};        // UAC 音量值（0 = 0dB）
    std::atomic<int>      m_volumePercent{100};
    std::atomic<bool>     m_mute{false};
    std::atomic<uint32_t> m_rateCur{0};          // SET_CUR 采样率回读值
    std::atomic<int>      m_altSetting{0};       // AS 接口当前 alt（1 = 开流）

    std::mutex m_cbMx;
    std::function<void(int)> m_volCb;

    void buildDeviceDescriptor();
    void buildConfigDescriptor();
    void buildStringDescriptors();
    void appendUtf16Descriptor(std::vector<uint8_t>& out, const std::string& text);

    // UAC 类请求：返回 Linux errno（0 = 成功，-EPIPE = STALL）
    int handleUacClassRequest(uint8_t bmReq, uint8_t bReq,
                              uint16_t wValue, uint16_t wIndex, uint16_t wLength,
                              const uint8_t* inData, size_t inLen,
                              uint8_t* outData, size_t outCap, size_t* outLen);
    void notifyVolume();
};
