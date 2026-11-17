#include "UacDevice.h"

#include "../Usbip/UsbipProtocol.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

namespace {

void putLe16(uint8_t* output, uint16_t value)
{
    output[0] = static_cast<uint8_t>(value & 0xFFu);
    output[1] = static_cast<uint8_t>(value >> 8);
}

void appendLe16(std::vector<uint8_t>& output, uint16_t value)
{
    output.push_back(static_cast<uint8_t>(value & 0xFFu));
    output.push_back(static_cast<uint8_t>(value >> 8));
}

void appendSampleRate(std::vector<uint8_t>& output, uint32_t sampleRate)
{
    output.push_back(static_cast<uint8_t>(sampleRate & 0xFFu));
    output.push_back(static_cast<uint8_t>((sampleRate >> 8) & 0xFFu));
    output.push_back(static_cast<uint8_t>((sampleRate >> 16) & 0xFFu));
}

size_t copyReply(const uint8_t* source, size_t sourceLength, uint16_t requested,
                 uint8_t* output, size_t outputCapacity)
{
    size_t length = std::min<size_t>(sourceLength, requested);
    length = std::min(length, outputCapacity);
    if (length != 0)
        std::memcpy(output, source, length);
    return length;
}

} // namespace

UacDevice::UacDevice(Config config) : m_config(std::move(config))
{
    if (m_config.name.empty())
        m_config.name = "QV USB/IP Virtual Microphone";
    m_config.sampleRate = std::clamp<uint32_t>(m_config.sampleRate, 8000, 96000);
    m_config.channels = static_cast<uint8_t>(std::clamp<int>(m_config.channels, 1, 2));
    m_config.bitsPerSample = 16;
    m_config.initialVolumePercent = std::clamp(m_config.initialVolumePercent, 0, 100);
    if (m_config.initialVolumePercent == 0) {
        m_volumeDb256 = static_cast<int16_t>(-96 * 256);
        m_muted = true;
    } else {
        const double ratio = static_cast<double>(m_config.initialVolumePercent) / 100.0;
        m_volumeDb256 = static_cast<int16_t>(std::clamp(
            static_cast<int>(std::lround(20.0 * std::log10(ratio) * 256.0)),
            -96 * 256, 0));
    }

    buildDeviceDescriptor();
    buildConfigDescriptor();
    buildStringDescriptors();
}

void UacDevice::buildDeviceDescriptor()
{
    m_deviceDescriptor = {
        0x12, 0x01,
        0x00, 0x02,
        0x00, 0x00, 0x00,
        0x40,
        static_cast<uint8_t>(m_config.idVendor & 0xFFu),
        static_cast<uint8_t>(m_config.idVendor >> 8),
        static_cast<uint8_t>(m_config.idProduct & 0xFFu),
        static_cast<uint8_t>(m_config.idProduct >> 8),
        static_cast<uint8_t>(m_config.bcdDevice & 0xFFu),
        static_cast<uint8_t>(m_config.bcdDevice >> 8),
        0x01, 0x02, 0x03, 0x01
    };
}

void UacDevice::buildConfigDescriptor()
{
    auto& output = m_configDescriptor;
    output.clear();

    const uint8_t acIf = m_config.firstInterface;
    const uint8_t asIf = static_cast<uint8_t>(m_config.firstInterface + 1);

    const size_t configPosition = output.size();
    output.insert(output.end(), {
        0x09, 0x02, 0x00, 0x00,
        0x02, 0x01, 0x00, 0x80, 0x32
    });

    /* 音频 IAD（仅复合设备需要，见 Config::emitIad 的说明） */
    if (m_config.emitIad) {
        output.insert(output.end(), {
            0x08, 0x0B, acIf, 0x02, 0x01, 0x01, 0x00, 0x00
        });
    }

    output.insert(output.end(), {
        0x09, 0x04, acIf, 0x00, 0x00,
        0x01, 0x01, 0x00, 0x00
    });

    const size_t acHeaderPosition = output.size();
    output.insert(output.end(), {
        0x09, 0x24, 0x01,
        0x00, 0x01,
        0x00, 0x00,
        0x01, asIf
    });

    const uint16_t channelConfig = m_config.channels == 2 ? 0x0003 : 0x0000;
    output.insert(output.end(), {
        0x0C, 0x24, 0x02,
        0x01,
        0x01, 0x02,
        0x00,
        m_config.channels,
        static_cast<uint8_t>(channelConfig & 0xFFu),
        static_cast<uint8_t>(channelConfig >> 8),
        0x00,
        0x00
    });

    const uint8_t featureLength = static_cast<uint8_t>(7 + m_config.channels + 1);
    output.insert(output.end(), {
        featureLength, 0x24, 0x06,
        0x02,
        0x01,
        0x01,
        0x03
    });
    for (uint8_t channel = 0; channel < m_config.channels; ++channel)
        output.push_back(0x00);
    output.push_back(0x00);

    output.insert(output.end(), {
        0x09, 0x24, 0x03,
        0x03,
        0x01, 0x01,
        0x00,
        0x02,
        0x00
    });

    const uint16_t acTotalLength = static_cast<uint16_t>(
        output.size() - acHeaderPosition);
    putLe16(output.data() + acHeaderPosition + 5, acTotalLength);

    output.insert(output.end(), {
        0x09, 0x04, asIf, 0x00, 0x00,
        0x01, 0x02, 0x00, 0x00
    });
    output.insert(output.end(), {
        0x09, 0x04, asIf, 0x01, 0x01,
        0x01, 0x02, 0x00, 0x00
    });

    output.insert(output.end(), {
        0x07, 0x24, 0x01,
        0x03,
        0x01,
        0x01, 0x00
    });

    output.insert(output.end(), {
        0x0B, 0x24, 0x02,
        0x01,
        m_config.channels,
        0x02,
        0x10,
        0x01
    });
    appendSampleRate(output, m_config.sampleRate);

    const uint16_t packetBytes = static_cast<uint16_t>(maxPacketBytes());
    output.insert(output.end(), {
        0x09, 0x05, 0x81, 0x05,
        static_cast<uint8_t>(packetBytes & 0xFFu),
        static_cast<uint8_t>(packetBytes >> 8),
        0x04,
        0x00,
        0x00
    });

    output.insert(output.end(), {
        0x07, 0x25, 0x01,
        0x01,
        0x00,
        0x00, 0x00
    });

    putLe16(output.data() + configPosition + 2,
            static_cast<uint16_t>(output.size()));
}

void UacDevice::buildUtf16Descriptor(std::vector<uint8_t>& output,
                                     const std::string& text)
{
    output.clear();
    const size_t count = std::min<size_t>(text.size(), 126);
    output.push_back(static_cast<uint8_t>(count * 2 + 2));
    output.push_back(0x03);
    for (size_t i = 0; i < count; ++i) {
        output.push_back(static_cast<uint8_t>(text[i]));
        output.push_back(0x00);
    }
}

void UacDevice::buildStringDescriptors()
{
    m_langDescriptor = {0x04, 0x03, 0x09, 0x04};
    buildUtf16Descriptor(m_manufacturerDescriptor, "QVDevice");
    buildUtf16Descriptor(m_productDescriptor, m_config.name);
    buildUtf16Descriptor(m_serialDescriptor,
        "USBIPMIC-" + std::to_string(m_config.sampleRate) + "-" +
        std::to_string(m_config.channels));
}

const uint8_t* UacDevice::stringDescriptor(uint8_t index) const
{
    switch (index) {
    case 0: return m_langDescriptor.data();
    case 1: return m_manufacturerDescriptor.data();
    case 2: return m_productDescriptor.data();
    case 3: return m_serialDescriptor.data();
    default: return nullptr;
    }
}

size_t UacDevice::stringDescriptorLength(uint8_t index) const
{
    switch (index) {
    case 0: return m_langDescriptor.size();
    case 1: return m_manufacturerDescriptor.size();
    case 2: return m_productDescriptor.size();
    case 3: return m_serialDescriptor.size();
    default: return 0;
    }
}

uint32_t UacDevice::blockAlign() const
{
    return static_cast<uint32_t>(m_config.channels) * 2u;
}

uint32_t UacDevice::maxPacketBytes() const
{
    return ((m_config.sampleRate + 999u) / 1000u) * blockAlign();
}

uint32_t UacDevice::nextPacketBytes()
{
    m_packetPhase += m_config.sampleRate;
    const uint32_t frames = m_packetPhase / 1000u;
    m_packetPhase %= 1000u;
    return frames * blockAlign();
}

void UacDevice::resetPacketClock()
{
    m_packetPhase = 0;
}

int UacDevice::volumePercent() const
{
    if (m_muted)
        return 0;
    const double ratio = std::pow(10.0, static_cast<double>(m_volumeDb256) /
                                          (20.0 * 256.0));
    return std::clamp(static_cast<int>(std::lround(ratio * 100.0)), 0, 100);
}

double UacDevice::gain() const
{
    if (m_muted)
        return 0.0;
    return std::pow(10.0, static_cast<double>(m_volumeDb256) /
                            (20.0 * 256.0));
}

int UacDevice::handleSetup(const uint8_t setup[8], const uint8_t* inputData,
                           size_t inputLength, uint8_t* outputData,
                           size_t outputCapacity, size_t* outputLength)
{
    if (setup == nullptr || outputLength == nullptr)
        return -usbip::EPIPE_LNX;
    *outputLength = 0;

    const uint8_t bmRequestType = setup[0];
    const uint8_t request = setup[1];
    const uint16_t value = static_cast<uint16_t>(setup[2] | (setup[3] << 8));
    const uint16_t index = static_cast<uint16_t>(setup[4] | (setup[5] << 8));
    const uint16_t length = static_cast<uint16_t>(setup[6] | (setup[7] << 8));

    if ((bmRequestType & 0x60u) == 0x00u) {
        switch (request) {
        case 0x00: {
            const uint8_t status[2] = {0, 0};
            *outputLength = copyReply(status, sizeof(status), length,
                                      outputData, outputCapacity);
            return 0;
        }
        case 0x01:
        case 0x03:
        case 0x05:
        case 0x09:
            return 0;
        case 0x06: {
            const uint8_t descriptorType = static_cast<uint8_t>(value >> 8);
            const uint8_t descriptorIndex = static_cast<uint8_t>(value & 0xFFu);
            const uint8_t* descriptor = nullptr;
            size_t descriptorLength = 0;
            if (descriptorType == 0x01) {
                descriptor = deviceDescriptor();
                descriptorLength = deviceDescriptorLength();
            } else if (descriptorType == 0x02) {
                descriptor = configDescriptor();
                descriptorLength = configDescriptorLength();
            } else if (descriptorType == 0x03) {
                descriptor = stringDescriptor(descriptorIndex);
                descriptorLength = stringDescriptorLength(descriptorIndex);
            } else if (descriptorType == 0x05) {
                const uint8_t* cursor = m_configDescriptor.data();
                size_t offset = 0;
                int endpointNumber = 0;
                while (offset + 2 <= m_configDescriptor.size()) {
                    const uint8_t descriptorSize = cursor[offset];
                    if (descriptorSize == 0 || offset + descriptorSize > m_configDescriptor.size())
                        break;
                    if (cursor[offset + 1] == 0x05) {
                        if (endpointNumber == descriptorIndex) {
                            descriptor = cursor + offset;
                            descriptorLength = descriptorSize;
                            break;
                        }
                        ++endpointNumber;
                    }
                    offset += descriptorSize;
                }
            }
            if (descriptor == nullptr)
                return -usbip::EPIPE_LNX;
            *outputLength = copyReply(descriptor, descriptorLength, length,
                                      outputData, outputCapacity);
            return 0;
        }
        case 0x08:
            if (outputCapacity >= 1 && length >= 1) {
                outputData[0] = 1;
                *outputLength = 1;
            }
            return 0;
        case 0x0A:
            if (outputCapacity >= 1 && length >= 1) {
                outputData[0] = (index & 0xFFu) == 1
                    ? static_cast<uint8_t>(m_alternateSetting) : 0;
                *outputLength = 1;
            }
            return 0;
        case 0x0B:
            if ((index & 0xFFu) == 1) {
                m_alternateSetting = static_cast<int>(value & 0xFFu);
                if (m_alternateSetting == 0)
                    resetPacketClock();
            }
            return 0;
        default:
            return -usbip::EPIPE_LNX;
        }
    }

    if ((bmRequestType & 0x60u) == 0x20u)
        return handleClassRequest(bmRequestType, request, value, index, length,
                                  inputData, inputLength, outputData,
                                  outputCapacity, outputLength);

    return -usbip::EPIPE_LNX;
}

int UacDevice::handleClassRequest(uint8_t bmRequestType, uint8_t request,
                                  uint16_t value, uint16_t index,
                                  uint16_t length, const uint8_t* inputData,
                                  size_t inputLength, uint8_t* outputData,
                                  size_t outputCapacity, size_t* outputLength)
{
    const bool inputRequest = (bmRequestType & 0x80u) != 0;
    const uint8_t recipient = static_cast<uint8_t>(bmRequestType & 0x1Fu);
    const uint8_t selector = static_cast<uint8_t>(value >> 8);
    const uint8_t entity = static_cast<uint8_t>(index >> 8);
    const uint8_t target = static_cast<uint8_t>(index & 0xFFu);

    if (recipient == 0x01 && target == 0 && entity == 2) {
        if (selector == 1) {
            if (request == 0x01 && !inputRequest) {
                if (inputData != nullptr && inputLength >= 1)
                    m_muted = inputData[0] != 0;
                return 0;
            }
            if (!inputRequest)
                return -usbip::EPIPE_LNX;
            uint8_t reply = 0;
            if (request == 0x81)
                reply = m_muted ? 1 : 0;
            else if (request != 0x82 && request != 0x83 &&
                     request != 0x84 && request != 0x87)
                return -usbip::EPIPE_LNX;
            *outputLength = copyReply(&reply, 1, length, outputData, outputCapacity);
            return 0;
        }
        if (selector == 2) {
            if (request == 0x01 && !inputRequest) {
                if (inputData != nullptr && inputLength >= 2) {
                    int16_t valueDb = static_cast<int16_t>(
                        inputData[0] | (static_cast<uint16_t>(inputData[1]) << 8));
                    m_volumeDb256 = static_cast<int16_t>(std::clamp<int>(valueDb,
                                                                         -96 * 256, 0));
                }
                return 0;
            }
            if (!inputRequest)
                return -usbip::EPIPE_LNX;
            int16_t reply = 0;
            switch (request) {
            case 0x81: case 0x87: reply = m_volumeDb256; break;
            case 0x82: reply = static_cast<int16_t>(-96 * 256); break;
            case 0x83: reply = 0; break;
            case 0x84: reply = 256; break;
            default: return -usbip::EPIPE_LNX;
            }
            uint8_t bytes[2] = {
                static_cast<uint8_t>(reply & 0xFF),
                static_cast<uint8_t>((static_cast<uint16_t>(reply) >> 8) & 0xFF)
            };
            *outputLength = copyReply(bytes, sizeof(bytes), length,
                                      outputData, outputCapacity);
            return 0;
        }
    }

    if (recipient == 0x02 && target == 0x81 && selector == 1) {
        if (request == 0x01 && !inputRequest)
            return 0;
        if (!inputRequest)
            return -usbip::EPIPE_LNX;
        if (request != 0x81 && request != 0x82 && request != 0x83 &&
            request != 0x84 && request != 0x87)
            return -usbip::EPIPE_LNX;
        const uint32_t rate = request == 0x84 ? 0u : m_config.sampleRate;
        uint8_t bytes[3] = {
            static_cast<uint8_t>(rate & 0xFFu),
            static_cast<uint8_t>((rate >> 8) & 0xFFu),
            static_cast<uint8_t>((rate >> 16) & 0xFFu)
        };
        *outputLength = copyReply(bytes, sizeof(bytes), length,
                                  outputData, outputCapacity);
        return 0;
    }

    return -usbip::EPIPE_LNX;
}
