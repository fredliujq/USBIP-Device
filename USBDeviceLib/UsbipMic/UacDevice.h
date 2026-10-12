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
