#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

class UacDevice {
public:
    struct Config {
        std::string name = "QV USB/IP Virtual Microphone";
        uint32_t sampleRate = 48000;
        uint8_t channels = 1;
        uint8_t bitsPerSample = 16;
        uint16_t idVendor = 0xBB20;
        uint16_t idProduct = 0xCC20;
        uint16_t bcdDevice = 0x0100;
        uint32_t speed = 3;
        int initialVolumePercent = 100;
        /* 音频功能的首接口号。独立麦克风恒为 0（与既有实现逐字节一致）；
         * 复合设备里视频占了 0/1，音频从 2 起，故生成描述符时整体平移。
         * 【只影响描述符，不影响 handleSetup】SETUP 里的接口号一律是"相对
         * 本功能"的 0/1 —— 复合层在转发前已把绝对接口号减掉该基址。 */
        uint8_t firstInterface = 0;
        /* 是否在配置描述符里插入 Audio IAD（Interface Association Descriptor）。
         * 默认 false：独立麦克风是单功能设备，插入与否对 Windows 的绑定没有
         * 帮助，保持既有字节序列不动可以不影响已验证的行为。
         * 复合设备必须置 true —— 没有 IAD，usbccgp.sys 不会把音频抽成独立
         * 子设备，usbaudio.sys 也就不会来认领它。 */
        bool emitIad = false;
    };

    explicit UacDevice(Config config = {});

    const Config& config() const { return m_config; }
    const uint8_t* deviceDescriptor() const { return m_deviceDescriptor.data(); }
    size_t deviceDescriptorLength() const { return m_deviceDescriptor.size(); }
    const uint8_t* configDescriptor() const { return m_configDescriptor.data(); }
    size_t configDescriptorLength() const { return m_configDescriptor.size(); }
    const uint8_t* stringDescriptor(uint8_t index) const;
    size_t stringDescriptorLength(uint8_t index) const;

    int handleSetup(const uint8_t setup[8], const uint8_t* inputData,
                    size_t inputLength, uint8_t* outputData,
                    size_t outputCapacity, size_t* outputLength);

    uint32_t maxPacketBytes() const;
    uint32_t nextPacketBytes();
    uint32_t blockAlign() const;
    int alternateSetting() const { return m_alternateSetting; }
    int volumePercent() const;
    double gain() const;
    bool muted() const { return m_muted; }
    void resetPacketClock();

private:
    void buildDeviceDescriptor();
    void buildConfigDescriptor();
    void buildStringDescriptors();
    static void buildUtf16Descriptor(std::vector<uint8_t>& output,
                                     const std::string& text);
    int handleClassRequest(uint8_t bmRequestType, uint8_t request,
                           uint16_t value, uint16_t index, uint16_t length,
                           const uint8_t* inputData, size_t inputLength,
                           uint8_t* outputData, size_t outputCapacity,
                           size_t* outputLength);

    Config m_config;
    std::vector<uint8_t> m_deviceDescriptor;
    std::vector<uint8_t> m_configDescriptor;
    std::vector<uint8_t> m_langDescriptor;
    std::vector<uint8_t> m_manufacturerDescriptor;
    std::vector<uint8_t> m_productDescriptor;
    std::vector<uint8_t> m_serialDescriptor;
    int m_alternateSetting = 0;
    bool m_muted = false;
    int16_t m_volumeDb256 = 0;
    uint32_t m_packetPhase = 0;
};
