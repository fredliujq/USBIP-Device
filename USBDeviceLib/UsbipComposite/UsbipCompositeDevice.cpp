/* UsbipCompositeDevice.cpp —— 复合设备的描述符拼装与 SETUP 分发
 * 详见 UsbipCompositeDevice.h 头部的说明。 */
#include "UsbipCompositeDevice.h"

#include "../Usbip/UsbipProtocol.h"

#include <algorithm>
#include <cstring>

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

size_t copyReply(const uint8_t* source, size_t sourceLength, uint16_t requested,
                 uint8_t* output, size_t outputCapacity)
{
    size_t length = std::min<size_t>(sourceLength, requested);
    length = std::min(length, outputCapacity);
    if (length != 0 && output != nullptr)
        std::memcpy(output, source, length);
    return length;
}

/* 在配置描述符里按序号找第 index 个端点描述符（主机枚举端点时会来要） */
bool findEndpointDescriptor(const std::vector<uint8_t>& config, uint8_t index,
                            const uint8_t** out, size_t* outLength)
{
    size_t offset = 0;
    uint32_t seen = 0;
    while (offset + 2 <= config.size()) {
        const uint8_t length = config[offset];
        if (length == 0 || offset + length > config.size())
            break;
        if (config[offset + 1] == 0x05) {
            if (seen == index) {
                *out = config.data() + offset;
                *outLength = length;
                return true;
            }
            ++seen;
        }
        offset += length;
    }
    return false;
}

/* USB 标准请求号 */
enum : uint8_t {
    REQ_GET_STATUS        = 0x00,
    REQ_CLEAR_FEATURE     = 0x01,
    REQ_SET_FEATURE       = 0x03,
    REQ_SET_ADDRESS       = 0x05,
    REQ_GET_DESCRIPTOR    = 0x06,
    REQ_SET_DESCRIPTOR    = 0x07,
    REQ_GET_CONFIGURATION = 0x08,
    REQ_SET_CONFIGURATION = 0x09,
    REQ_GET_INTERFACE     = 0x0A,
    REQ_SET_INTERFACE     = 0x0B,
    REQ_SYNCH_FRAME       = 0x0C
};

} // namespace

UsbipCompositeDevice::UsbipCompositeDevice(Config config)
    : m_config(std::move(config))
{
    /* 接口号由"开了哪几个功能"决定，不能写死：
     *   视频 + 音频 → 视频 0/1、音频 2/3（两个 IAD）
     *   只要视频     → 视频 0/1（一个 IAD，与独立 UVC 设备一致）
     *   只要音频     → 音频 0/1（无 IAD，与独立 UAC 设备一致）
     * 关掉某一个的用途是【隔离定位】：复合设备若在某个功能上出问题（例如
     * 主机侧驱动异常），可以先只挂另一个功能确认是哪一半引起的。 */
    m_hasVideo = m_config.hasVideo;
    m_hasAudio = m_config.hasAudio;
    if (!m_hasVideo && !m_hasAudio)
        m_hasVideo = true;                 /* 至少一个，否则不是设备 */

    m_videoFirst = 0;                      /* UvcDevice 的描述符接口号写死 0/1 */
    m_audioFirst = m_hasVideo ? kAudioControlInterface : 0;
    m_interfaceCount = static_cast<uint8_t>(
        (m_hasVideo ? 2 : 0) + (m_hasAudio ? 2 : 0));

    /* 音频只有在"前面还有视频"时才需要 IAD —— 单功能设备带 IAD 反而会让
     * usbccgp 多拆一层，且没有第二个可拆的功能。 */
    m_config.uac.firstInterface = m_audioFirst;
    m_config.uac.emitIad = (m_hasVideo && m_hasAudio);

    m_uvc = UvcDevice(m_config.uvc);
    m_uac = UacDevice(m_config.uac);

    buildDeviceDescriptor();
    buildConfigDescriptor();
    buildStringDescriptors();
}

void UsbipCompositeDevice::buildDeviceDescriptor()
{
    m_deviceDescriptor.clear();
    m_deviceDescriptor.push_back(0x12);   /* bLength */
    m_deviceDescriptor.push_back(0x01);   /* bDescriptorType = DEVICE */
    appendLe16(m_deviceDescriptor, 0x0200);
    /* 【IAD 设备】bDeviceClass/SubClass/Protocol = 0xEF/0x02/0x01。
     * 只有声明成这个，Windows 才会用 usbccgp.sys 按 IAD 把一个 USB 设备拆成
     * 多个子功能（视频 + 音频）；写成 0 的话只有第一个功能会被认领。
     * 单功能时不声明 —— 直接让主机按接口类（UVC / UAC）绑定，与独立设备一致。 */
    const bool multiFunction = m_hasVideo && m_hasAudio;
    m_deviceDescriptor.push_back(multiFunction ? 0xEF : 0x00);
    m_deviceDescriptor.push_back(multiFunction ? 0x02 : 0x00);
    m_deviceDescriptor.push_back(multiFunction ? 0x01 : 0x00);
    m_deviceDescriptor.push_back(0x40);   /* bMaxPacketSize0 = 64 */
    appendLe16(m_deviceDescriptor, m_config.idVendor);
    appendLe16(m_deviceDescriptor, m_config.idProduct);
    appendLe16(m_deviceDescriptor, m_config.bcdDevice);
    m_deviceDescriptor.push_back(0x01);   /* iManufacturer */
    m_deviceDescriptor.push_back(0x02);   /* iProduct */
    m_deviceDescriptor.push_back(0x03);   /* iSerialNumber */
    m_deviceDescriptor.push_back(0x01);   /* bNumConfigurations */
}

void UsbipCompositeDevice::buildConfigDescriptor()
{
    m_configDescriptor.clear();

    const uint8_t* uvcConfig = m_uvc.cfgDescriptor();
    const size_t uvcConfigLength = m_uvc.cfgDescriptorLen();
    const uint8_t* uacConfig = m_uac.configDescriptor();
    const size_t uacConfigLength = m_uac.configDescriptorLength();

    /* 配置头（9 字节）：两个子设备各自的头都不用，长度与接口数在这里重算 */
    m_configDescriptor.insert(m_configDescriptor.end(), {
        0x09, 0x02, 0x00, 0x00,
        m_interfaceCount, 0x01, 0x00, 0x80, 0xFA
    });

    /* 各自的描述符块（跳过自己的 9 字节配置头）首尾相接。
     * UVC 那块自带 Video IAD；UAC 那块在 emitIad=true 时会生成 Audio IAD。 */
    const size_t kConfigHeaderLength = 9;
    if (m_hasVideo && uvcConfig != nullptr &&
        uvcConfigLength > kConfigHeaderLength)
        m_configDescriptor.insert(m_configDescriptor.end(),
                                  uvcConfig + kConfigHeaderLength,
                                  uvcConfig + uvcConfigLength);
    if (m_hasAudio && uacConfig != nullptr &&
        uacConfigLength > kConfigHeaderLength)
        m_configDescriptor.insert(m_configDescriptor.end(),
                                  uacConfig + kConfigHeaderLength,
                                  uacConfig + uacConfigLength);

    putLe16(m_configDescriptor.data() + 2,
            static_cast<uint16_t>(m_configDescriptor.size()));
}

void UsbipCompositeDevice::buildUtf16Descriptor(std::vector<uint8_t>& output,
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

void UsbipCompositeDevice::buildStringDescriptors()
{
    m_langDescriptor = {0x04, 0x03, 0x09, 0x04};
    buildUtf16Descriptor(m_manufacturerDescriptor, "QVDevice");
    buildUtf16Descriptor(m_productDescriptor, m_config.name);
    /* 序列号里带上视频/音频格式：Windows 会按"VID/PID + 序列号"缓存设备的
     * 音频格式，换一个采样率/分辨率不同的文件却用同一个序列号时，主机仍按
     * 上次缓存的格式来问，表现为"新参数不生效 / WASAPI 打不开"。 */
    buildUtf16Descriptor(m_serialDescriptor,
        "USBIPCOMP-" + std::to_string(m_config.uvc.width) + "x" +
        std::to_string(m_config.uvc.height) + "-" +
        std::to_string(m_config.uac.sampleRate) + "-" +
        std::to_string(m_config.uac.channels));
}

const uint8_t* UsbipCompositeDevice::stringDescriptor(uint8_t index) const
{
    switch (index) {
    case 0: return m_langDescriptor.data();
    case 1: return m_manufacturerDescriptor.data();
    case 2: return m_productDescriptor.data();
    case 3: return m_serialDescriptor.data();
    default: return nullptr;
    }
}

size_t UsbipCompositeDevice::stringDescriptorLength(uint8_t index) const
{
    switch (index) {
    case 0: return m_langDescriptor.size();
    case 1: return m_manufacturerDescriptor.size();
    case 2: return m_productDescriptor.size();
    case 3: return m_serialDescriptor.size();
    default: return 0;
    }
}

int UsbipCompositeDevice::ownerOfInterface(uint8_t iface) const
{
    if (m_hasVideo && (iface == m_videoFirst || iface == m_videoFirst + 1))
        return 0;
    if (m_hasAudio && (iface == m_audioFirst || iface == m_audioFirst + 1))
        return 1;
    return -1;
}

int UsbipCompositeDevice::handleSetup(const uint8_t setup[8],
                                      const uint8_t* inputData,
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
    const uint8_t recipient = static_cast<uint8_t>(bmRequestType & 0x1Fu);
    const uint8_t iface = static_cast<uint8_t>(index & 0xFFu);

    /* ---- ① 标准请求：设备级的由本类直接回答 ---- */
    if ((bmRequestType & 0x60u) == 0x00u) {
        switch (request) {
        case REQ_GET_STATUS: {
            const uint8_t status[2] = {0, 0};
            *outputLength = copyReply(status, sizeof(status), length,
                                      outputData, outputCapacity);
            return 0;
        }
        case REQ_CLEAR_FEATURE:
        case REQ_SET_FEATURE:
        case REQ_SET_ADDRESS:
        case REQ_SET_DESCRIPTOR:
        case REQ_SET_CONFIGURATION:
            return 0;
        case REQ_GET_CONFIGURATION:
            if (outputCapacity >= 1 && length >= 1) {
                outputData[0] = 1;
                *outputLength = 1;
            }
            return 0;
        case REQ_GET_DESCRIPTOR: {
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
                findEndpointDescriptor(m_configDescriptor, descriptorIndex,
                                       &descriptor, &descriptorLength);
            }
            if (descriptor == nullptr)
                return -usbip::EPIPE_LNX;
            *outputLength = copyReply(descriptor, descriptorLength, length,
                                      outputData, outputCapacity);
            return 0;
        }
        case REQ_SYNCH_FRAME:
            if (outputCapacity >= 2) {
                outputData[0] = 0;
                outputData[1] = 0;
                *outputLength = std::min<size_t>(2, length);
            }
            return 0;
        default:
            break;
        }

        /* ---- ② 标准请求里的【接口级】两条：按接口号分发给子设备 ----
         * UAC 只认"本功能内的 0/1"，故转发前把绝对接口号减掉音频基址。 */
        if (request == REQ_SET_INTERFACE || request == REQ_GET_INTERFACE) {
            const int owner = ownerOfInterface(iface);
            if (owner == 0)
                return m_uvc.handleSetup(setup, outputData, outputCapacity,
                                         outputLength);
            if (owner == 1) {
                uint8_t shifted[8];
                std::memcpy(shifted, setup, sizeof(shifted));
                shifted[4] = static_cast<uint8_t>(iface - m_audioFirst);
                return m_uac.handleSetup(shifted, inputData, inputLength,
                                         outputData, outputCapacity,
                                         outputLength);
            }
        }
        return -usbip::EPIPE_LNX;
    }

    /* ---- ③ 类请求：按 recipient 决定归属 ---- */
    if ((bmRequestType & 0x60u) == 0x20u) {
        if (recipient == 0x01) {            /* 接口 */
            const int owner = ownerOfInterface(iface);
            if (owner == 0)
                return m_uvc.handleSetup(setup, outputData, outputCapacity,
                                         outputLength);
            if (owner == 1) {
                uint8_t shifted[8];
                std::memcpy(shifted, setup, sizeof(shifted));
                shifted[4] = static_cast<uint8_t>(iface - m_audioFirst);
                return m_uac.handleSetup(shifted, inputData, inputLength,
                                         outputData, outputCapacity,
                                         outputLength);
            }
            return -usbip::EPIPE_LNX;
        }
        if (recipient == 0x02) {            /* 端点：wIndex 低字节是端点地址 */
            if (iface == 0x81 && m_hasAudio)
                return m_uac.handleSetup(setup, inputData, inputLength,
                                         outputData, outputCapacity,
                                         outputLength);
            if ((iface == 0x82 || iface == 0x83) && m_hasVideo)
                return m_uvc.handleSetup(setup, outputData, outputCapacity,
                                         outputLength);
            return -usbip::EPIPE_LNX;
        }
        if (recipient == 0x00) {            /* 设备级类请求：先问音频再问视频 */
            if (m_hasAudio) {
                const int audioStatus = m_uac.handleSetup(setup, inputData,
                                                          inputLength,
                                                          outputData,
                                                          outputCapacity,
                                                          outputLength);
                if (audioStatus == 0)
                    return 0;
                *outputLength = 0;
            }
            if (m_hasVideo)
                return m_uvc.handleSetup(setup, outputData, outputCapacity,
                                         outputLength);
            return -usbip::EPIPE_LNX;
        }
    }

    return -usbip::EPIPE_LNX;
}
