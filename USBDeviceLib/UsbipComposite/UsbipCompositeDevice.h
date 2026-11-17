/* UsbipCompositeDevice.h —— USB/IP【复合设备】的 USB 侧模型
 *
 * 把既有的两台单功能设备（UvcDevice：摄像头；UacDevice：麦克风）合成【一台
 * USB 设备】—— 一份设备描述符、一份配置描述符、一条 USB/IP 连接：
 *
 *   设备描述符：bDeviceClass/SubClass/Protocol = 0xEF/0x02/0x01（IAD 设备）
 *   配置描述符：
 *     IAD #1 (Video, 0x0E/0x03)  iface0 VideoControl      EP 0x83 中断 IN
 *                                iface1 VideoStreaming    EP 0x82 等时 IN
 *     IAD #2 (Audio, 0x01/0x01)  iface2 AudioControl
 *                                iface3 AudioStreaming    EP 0x81 等时 IN
 *
 * 两个子设备各自的描述符、UVC PROBE/COMMIT、UAC 音量/静音/采样率全部【原样
 * 复用】，本类只做三件事：
 *   ① 拼配置描述符（各自的那份去掉 9 字节配置头后首尾相接，重算 wTotalLength
 *      与 bNumInterfaces）；
 *   ② 接管【设备级】标准请求（描述符 / 状态 / 配置 / 地址）—— 这些答案只有
 *      "整台复合设备"才知道，子设备回答的都是它们单独那一版，不能用；
 *   ③ 把【功能级】请求按 recipient 分发下去：
 *        · recipient=接口 → 按 wIndex 的接口号（0/1 → UVC，2/3 → UAC）
 *        · recipient=端点 → 按 wIndex 的端点地址（0x81 → UAC，0x82/0x83 → UVC）
 *        · SET_INTERFACE / GET_INTERFACE：按接口号分发（UAC 侧要把绝对接口号
 *          减掉 kAudioFirstInterface 再传，因为它的判断写的是"本功能内 0/1"）。
 *
 * 端点号与接口号在两个子设备里本来就互不冲突（UVC 用 0x82/0x83、UAC 用 0x81），
 * 所以【不需要】给任何一方做端点重映射 —— 这也是选它们直接拼在一起的前提。
 */
#pragma once

#include "../Usbip/UvcDevice.h"
#include "../UsbipMic/UacDevice.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

class UsbipCompositeDevice {
public:
    /* 端点号（usbip 的 ep 字段，不含方向）。两个子设备的端点号本来就互不
     * 冲突（UVC 用 0x82/0x83、UAC 用 0x81），所以【不需要】端点重映射。 */
    static constexpr uint32_t kEpAudioIso        = 1;   /* 0x81 等时 IN */
    static constexpr uint32_t kEpVideoIso        = 2;   /* 0x82 等时 IN */
    static constexpr uint32_t kEpVideoInterrupt  = 3;   /* 0x83 中断 IN */

    /* 接口布局默认值（两个功能都开时的布局）。
     * 关掉其中一个功能后，实际布局由运行时计算的 videoFirst()/audioFirst()
     * 决定 —— 因为音频会顶上来占用 0/1，不能再用这里的常量做分发。 */
    static constexpr uint8_t kVideoControlInterface   = 0;
    static constexpr uint8_t kVideoStreamingInterface = 1;
    static constexpr uint8_t kAudioControlInterface   = 2;
    static constexpr uint8_t kAudioStreamingInterface = 3;
    static constexpr uint8_t kInterfaceCount          = 4;

    struct Config {
        std::string name = "QV USB/IP Composite Camera";
        uint16_t idVendor  = 0xBB20;
        uint16_t idProduct = 0xCD10;
        uint16_t bcdDevice = 0x0100;
        uint32_t speed = 3;                 /* USB_SPEED_HIGH */
        /* 是否声明对应功能。默认两者都开（这才是"复合设备"）；关掉一个可以
         * 把设备退化成单功能设备，用于隔离定位主机侧的问题。 */
        bool hasVideo = true;
        bool hasAudio = true;
        UvcDevice::Config uvc;
        UacDevice::Config uac;
    };

    explicit UsbipCompositeDevice(Config config = {});

    const Config& config() const { return m_config; }

    const uint8_t* deviceDescriptor() const { return m_deviceDescriptor.data(); }
    size_t deviceDescriptorLength() const { return m_deviceDescriptor.size(); }
    const uint8_t* configDescriptor() const { return m_configDescriptor.data(); }
    size_t configDescriptorLength() const { return m_configDescriptor.size(); }
    const uint8_t* stringDescriptor(uint8_t index) const;
    size_t stringDescriptorLength(uint8_t index) const;

    UvcDevice& uvc() { return m_uvc; }
    const UvcDevice& uvc() const { return m_uvc; }
    UacDevice& uac() { return m_uac; }
    const UacDevice& uac() const { return m_uac; }

    /* 实际接口布局（关掉某个功能后会变） */
    bool hasVideo() const { return m_hasVideo; }
    bool hasAudio() const { return m_hasAudio; }
    uint8_t videoFirstInterface() const { return m_videoFirst; }
    uint8_t audioFirstInterface() const { return m_audioFirst; }
    uint8_t interfaceCount() const { return m_interfaceCount; }

    /* 接口号 → 归属。返回 0=视频 1=音频 -1=不属于任何已启用功能 */
    int ownerOfInterface(uint8_t iface) const;

    /* 返回 Linux errno（0 = 成功）。inputData 仅在 OUT（主机→设备）传输时有效。 */
    int handleSetup(const uint8_t setup[8], const uint8_t* inputData,
                    size_t inputLength, uint8_t* outputData,
                    size_t outputCapacity, size_t* outputLength);

private:
    void buildDeviceDescriptor();
    void buildConfigDescriptor();
    void buildStringDescriptors();
    static void buildUtf16Descriptor(std::vector<uint8_t>& output,
                                     const std::string& text);

    Config m_config;
    UvcDevice m_uvc;
    UacDevice m_uac;

    bool     m_hasVideo = true;
    bool     m_hasAudio = true;
    uint8_t  m_videoFirst = 0;
    uint8_t  m_audioFirst = 0;
    uint8_t  m_interfaceCount = 4;

    std::vector<uint8_t> m_deviceDescriptor;
    std::vector<uint8_t> m_configDescriptor;
    std::vector<uint8_t> m_langDescriptor;
    std::vector<uint8_t> m_manufacturerDescriptor;
    std::vector<uint8_t> m_productDescriptor;
    std::vector<uint8_t> m_serialDescriptor;
};
