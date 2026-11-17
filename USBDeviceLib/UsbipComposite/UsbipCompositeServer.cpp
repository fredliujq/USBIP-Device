/* UsbipCompositeServer.cpp —— 复合设备的 USB/IP 协议、等时分发与供数泵
 * 详见 UsbipCompositeServer.h 头部的说明。 */
#include "UsbipCompositeServer.h"

#include "../Usbip/UsbipProtocol.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>

#ifdef _WIN32
#include <mstcpip.h>
#endif

namespace {

uint32_t readNetwork32(const uint8_t* input)
{
    uint32_t value = 0;
    std::memcpy(&value, input, sizeof(value));
    return ntohl(value);
}

void writeNetwork32(uint8_t* output, uint32_t value)
{
    value = htonl(value);
    std::memcpy(output, &value, sizeof(value));
}

std::string wideToUtf8(const wchar_t* input)
{
    if (input == nullptr || input[0] == L'\0')
        return {};
#ifdef _WIN32
    const int count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
        input, -1, nullptr, 0, nullptr, nullptr);
    if (count <= 1)
        return {};
    std::string output(static_cast<size_t>(count), '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, input, -1,
                        output.data(), count, nullptr, nullptr);
    output.pop_back();
    return output;
#else
    return {};
#endif
}

} // namespace

/* ---------------- 生命周期 ---------------- */

UsbipCompositeServer::UsbipCompositeServer() = default;

UsbipCompositeServer::~UsbipCompositeServer()
{
    stop();
}

void UsbipCompositeServer::log(const std::string& message) const
{
    if (m_logCallback != nullptr)
        m_logCallback(message.c_str(), m_logContext);
}

bool UsbipCompositeServer::recvFull(net::socket_t socket, void* buffer, int length)
{
    char* cursor = static_cast<char*>(buffer);
    while (length > 0) {
        const int received = recv(socket, cursor, length, 0);
        if (received <= 0)
            return false;
        cursor += received;
        length -= received;
    }
    return true;
}

bool UsbipCompositeServer::sendAll(net::socket_t socket, const void* buffer, int length)
{
    const char* cursor = static_cast<const char*>(buffer);
    while (length > 0) {
        const int sent = send(socket, cursor, length, 0);
        if (sent <= 0)
            return false;
        cursor += sent;
        length -= sent;
    }
    return true;
}

bool UsbipCompositeServer::sendOperationReply(net::socket_t socket, uint16_t code,
                                              const uint8_t* payload,
                                              int payloadLength)
{
    std::vector<uint8_t> reply(static_cast<size_t>(8 + payloadLength), 0);
    reply[0] = static_cast<uint8_t>(usbip::VERSION >> 8);
    reply[1] = static_cast<uint8_t>(usbip::VERSION & 0xFFu);
    reply[2] = static_cast<uint8_t>(code >> 8);
    reply[3] = static_cast<uint8_t>(code & 0xFFu);
    writeNetwork32(reply.data() + 4, 0);
    if (payload != nullptr && payloadLength > 0)
        std::memcpy(reply.data() + 8, payload, static_cast<size_t>(payloadLength));
    return sendAll(socket, reply.data(), static_cast<int>(reply.size()));
}

void UsbipCompositeServer::fillUsbDevice(uint8_t* output) const
{
    std::memset(output, 0, sizeof(usbip::usb_device));
    const std::string busPath =
        "/sys/devices/platform/qvusbipcomp/usb1/" + m_busid;
    std::snprintf(reinterpret_cast<char*>(output), 256, "%s", busPath.c_str());
    std::snprintf(reinterpret_cast<char*>(output) + 256, 32, "%s", m_busid.c_str());
    writeNetwork32(output + 288, 1);            /* busnum */
    writeNetwork32(output + 292, m_devnum);     /* devnum */
    writeNetwork32(output + 296, m_device.config().speed);
    const UsbipCompositeDevice::Config& cfg = m_device.config();
    uint16_t value = htons(cfg.idVendor);
    std::memcpy(output + 300, &value, 2);
    value = htons(cfg.idProduct);
    std::memcpy(output + 302, &value, 2);
    value = htons(cfg.bcdDevice);
    std::memcpy(output + 304, &value, 2);
    /* 【IAD 设备】只有"视频 + 音频"两个功能都开时才是 0xEF/0x02/0x01；
     * 单功能时设备类由 UsbipCompositeDevice 写成 0 —— 这里必须照抄它生成的
     * 设备描述符，否则 usbip 报给主机的与 GET_DESCRIPTOR 拿到的不一致。 */
    output[306] = m_device.deviceDescriptor()[4];
    output[307] = m_device.deviceDescriptor()[5];
    output[308] = m_device.deviceDescriptor()[6];
    output[309] = 0x01;   /* bConfigurationValue */
    output[310] = 0x01;   /* bNumConfigurations */
    output[311] = m_device.interfaceCount();
}

bool UsbipCompositeServer::sendRetSubmit(
    Connection* connection, const uint8_t command[48], int status,
    const uint8_t* data, int actualLength,
    const std::vector<usbip_iso_reply>* isoReplies,
    std::chrono::steady_clock::time_point due)
{
    const size_t dataLength = actualLength > 0
        ? static_cast<size_t>(actualLength) : 0u;
    std::vector<uint8_t> reply(48 + dataLength, 0);
    writeNetwork32(reply.data(), usbip::RET_SUBMIT);
    std::memcpy(reply.data() + 4, command + 4, 4);    /* seqnum */
    std::memcpy(reply.data() + 8, command + 8, 4);    /* devid */
    std::memcpy(reply.data() + 16, command + 16, 4);  /* ep */
    writeNetwork32(reply.data() + 20, static_cast<uint32_t>(status));
    writeNetwork32(reply.data() + 24, static_cast<uint32_t>(actualLength));

    if (dataLength != 0 && data != nullptr)
        std::memcpy(reply.data() + 48, data, dataLength);

    if (isoReplies != nullptr) {
        writeNetwork32(reply.data() + 32,
                       static_cast<uint32_t>(isoReplies->size()));
        const size_t descriptorOffset = reply.size();
        reply.resize(descriptorOffset + isoReplies->size() * 16u, 0);
        for (size_t i = 0; i < isoReplies->size(); ++i) {
            uint8_t* descriptor = reply.data() + descriptorOffset + i * 16u;
            writeNetwork32(descriptor, (*isoReplies)[i].offset);
            writeNetwork32(descriptor + 4, (*isoReplies)[i].length);
            writeNetwork32(descriptor + 8, (*isoReplies)[i].actualLength);
            writeNetwork32(descriptor + 12, (*isoReplies)[i].status);
        }
    }

    return sendOrDeferReply(connection->socket, std::move(reply), due);
}

/* due <= now 就直接发；否则交给 replyLoop 按时发（只有音频等时会 defer）。 */
bool UsbipCompositeServer::sendOrDeferReply(
    net::socket_t socket, std::vector<uint8_t>&& bytes,
    std::chrono::steady_clock::time_point due)
{
    const auto now = std::chrono::steady_clock::now();
    if (due <= now)
        return sendAll(socket, bytes.data(), static_cast<int>(bytes.size()));

    {
        std::lock_guard<std::mutex> lock(m_replyMutex);
        if (m_replyStop.load()) {
            /* 服务正在停：丢掉这一条，别把未发完的回包留给已关闭的 socket */
            return false;
        }
        m_replies.push_back(PendingReply{socket, std::move(bytes), due});
    }
    m_replyCv.notify_one();
    return true;
}

void UsbipCompositeServer::replyLoop()
{
    for (;;) {
        PendingReply reply;
        {
            std::unique_lock<std::mutex> lock(m_replyMutex);
            m_replyCv.wait(lock, [this] {
                return !m_replies.empty() || m_replyStop.load();
            });
            if (m_replies.empty())
                return;                 /* 只有 m_replyStop 才会走到这里 */
            reply = std::move(m_replies.front());
            m_replies.pop_front();
        }
        std::this_thread::sleep_until(reply.due);
        sendAll(reply.socket, reply.bytes.data(),
                static_cast<int>(reply.bytes.size()));
    }
}

/* ---------------- 音频包节拍 ---------------- */

uint32_t UsbipCompositeServer::nextAudioPacketBytes()
{
    const uint32_t blockAlign = m_device.uac().blockAlign();
    m_packetPhase += m_sampleRate;
    const uint32_t frames = m_packetPhase / 1000u;
    m_packetPhase %= 1000u;
    return frames * blockAlign;
}

void UsbipCompositeServer::resetAudioPacketClock()
{
    m_packetPhase = 0;
    m_device.uac().resetPacketClock();
}

/* 音频等时节拍：起拍 / 复位，preload=true 时先预送 80ms */
void UsbipCompositeServer::resetAudioPacing(bool preload)
{
    std::lock_guard<std::mutex> lock(m_pacingMutex);
    m_nextIsoDeadline = std::chrono::steady_clock::now() -
                        std::chrono::milliseconds(preload ? 80 : 0);
    m_pacingInitialized = preload;
}

/* 音频等时节拍：算出"这一 URB 应该在什么时候回包"，由 replyLoop 按时发。
 * 【不在这里 sleep】在 USB/IP 客户端线程里 sleep 会把同一连接上视频的等时
 * URB 一起堵住（一帧要多个连续包，被拖十几毫秒 usbvideo 就判帧超时 → 画面
 * 不连续、绿屏）。 */
std::chrono::steady_clock::time_point UsbipCompositeServer::paceAudioIso(
    int packetCount)
{
    std::lock_guard<std::mutex> lock(m_pacingMutex);
    const auto now = std::chrono::steady_clock::now();
    /* 落后超过 250ms（挂起 / 首帧 / 长时间没有 URB）就重新起拍，
     * 否则会一直追赶一个永远追不上的过去时刻。 */
    if (!m_pacingInitialized ||
        m_nextIsoDeadline + std::chrono::milliseconds(250) < now) {
        m_nextIsoDeadline = now;
        m_pacingInitialized = true;
    }
    m_nextIsoDeadline += std::chrono::milliseconds(packetCount);
    return m_nextIsoDeadline;
}

/* ---------------- 开 / 关流 ----------------
 * 【只置标志】—— 开播 / 停播是重量级操作（StopPlay 要 join 解码线程），
 * 由 videoPumpLoop 在自己的线程里做。这里若直接做，USB/IP 客户端线程会被
 * 卡住几百毫秒到数秒，主机的控制传输超时后 VHCI 驱动会重置设备。 */

void UsbipCompositeServer::applyStreamingState(bool videoStreaming,
                                               bool audioStreaming)
{
    const bool wasVideo = m_videoStreaming.exchange(videoStreaming);
    const bool wasAudio = m_audioStreaming.exchange(audioStreaming);

    if (audioStreaming && !wasAudio) {
        /* 音频开流：重新起拍。preload=true 让开头几包快速送出约 80ms，
         * 给主机与 Windows 音频引擎一点建缓冲的时间（与麦克风库同做法）。 */
        resetAudioPacketClock();
        resetAudioPacing(true);
    }
    if (videoStreaming != wasVideo)
        log(std::string("[usbip-comp] 视频流 ") +
            (videoStreaming ? "已开启" : "已停止"));
    if (audioStreaming != wasAudio)
        log(std::string("[usbip-comp] 音频流 ") +
            (audioStreaming ? "已开启" : "已停止"));
}

/* ---------------- 控制传输 ---------------- */

void UsbipCompositeServer::handleControl(Connection* connection,
                                         const uint8_t header[48],
                                         const uint8_t* outputData,
                                         size_t outputLength)
{
    uint8_t response[2048] = {};
    size_t responseLength = 0;
    const uint8_t* setup = header + 40;
    const int status = m_device.handleSetup(setup, outputData, outputLength,
                                            response, sizeof(response),
                                            &responseLength);

    /* 从 USB/IP 的控制请求里认出主机的开/关流（本地路径下这一步是 Camera 库
     * 的状态回调；这里没有本地摄像头，只能从 SETUP 包自己判）。
     * 判据与 UsbipServer（摄像头）/ UsbipMicServer（麦克风）两处保持一致：
     *   视频开：类请求 SET_CUR(VS_COMMIT_CONTROL)，wValue>>8==0x02，接口 1
     *   视频停：标准 SET_INTERFACE(iface1, alt0)
     *   音频开：标准 SET_INTERFACE(iface3, alt1)
     *   音频停：标准 SET_INTERFACE(iface3, alt0)
     */
    const uint8_t bmRequestType = setup[0];
    const uint8_t request = setup[1];
    const uint16_t value = static_cast<uint16_t>(setup[2] | (setup[3] << 8));
    const uint16_t index = static_cast<uint16_t>(setup[4] | (setup[5] << 8));
    const uint8_t iface = static_cast<uint8_t>(index & 0xFFu);

    /* 接口号不能写死：关掉视频后音频会顶到 0/1，见 ownerOfInterface()。 */
    if ((bmRequestType & 0x60u) == 0x20u && request == 0x01 &&
        (value >> 8) == 0x02 && m_device.hasVideo() &&
        iface == static_cast<uint8_t>(m_device.videoFirstInterface() + 1)) {
        applyStreamingState(true, m_audioStreaming.load());
    } else if ((bmRequestType & 0x60u) == 0x00u && request == 0x0B) {
        const int owner = m_device.ownerOfInterface(iface);
        if (owner == 0 && iface == static_cast<uint8_t>(
                               m_device.videoFirstInterface() + 1)) {
            applyStreamingState((value & 0xFFu) != 0, m_audioStreaming.load());
        } else if (owner == 1 && iface == static_cast<uint8_t>(
                                     m_device.audioFirstInterface() + 1)) {
            applyStreamingState(m_videoStreaming.load(), (value & 0xFFu) != 0);
        }
    }

    sendRetSubmit(connection, header, status,
                  responseLength != 0 ? response : nullptr,
                  static_cast<int>(responseLength), nullptr, std::chrono::steady_clock::now());
}

/* ---------------- 视频等时 IN（UVC） ---------------- */

void UsbipCompositeServer::pushVideoFrame(const uint8_t* data, size_t length)
{
    std::lock_guard<std::mutex> lock(m_frameMutex);
    if (m_frames.size() >= kFrameQueueCapacity)
        m_frames.pop_front();          /* 主机不取就丢最旧，泵线程绝不阻塞 */
    m_frames.emplace_back(data, data + length);
}

void UsbipCompositeServer::handleVideoIsoIn(Connection* connection,
                                            const uint8_t header[48],
                                            const uint8_t* isoDescriptors,
                                            int packetCount)
{
    if (packetCount <= 0)
        packetCount = 1;
    if (packetCount > 1024) {
        sendRetSubmit(connection, header, -usbip::EPIPE_LNX, nullptr, 0, nullptr, std::chrono::steady_clock::now());
        return;
    }

    const int32_t transferLength =
        static_cast<int32_t>(readNetwork32(header + 24));
    size_t want = static_cast<size_t>(packetCount) * kIsoPacketSize;
    if (transferLength > 0 && static_cast<size_t>(transferLength) < want)
        want = static_cast<size_t>(transferLength);

    /* 逐包组装 UVC 负载（UVC 1.5：EOH=0x80 | FID，帧末 |= EOF=0x02）。
     * 一帧可以横跨多个 URB —— usbvideo.sys 按 FID 汇聚、按 EOF 收尾。 */
    std::vector<uint8_t> payload;
    payload.reserve(want);
    {
        std::lock_guard<std::mutex> lock(m_frameMutex);
        for (int i = 0; i < packetCount && payload.size() < want; ++i) {
            const size_t headerLength = 2;
            const size_t maxData = kIsoPacketSize - headerLength;

            if (!m_frameActive) {
                if (m_frames.empty())
                    break;
                m_currentFrame = std::move(m_frames.front());
                m_frames.pop_front();
                m_framePosition = 0;
                m_frameActive = true;
            }

            const uint8_t info = static_cast<uint8_t>(0x80 |
                (m_frameId ? 0x01 : 0x00));
            const size_t available = m_currentFrame.size() - m_framePosition;
            const size_t dataLength = std::min(available, maxData);
            const bool frameLast = (dataLength == available);

            const uint8_t hdr[2] = {
                static_cast<uint8_t>(headerLength),
                static_cast<uint8_t>(info | (frameLast ? 0x02 : 0x00))
            };
            payload.insert(payload.end(), hdr, hdr + headerLength);
            payload.insert(payload.end(),
                           m_currentFrame.begin() +
                               static_cast<ptrdiff_t>(m_framePosition),
                           m_currentFrame.begin() +
                               static_cast<ptrdiff_t>(m_framePosition +
                                                     dataLength));
            m_framePosition += dataLength;
            if (frameLast) {
                m_frameActive = false;
                m_frameId = !m_frameId;
                m_videoFrames.fetch_add(1);
            }
        }
    }

    std::vector<usbip_iso_reply> replies;
    replies.reserve(static_cast<size_t>(packetCount));
    size_t offset = 0;
    for (int i = 0; i < packetCount; ++i) {
        usbip_iso_reply reply{};
        /* usbip-win2 的 validate() 要求回包的 offset 【等于】它发来的
         * IsoPacket Offset —— 它只是拿这个字段做校验，数据本身是顺序读的。
         * 所以必须回显客户端给的 offset（没有就退回累计偏移）。 */
        if (isoDescriptors != nullptr) {
            const uint8_t* source = isoDescriptors + static_cast<size_t>(i) * 16u;
            reply.offset = readNetwork32(source);
            reply.length = readNetwork32(source + 4);
            if (reply.length == 0)
                reply.length = kIsoPacketSize;
        } else {
            reply.offset = static_cast<uint32_t>(offset);
            reply.length = kIsoPacketSize;
        }
        size_t chunk = 0;
        if (offset < payload.size())
            chunk = std::min<size_t>(kIsoPacketSize, payload.size() - offset);
        if (chunk > reply.length)
            chunk = reply.length;
        reply.actualLength = static_cast<uint32_t>(chunk);
        reply.status = 0;
        replies.push_back(reply);
        offset += chunk;
    }

    m_isoRequests.fetch_add(1);
    m_videoBytes.fetch_add(payload.size());
    sendRetSubmit(connection, header, 0,
                  payload.empty() ? nullptr : payload.data(),
                  static_cast<int>(payload.size()), &replies, std::chrono::steady_clock::now());
}

/* ---------------- 音频等时 IN（UAC） ---------------- */

void UsbipCompositeServer::handleAudioIsoIn(Connection* connection,
                                            const uint8_t header[48],
                                            const uint8_t* isoDescriptors,
                                            int packetCount)
{
    if (packetCount <= 0 || packetCount > 1024) {
        sendRetSubmit(connection, header, -usbip::EPIPE_LNX, nullptr, 0, nullptr, std::chrono::steady_clock::now());
        return;
    }

    /* 【实时节拍】算出这一 URB 应该在 packetCount 毫秒之后才回包。
     * 不加这一句，主机（VHCI 虚拟总线）会以"服务端回包的速度"不停提交 URB，
     * 几秒内就把整段音频拉完，之后长时间无数据 → 声音一卡一卡，且 usbaudio
     * 会因持续供不上而反复重置音频流。
     * 这里【不】自己 sleep：sleep 在客户端线程里会连视频的等时 URB 一起堵住
     * （usbvideo 组装一帧要多个连续包，被拖十几毫秒就判帧超时 → 画面不连续、
     * 绿屏）。due 时刻交给 replyLoop 去等、去发，本线程立刻回去读下一个 URB。 */
    const auto due = paceAudioIso(packetCount);

    const int32_t transferLength =
        static_cast<int32_t>(readNetwork32(header + 24));
    size_t remaining = transferLength > 0
        ? static_cast<size_t>(transferLength) : 0u;

    std::vector<uint8_t> payload;
    payload.reserve(static_cast<size_t>(packetCount) *
                    m_device.uac().maxPacketBytes());
    std::vector<usbip_iso_reply> replies;
    replies.reserve(static_cast<size_t>(packetCount));

    for (int packetIndex = 0; packetIndex < packetCount; ++packetIndex) {
        const uint8_t* source = isoDescriptors != nullptr
            ? isoDescriptors + static_cast<size_t>(packetIndex) * 16u : nullptr;
        usbip_iso_reply reply{};
        reply.offset = source != nullptr
            ? readNetwork32(source)
            : static_cast<uint32_t>(payload.size());
        reply.length = source != nullptr
            ? readNetwork32(source + 4) : m_device.uac().maxPacketBytes();
        if (reply.length == 0)
            reply.length = m_device.uac().maxPacketBytes();

        /* 一包 = 1ms：字节数由相位累积给出（采样率不是 1000 的整数倍时
         * 逐包在 n 与 n+1 帧之间摆动，累计才等于采样率）。 */
        size_t bytes = nextAudioPacketBytes();
        bytes = std::min<size_t>(bytes, reply.length);
        bytes = std::min(bytes, remaining);

        /* 【拉取模型，与本地虚拟麦克风的 PCM 回调完全同构】
         * 这一包就是 1ms，直接向复合源要这么多字节；源给多少算多少，不够的
         * 补静音（复合源明确要求"不补静音冒充内容"，由调用方推进播放头）。
         * 没有中间缓冲、没有泵线程 —— 主机不来取就一次都不调源。 */
        const size_t oldSize = payload.size();
        payload.resize(oldSize + bytes, 0);
        if (bytes != 0) {
            int supplied = 0;
            if (m_source != nullptr && m_playing.load() &&
                m_audioStreaming.load())
                supplied = composite_get_audio(m_source,
                                               payload.data() + oldSize,
                                               static_cast<int>(bytes));
            if (supplied < 0)
                supplied = 0;
            if (static_cast<size_t>(supplied) < bytes) {
                std::memset(payload.data() + oldSize + supplied, 0,
                            bytes - static_cast<size_t>(supplied));
                if (m_audioStreaming.load())
                    m_audioUnderruns.fetch_add(1);
            }
        }

        /* 设备音量/静音（UAC Feature Unit）在这里生效 */
        const double gain = m_device.uac().gain();
        if (gain < 0.99999 && bytes != 0) {
            if (gain <= 0.00001) {
                std::memset(payload.data() + oldSize, 0, bytes);
            } else {
                int16_t* samples = reinterpret_cast<int16_t*>(
                    payload.data() + oldSize);
                const size_t count = bytes / sizeof(int16_t);
                for (size_t i = 0; i < count; ++i) {
                    const long v = std::lround(static_cast<double>(samples[i]) *
                                               gain);
                    samples[i] = static_cast<int16_t>(std::clamp<long>(
                        v, std::numeric_limits<int16_t>::min(),
                        std::numeric_limits<int16_t>::max()));
                }
            }
        }

        reply.actualLength = static_cast<uint32_t>(bytes);
        reply.status = 0;
        replies.push_back(reply);
        remaining -= bytes;
    }

    m_isoRequests.fetch_add(1);
    m_audioPackets.fetch_add(static_cast<uint64_t>(packetCount));
    m_audioBytes.fetch_add(payload.size());
    sendRetSubmit(connection, header, 0,
                  payload.empty() ? nullptr : payload.data(),
                  static_cast<int>(payload.size()), &replies, due);
}

/* ---------------- URB 分发 ---------------- */

void UsbipCompositeServer::handleSubmit(Connection* connection,
                                        const uint8_t header[48],
                                        const uint8_t* outputData,
                                        size_t outputLength,
                                        const uint8_t* isoDescriptors,
                                        int packetCount)
{
    const uint32_t direction = readNetwork32(header + 12);
    const uint32_t endpoint = readNetwork32(header + 16);

    if (endpoint == 0) {
        handleControl(connection, header, outputData, outputLength);
        return;
    }
    if (direction == usbip::EP_DIR_IN) {
        if (endpoint == UsbipCompositeDevice::kEpAudioIso &&
            m_device.hasAudio()) {
            handleAudioIsoIn(connection, header, isoDescriptors, packetCount);
            return;
        }
        if (endpoint == UsbipCompositeDevice::kEpVideoIso &&
            m_device.hasVideo()) {
            handleVideoIsoIn(connection, header, isoDescriptors, packetCount);
            return;
        }
        /* VC 的中断端点（0x83）：UVC 没有要上报的状态，回一个空包即可 */
        if (endpoint == UsbipCompositeDevice::kEpVideoInterrupt &&
            m_device.hasVideo()) {
            sendRetSubmit(connection, header, 0, nullptr, 0, nullptr, std::chrono::steady_clock::now());
            return;
        }
    }
    sendRetSubmit(connection, header, -usbip::EPIPE_LNX, nullptr, 0, nullptr, std::chrono::steady_clock::now());
}

/* ---------------- 连接循环 ---------------- */

void UsbipCompositeServer::clientLoop(Connection* connection)
{
    log("[usbip-comp] USB/IP 客户端已连接");

    for (;;) {
        uint8_t operation[8] = {};
        if (!recvFull(connection->socket, operation, sizeof(operation)))
            goto done;
        const uint16_t version =
            static_cast<uint16_t>((operation[0] << 8) | operation[1]);
        const uint16_t code =
            static_cast<uint16_t>((operation[2] << 8) | operation[3]);
        if (version != usbip::VERSION)
            goto done;

        if (code == usbip::OP_REQ_DEVLIST) {
            const uint8_t interfaceCount = m_device.interfaceCount();
            std::vector<uint8_t> payload(4 + sizeof(usbip::usb_device) +
                                         interfaceCount *
                                             sizeof(usbip::usb_interface), 0);
            writeNetwork32(payload.data(), 1);
            fillUsbDevice(payload.data() + 4);
            uint8_t* interfaces = payload.data() + 4 + sizeof(usbip::usb_device);
            /* VC / VS（若启用）→ AC / AS（若启用），顺序与配置描述符里的接口号一致 */
            uint8_t slot = 0;
            if (m_device.hasVideo()) {
                interfaces[slot * 4 + 0] = 0x0E;   /* VideoControl */
                interfaces[slot * 4 + 1] = 0x01;
                ++slot;
                interfaces[slot * 4 + 0] = 0x0E;   /* VideoStreaming */
                interfaces[slot * 4 + 1] = 0x02;
                ++slot;
            }
            if (m_device.hasAudio()) {
                interfaces[slot * 4 + 0] = 0x01;   /* AudioControl */
                interfaces[slot * 4 + 1] = 0x01;
                ++slot;
                interfaces[slot * 4 + 0] = 0x01;   /* AudioStreaming */
                interfaces[slot * 4 + 1] = 0x02;
                ++slot;
            }
            if (!sendOperationReply(connection->socket, usbip::OP_REP_DEVLIST,
                                    payload.data(),
                                    static_cast<int>(payload.size())))
                goto done;
        } else if (code == usbip::OP_REQ_IMPORT) {
            char busId[usbip::BUS_ID_SIZE] = {};
            if (!recvFull(connection->socket, busId, sizeof(busId)))
                goto done;
            /* 单设备兼容路径：按本机 busid 校验（共享端口模式由 Hub 路由，不会走到这）。 */
            if (std::strcmp(busId, m_busid.c_str()) != 0 &&
                std::strcmp(busId, "1-0") != 0)
                goto done;
            uint8_t device[sizeof(usbip::usb_device)] = {};
            fillUsbDevice(device);
            if (!sendOperationReply(connection->socket, usbip::OP_REP_IMPORT,
                                    device, sizeof(device)))
                goto done;
            connection->imported = true;
            m_attached.store(true);
            log("[usbip-comp] 复合设备 " + m_busid + " 已挂载，进入 URB 阶段");
            break;
        } else {
            goto done;
        }
    }

    serveUrb(connection);
    return;

done:
    log("[usbip-comp] USB/IP 客户端已断开");
    net::close(connection->socket);
}

void UsbipCompositeServer::serveUrb(Connection* connection)
{
    uint8_t header[48] = {};

    for (;;) {
        if (!recvFull(connection->socket, header, 4))
            break;
        m_lastUrbMs.store(static_cast<uint64_t>(GetTickCount64()));
        const uint32_t command = readNetwork32(header);
        if (command == usbip::CMD_SUBMIT) {
            if (!recvFull(connection->socket, header + 4, 44))
                break;
            const int32_t transferLength =
                static_cast<int32_t>(readNetwork32(header + 24));
            const uint32_t direction = readNetwork32(header + 12);
            const int32_t packetCount =
                static_cast<int32_t>(readNetwork32(header + 32));

            std::vector<uint8_t> outputData;
            if (direction != usbip::EP_DIR_IN && transferLength > 0) {
                if (transferLength > 16 * 1024 * 1024)
                    break;
                outputData.resize(static_cast<size_t>(transferLength));
                if (!recvFull(connection->socket, outputData.data(),
                              transferLength))
                    break;
            }

            std::vector<uint8_t> isoDescriptors;
            if (packetCount > 0 && packetCount <= 1024) {
                isoDescriptors.resize(static_cast<size_t>(packetCount) * 16u);
                if (!recvFull(connection->socket, isoDescriptors.data(),
                              static_cast<int>(isoDescriptors.size())))
                    break;
            }
            handleSubmit(connection, header,
                         outputData.empty() ? nullptr : outputData.data(),
                         outputData.size(),
                         isoDescriptors.empty() ? nullptr : isoDescriptors.data(),
                         packetCount);
        } else if (command == usbip::CMD_UNLINK) {
            /* CMD_UNLINK 与 CMD_SUBMIT 同为 48 字节（usbip 包头 = base(20) +
             * union，union 取最大成员 28 → 整头 48）。只读 24 会字节流错位：
             * 下一次把数据当命令读 → 连接被关 → 驱动 sched_plugout_and_delete
             * → 停流后设备被卸载。主机停流（UAC alt0）时 usbaudio.sys 会逐条
             * 发 UNLINK，所以复合设备必然踩到（纯摄像头路径几乎不发）。 */
            if (!recvFull(connection->socket, header + 4, 44))
                break;
            uint8_t reply[48] = {};
            writeNetwork32(reply, usbip::RET_UNLINK);
            std::memcpy(reply + 4, header + 4, 4);   /* seqnum */
            std::memcpy(reply + 8, header + 8, 4);   /* devid */
            writeNetwork32(reply + 20, 0);           /* status */
            if (!sendAll(connection->socket, reply, sizeof(reply)))
                break;
        } else {
            break;
        }
    }

    if (connection->imported) {
        /* 【不在这里清流状态】开/关流是【设备级】的事实（主机有没有在要视频/
         * 音频），不是某一条 TCP 连接的事。多客户端时（或测试里用第二条连接
         * 跑音频压力），A 连接断开会把 B 正在用的流一起打成 false —— 之后
         * videoPumpLoop 的宽限逻辑就会把正在播放的源停掉。
         * 客户端真的走了（usbip detach）由 videoPumpLoop 的 URB 活动超时兜底：
         * 超过 5 秒没有任何 URB 就认为主机已消失，停播。 */
        m_attached.store(false);
    }
    log("[usbip-comp] USB/IP 客户端已断开");
    net::close(connection->socket);
}

/* 供共享端口 Hub 调用：连接已完成 IMPORT 握手，直接进入 URB 阶段。 */
void UsbipCompositeServer::serveImported(net::socket_t socket)
{
    Connection connection;
    connection.socket = socket;
    connection.imported = true;
    m_attached.store(true);
    log("[usbip-comp] 复合设备 " + m_busid + " 已挂载，进入 URB 阶段");
    serveUrb(&connection);
}

void UsbipCompositeServer::acceptLoop()
{
    while (!m_stopRequested.load()) {
        net::socket_t client = accept(m_listenSocket, nullptr, nullptr);
        if (client == net::kInvalidSocket) {
            if (m_stopRequested.load())
                break;
            net::sleep_ms(10);
            continue;
        }
#ifdef _WIN32
        int enabled = 1;
        setsockopt(client, IPPROTO_TCP, TCP_NODELAY,
                   reinterpret_cast<const char*>(&enabled), sizeof(enabled));
        setsockopt(client, SOL_SOCKET, SO_KEEPALIVE,
                   reinterpret_cast<const char*>(&enabled), sizeof(enabled));
        tcp_keepalive keepAlive{};
        keepAlive.onoff = 1;
        keepAlive.keepalivetime = 2000;
        keepAlive.keepaliveinterval = 1000;
        DWORD returned = 0;
        WSAIoctl(client, SIO_KEEPALIVE_VALS, &keepAlive, sizeof(keepAlive),
                 nullptr, 0, &returned, nullptr, nullptr);
#endif
        {
            std::lock_guard<std::mutex> lock(m_clientMutex);
            m_clients.push_back(client);
            ++m_activeClients;
        }
        std::thread([this, client]() {
            Connection connection;
            connection.socket = client;
            clientLoop(&connection);
            {
                std::lock_guard<std::mutex> lock(m_clientMutex);
                m_clients.erase(std::remove(m_clients.begin(), m_clients.end(),
                                            client), m_clients.end());
                if (--m_activeClients == 0)
                    m_clientCv.notify_all();
            }
        }).detach();
    }
}

/* ---------------- 供数泵 ---------------- */

void UsbipCompositeServer::videoPumpLoop()
{
    std::vector<uint8_t> buffer(static_cast<size_t>(m_width) *
                                static_cast<size_t>(m_height) * 2u + 4096u);
    const auto period = std::chrono::microseconds(
        1000000LL / (m_fps > 0 ? m_fps : 1));
    auto next = std::chrono::steady_clock::now();

    while (!m_pumpsQuit.load()) {
        /* ---- ① 开播 / 停播：本线程独占（与本地 CCompositeSink::Loop 同位置）----
         * 复合源是"主机打开设备才播"：视频与音频【任一】开流就开播，两者都关
         * 才停播。停播带 2 秒宽限 —— 音频端点抖动（alt1/alt0 快速交替）不应该
         * 立刻 StopPlay，那会连视频环一起清空，画面就停在最后一帧不动了。
         *
         * 【只在运行期做】m_pumpsQuit 已置位（stop 路径）时跳过：StopPlay 内部
         * 要 join 解码线程，若它因任何原因没能及时退出，这里就会把整个 stop()
         * 拖死（实测"停止服务时程序卡死"）。退出时的停播交给 composite_close
         * —— CCompositeSource 的析构函数里本来就调 StopPlay()，语义等价且不会
         * 阻塞在 join 上（它要析构的正是自己）。 */
        if (m_pumpsQuit.load())
            break;

        /* 主机还在不在：以"最近一次收到 URB"为准，而不是某条连接是否断开
         * （多客户端时连接断开不代表主机不用这台设备了）。usbip detach 后
         * 主机不再发任何 URB，超过 5 秒就停播。 */
        const bool hostAlive =
            (GetTickCount64() - m_lastUrbMs.load()) < kHostAliveMs;
        const bool wantPlay = (m_videoStreaming.load() ||
                               m_audioStreaming.load()) && hostAlive;
        const bool playing = m_playing.load();
        if (wantPlay && !playing) {
            m_stopPlayAt = {};
            m_playing.store(true);
            if (m_source != nullptr)
                composite_start_play(m_source);
            log("[usbip-comp] 复合源已开播（打开文件 + 起解码线程）");
        } else if (!wantPlay && playing) {
            const auto now = std::chrono::steady_clock::now();
            if (m_stopPlayAt == std::chrono::steady_clock::time_point{})
                m_stopPlayAt = now + kStopPlayGrace;
            else if (now >= m_stopPlayAt) {
                m_stopPlayAt = {};
                m_playing.store(false);
                if (m_source != nullptr)
                    composite_stop_play(m_source);
                log("[usbip-comp] 复合源已停播（关文件 + 停解码线程）");
            }
        } else if (wantPlay) {
            m_stopPlayAt = {};
        }

        /* ---- ② 取帧 ----
         * 【不推流时也必须取帧（取到就丢）】只要源在播，解码线程就在往视频环
         * 里灌帧；环满时它会 PushWait 等空位，而唤醒它的正是"有人取走一帧"。
         * 若因为主机没打开摄像头就不取，解码线程会永远堵在环满上，等到停止
         * 服务时 StopPlay() 的 thread.join() 就再也回不来 —— 程序卡死。
         * 所以这里一律取帧，只有推流中才真正 push 到等时队列。 */
        if (m_source == nullptr || !m_playing.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            next = std::chrono::steady_clock::now();
            continue;
        }

        /* 与本地 CCompositeSink::Loop 一致：出口格式由调用方填进 header，
         * 源据此决定"直出还是现场编码"（双格式时按主机选中的那一路）。 */
        COMP_VIDEO_HEADER header{};
        header.iWidth = m_width;
        header.iHeight = m_height;
        header.iFps = m_fps;
        header.eFormat = m_videoFormat;
        /* 【composite_get_video 返回的是字节数，不是成功标志】
         * 与 CCompositeSink::Loop 里 FillVideo(buf, len, hdr) 的"长度写在 len 里"
         * 不同，C 接口把长度放在返回值上；把返回值当真假、再用自己传进去的
         * cap 当长度，会把整个缓冲区（W*H*2）当成一帧推下去 —— 等时带宽瞬间
         * 被吃光，主机只能收到零星几帧。 */
        const int produced = composite_get_video(m_source, buffer.data(),
                                                 static_cast<int>(buffer.size()),
                                                 &header);
        if (produced > 0 && m_videoStreaming.load())
            pushVideoFrame(buffer.data(), static_cast<size_t>(produced));

        next += period;
        const auto now = std::chrono::steady_clock::now();
        if (now < next)
            std::this_thread::sleep_until(next);
        else
            next = now;
    }

    /* 退出路径【不】主动 StopPlay：交给 composite_close() —— CCompositeSource
     * 的析构函数里已经调了 StopPlay()，语义等价，而且不会把本线程的退出卡在
     * "join 解码线程"上（那正是之前停止服务时卡死的原因）。 */
    m_playing.store(false);
}

/* ---------------- 启动 / 停止 ---------------- */

int UsbipCompositeServer::start(const USBIP_COMP_CONFIG& config)
{
    if (m_running.load())
        return USBIP_COMP_E_STATE;

    m_width = config.width > 0 ? config.width : 640;
    m_height = config.height > 0 ? config.height : 480;
    m_fps = config.fps > 0 ? config.fps : 30;
    m_sampleRate = config.sampleRate > 0
        ? static_cast<uint32_t>(config.sampleRate) : 48000u;
    m_channels = config.channels > 0
        ? static_cast<uint32_t>(config.channels) : 2u;
    m_videoFormat = (config.videoFormat == USBIP_COMP_VF_YUY2)
        ? USBIP_COMP_VF_YUY2 : USBIP_COMP_VF_MJPEG;
    m_port = config.tcpPort != 0 ? config.tcpPort : static_cast<uint16_t>(3240);
    m_logCallback = config.logCallback;
    m_logContext = config.logContext;
    m_filePathUtf8 = wideToUtf8(config.filePath);

    UsbipCompositeDevice::Config deviceConfig;
    const std::string name = wideToUtf8(config.deviceName);
    if (!name.empty())
        deviceConfig.name = name;
    deviceConfig.idVendor = config.idVendor != 0 ? config.idVendor : 0xBB20;
    deviceConfig.idProduct = config.idProduct != 0 ? config.idProduct : 0xCD10;
    deviceConfig.hasVideo = config.disableVideo == 0;
    deviceConfig.hasAudio = config.disableAudio == 0;
    deviceConfig.uvc.name = deviceConfig.name;
    deviceConfig.uvc.width = m_width;
    deviceConfig.uvc.height = m_height;
    deviceConfig.uvc.fps = m_fps;
    deviceConfig.uvc.format = (m_videoFormat == USBIP_COMP_VF_YUY2)
        ? "yuy2" : "mjpeg";
    deviceConfig.uac.sampleRate = m_sampleRate;
    deviceConfig.uac.channels = static_cast<uint8_t>(m_channels);
    m_device = UsbipCompositeDevice(std::move(deviceConfig));

    /* ---- 复合媒体源（与本地 Composite 同一个源：一个文件、一个解码循环）---- */
    m_source = composite_open(m_filePathUtf8.empty()
                              ? nullptr : m_filePathUtf8.c_str());
    if (m_source == nullptr) {
        log("[usbip-comp] 打开媒体文件失败: " + m_filePathUtf8);
        return USBIP_COMP_E_FILE;
    }
    composite_set_video_out(m_source, m_width, m_height, m_fps, m_videoFormat);
    composite_set_audio_out(m_source, static_cast<int>(m_sampleRate),
                            static_cast<int>(m_channels));
    if (config.mjpegQuality > 0)
        composite_set_mjpeg_quality(m_source, config.mjpegQuality);
    if (composite_start(m_source) != 1) {
        log("[usbip-comp] 复合源准备失败");
        composite_close(m_source);
        m_source = nullptr;
        return USBIP_COMP_E_FILE;
    }

    resetAudioPacing(false);
    m_stopPlayAt = {};

    m_isoRequests.store(0);
    m_videoFrames.store(0);
    m_videoBytes.store(0);
    m_audioPackets.store(0);
    m_audioBytes.store(0);
    m_audioUnderruns.store(0);
    m_attached.store(false);
    m_lastUrbMs.store(0);
    m_videoStreaming.store(false);
    m_audioStreaming.store(false);
    m_playing.store(false);

    /* 先启动供数泵并置运行态：注册到 Hub 后可能立即有客户端来 IMPORT/SUBMIT，
     * 此时泵必须已经在跑，否则首批 URB 拿到的是空队列。 */
    m_pumpsQuit.store(false);
    m_videoPump = std::thread(&UsbipCompositeServer::videoPumpLoop, this);
    m_replyStop.store(false);
    m_replyThread = std::thread(&UsbipCompositeServer::replyLoop, this);
    m_stopRequested.store(false);
    m_running.store(true);

    /* 【共享端口】把这台设备注册到 Hub：同一端口可承载多台设备，各自分配 busid。
     * 第一台设备注册时由 Hub 建监听（并负责 WSA 的 init/cleanup），后续设备复用。 */
    const std::string hubError = UsbipCompositeHub::Instance().Add(this, m_port);
    if (!hubError.empty()) {
        /* 注册失败：回滚已启动的线程与运行态。 */
        m_running.store(false);
        m_pumpsQuit.store(true);
        if (m_videoPump.joinable())
            m_videoPump.join();
        {
            std::lock_guard<std::mutex> lock(m_replyMutex);
            m_replyStop.store(true);
        }
        m_replyCv.notify_one();
        if (m_replyThread.joinable())
            m_replyThread.join();
        log("[usbip-comp] " + hubError);
        composite_close(m_source);
        m_source = nullptr;
        return USBIP_COMP_E_SOCKET;
    }

    log("[usbip-comp] 正在共享端口 0.0.0.0:" + std::to_string(m_port) +
        "，设备 busid=" + m_busid + "（" + std::to_string(m_width) + "x" +
        std::to_string(m_height) + "@" + std::to_string(m_fps) + " " +
        (m_videoFormat == USBIP_COMP_VF_YUY2 ? "YUY2" : "MJPEG") + " + " +
        std::to_string(m_sampleRate) + "Hz/" + std::to_string(m_channels) +
        "ch），" + (m_device.hasVideo() ? "视频 接口 " +
        std::to_string(m_device.videoFirstInterface()) + "/" +
        std::to_string(m_device.videoFirstInterface() + 1) + " " : "") +
        (m_device.hasAudio() ? "音频 接口 " +
        std::to_string(m_device.audioFirstInterface()) + "/" +
        std::to_string(m_device.audioFirstInterface() + 1) : ""));
    return USBIP_COMP_OK;
}

void UsbipCompositeServer::stop()
{
    if (!m_running.exchange(false))
        return;

    /* 只有推流线程需要 join（音频没有独立线程，它在等时回调里被拉取）。
     * 它退出时不会调 StopPlay —— 停播交给下面的 composite_close()，因为
     * CCompositeSource 的析构函数里已经做了 StopPlay()，语义等价且不阻塞。 */
    m_pumpsQuit.store(true);
    if (m_videoPump.joinable())
        m_videoPump.join();

    /* 回包线程：先停止接收新的延迟回包，再把队列里剩下的发完（最多等它们各自
     * 的 due 时刻，音频一包也就 1ms，实际是毫秒级），最后 join。
     * 不这么做的话，已入队的音频回包会被丢在队列里，主机那边对应的 URB 永远
     * 等不到完成 → 驱动侧一直挂着。 */
    {
        std::lock_guard<std::mutex> lock(m_replyMutex);
        m_replyStop.store(true);
    }
    m_replyCv.notify_one();
    if (m_replyThread.joinable())
        m_replyThread.join();

    m_stopRequested.store(true);

    /* 从共享端口 Hub 注销：关闭本设备的客户端连接（shutdown 后 serveUrb 的
     * recv 会立即返回），并等待这些线程退出，之后本对象才可安全销毁。
     * 端口上已无设备时 Hub 会顺手关闭监听与 WSA。 */
    UsbipCompositeHub::Instance().Remove(this);

    /* 状态复位。真正的 StopPlay 已由 videoPumpLoop 在退出前兜底完成（那里才
     * 是唯一允许调用它的地方）—— 这里只把标志清干净，免得 stats 仍显示
     * "已开播"而源其实已经关了。 */
    m_videoStreaming.store(false);
    m_audioStreaming.store(false);
    m_playing.store(false);
    m_attached.store(false);

    if (m_source != nullptr) {
        composite_stop(m_source);
        composite_close(m_source);       /* 析构里会 StopPlay()，停播在这里收尾 */
        m_source = nullptr;
    }
    /* net::cleanup() 不在这里做：多台设备共享同一端口/WSA 会话，单台停止就
     * cleanup 会拆掉其他设备正在用的网络栈。WSA 生命周期由 Hub 统一管理。 */
    log("[usbip-comp] 服务已停止");
}

void UsbipCompositeServer::getStats(USBIP_COMP_STATS& stats) const
{
    std::memset(&stats, 0, sizeof(stats));
    stats.structSize = sizeof(stats);
    stats.running = m_running.load() ? 1u : 0u;
    stats.attached = m_attached.load() ? 1u : 0u;
    stats.videoStreaming = m_videoStreaming.load() ? 1u : 0u;
    stats.audioStreaming = m_audioStreaming.load() ? 1u : 0u;
    stats.playing = m_playing.load() ? 1u : 0u;
    stats.isoRequests = m_isoRequests.load();
    stats.videoFrames = m_videoFrames.load();
    stats.videoBytes = m_videoBytes.load();
    stats.audioPackets = m_audioPackets.load();
    stats.audioBytes = m_audioBytes.load();
    stats.audioUnderruns = m_audioUnderruns.load();
}

/* ==================== 共享端口 Hub 实现 ==================== */

namespace {

bool HubRecvFull(net::socket_t socket, void* buffer, int length)
{
    char* cursor = static_cast<char*>(buffer);
    while (length > 0) {
        const int received = recv(socket, cursor, length, 0);
        if (received <= 0)
            return false;
        cursor += received;
        length -= received;
    }
    return true;
}

bool HubSendAll(net::socket_t socket, const void* buffer, int length)
{
    const char* cursor = static_cast<const char*>(buffer);
    while (length > 0) {
        const int sent = send(socket, cursor, length, 0);
        if (sent <= 0)
            return false;
        cursor += sent;
        length -= sent;
    }
    return true;
}

bool HubSendOpReply(net::socket_t socket, uint16_t code,
                    const uint8_t* payload, int payloadLength)
{
    const int bodyLength = payloadLength > 0 ? payloadLength : 0;
    std::vector<uint8_t> reply(static_cast<size_t>(8 + bodyLength), 0);
    reply[0] = static_cast<uint8_t>(usbip::VERSION >> 8);
    reply[1] = static_cast<uint8_t>(usbip::VERSION & 0xFFu);
    reply[2] = static_cast<uint8_t>(code >> 8);
    reply[3] = static_cast<uint8_t>(code & 0xFFu);
    writeNetwork32(reply.data() + 4, 0);
    if (payload != nullptr && bodyLength > 0)
        std::memcpy(reply.data() + 8, payload, static_cast<size_t>(bodyLength));
    return HubSendAll(socket, reply.data(), static_cast<int>(reply.size()));
}

void HubConfigureClient(net::socket_t client)
{
#ifdef _WIN32
    int enabled = 1;
    setsockopt(client, IPPROTO_TCP, TCP_NODELAY,
               reinterpret_cast<const char*>(&enabled), sizeof(enabled));
    setsockopt(client, SOL_SOCKET, SO_KEEPALIVE,
               reinterpret_cast<const char*>(&enabled), sizeof(enabled));
    tcp_keepalive keepAlive{};
    keepAlive.onoff = 1;
    keepAlive.keepalivetime = 2000;
    keepAlive.keepaliveinterval = 1000;
    DWORD returned = 0;
    WSAIoctl(client, SIO_KEEPALIVE_VALS, &keepAlive, sizeof(keepAlive),
             nullptr, 0, &returned, nullptr, nullptr);
#else
    (void)client;
#endif
}

} // namespace

UsbipCompositeHub& UsbipCompositeHub::Instance()
{
    static UsbipCompositeHub instance;
    return instance;
}

UsbipCompositeHub::~UsbipCompositeHub()
{
    StopListener();
}

void UsbipCompositeHub::ConfigureClient(net::socket_t client)
{
    HubConfigureClient(client);
}

std::string UsbipCompositeHub::Add(UsbipCompositeServer* server, uint16_t port)
{
    if (server == nullptr)
        return "无效的设备句柄";

    std::lock_guard<std::mutex> lock(m_mx);
    if (m_listen != net::kInvalidSocket && port != m_port)
        return "端口不一致：共享端口已在 " + std::to_string(m_port) + " 上运行";

    if (m_listen == net::kInvalidSocket) {
        if (!net::init())
            return "网络初始化失败";
        const net::socket_t listener = socket(AF_INET, SOCK_STREAM, 0);
        if (listener == net::kInvalidSocket) {
            net::cleanup();
            return "创建监听套接字失败";
        }
        int reuse = 1;
        setsockopt(listener, SOL_SOCKET, SO_REUSEADDR,
                   reinterpret_cast<const char*>(&reuse), sizeof(reuse));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_ANY);
        address.sin_port = htons(port);
        if (bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) < 0
            || listen(listener, 8) < 0) {
            const int err = net::lastError();
            net::close(listener);
            net::cleanup();
            return "无法监听 TCP 端口 " + std::to_string(port) +
                   "，错误 " + std::to_string(err);
        }
        m_listen = listener;
        m_port = port;
        m_nextDevnum = 1;
        m_stop.store(false);
        m_acceptThread = std::thread(&UsbipCompositeHub::AcceptLoop, this);
    }

    const uint32_t devnum = m_nextDevnum++;
    const std::string busid = "1-" + std::to_string(devnum);
    server->assignBusid(busid, devnum);

    Slot slot;
    slot.server = server;
    slot.busid = busid;
    slot.devnum = devnum;
    m_slots.push_back(slot);
    return "";
}

void UsbipCompositeHub::Remove(UsbipCompositeServer* server)
{
    std::vector<net::socket_t> toShutdown;
    net::socket_t listenerToClose = net::kInvalidSocket;
    std::thread acceptToJoin;
    bool lastOnPort = false;
    {
        std::lock_guard<std::mutex> lock(m_mx);
        for (auto it = m_slots.begin(); it != m_slots.end(); ++it) {
            if (it->server == server) {
                m_slots.erase(it);
                break;
            }
        }
        for (const auto& entry : m_clients) {
            if (entry.server == server)
                toShutdown.push_back(entry.socket);
        }
        if (m_slots.empty() && m_listen != net::kInvalidSocket) {
            lastOnPort = true;
            listenerToClose = m_listen;
            m_listen = net::kInvalidSocket;
            m_stop.store(true);
            acceptToJoin = std::move(m_acceptThread);
        }
    }

    /* 只 shutdown 不 close：serveUrb 的 recv 会立即返回错误并自行关闭句柄。
     * 直接 close 会让另一个线程正在使用的 socket 行为未定义。 */
    for (net::socket_t s : toShutdown) {
#ifdef _WIN32
        shutdown(s, SD_BOTH);
#endif
    }
    if (listenerToClose != net::kInvalidSocket) {
#ifdef _WIN32
        shutdown(listenerToClose, SD_BOTH);
#endif
        net::close(listenerToClose);
    }
    if (acceptToJoin.joinable())
        acceptToJoin.join();

    /* 等本设备的客户端线程全部退出 —— 之后调用方才可安全销毁 server。 */
    {
        std::unique_lock<std::mutex> lock(m_mx);
        m_cv.wait_for(lock, std::chrono::seconds(5), [&] {
            for (const auto& entry : m_clients) {
                if (entry.server == server)
                    return false;
            }
            return true;
        });
    }

    if (lastOnPort) {
        m_port = 0;
        m_nextDevnum = 1;
        net::cleanup();
    }
}

void UsbipCompositeHub::StopListener()
{
    net::socket_t listener = net::kInvalidSocket;
    std::thread acceptToJoin;
    {
        std::lock_guard<std::mutex> lock(m_mx);
        listener = m_listen;
        m_listen = net::kInvalidSocket;
        m_stop.store(true);
        acceptToJoin = std::move(m_acceptThread);
    }
    if (listener != net::kInvalidSocket) {
#ifdef _WIN32
        shutdown(listener, SD_BOTH);
#endif
        net::close(listener);
    }
    if (acceptToJoin.joinable())
        acceptToJoin.join();
}

void UsbipCompositeHub::AcceptLoop()
{
    for (;;) {
        net::socket_t listener;
        {
            std::lock_guard<std::mutex> lock(m_mx);
            listener = m_listen;
        }
        if (listener == net::kInvalidSocket || m_stop.load())
            break;

        const net::socket_t client = accept(listener, nullptr, nullptr);
        if (client == net::kInvalidSocket) {
            if (m_stop.load())
                break;
            net::sleep_ms(10);
            continue;
        }
        ConfigureClient(client);

        /* 每个连接独立线程：IMPORT 后的 URB 阶段是长连接，不能阻塞 accept。 */
        std::thread([this, client]() {
            uint8_t operation[8] = {};
            if (!HubRecvFull(client, operation, sizeof(operation))) {
                net::close(client);
                return;
            }
            const uint16_t version =
                static_cast<uint16_t>((operation[0] << 8) | operation[1]);
            const uint16_t code =
                static_cast<uint16_t>((operation[2] << 8) | operation[3]);
            if (version != usbip::VERSION) {
                net::close(client);
                return;
            }
            if (code == usbip::OP_REQ_DEVLIST) {
                HandleDevlist(client);
                net::close(client);
            } else if (code == usbip::OP_REQ_IMPORT) {
                HandleImport(client);   /* 内部接管：结束后自行关闭 */
            } else {
                net::close(client);
            }
        }).detach();
    }
}

void UsbipCompositeHub::HandleDevlist(net::socket_t socket)
{
    std::vector<Slot> slots;
    {
        std::lock_guard<std::mutex> lock(m_mx);
        slots = m_slots;
    }

    size_t total = 4;
    for (const auto& slot : slots) {
        const uint8_t interfaceCount = slot.server->interfaceCount();
        total += sizeof(usbip::usb_device) +
                 static_cast<size_t>(interfaceCount) * sizeof(usbip::usb_interface);
    }

    std::vector<uint8_t> payload(total, 0);
    writeNetwork32(payload.data(), static_cast<uint32_t>(slots.size()));
    size_t offset = 4;
    for (const auto& slot : slots) {
        slot.server->fillUsbDevice(payload.data() + offset);
        offset += sizeof(usbip::usb_device);

        /* 接口描述顺序必须与配置描述符一致：VC → VS → AC → AS。 */
        uint8_t index = 0;
        const auto putInterface = [&](uint8_t cls, uint8_t sub) {
            payload[offset + static_cast<size_t>(index) * 4 + 0] = cls;
            payload[offset + static_cast<size_t>(index) * 4 + 1] = sub;
            ++index;
        };
        if (slot.server->hasVideo()) {
            putInterface(0x0E, 0x01);   /* VideoControl */
            putInterface(0x0E, 0x02);   /* VideoStreaming */
        }
        if (slot.server->hasAudio()) {
            putInterface(0x01, 0x01);   /* AudioControl */
            putInterface(0x01, 0x02);   /* AudioStreaming */
        }
        offset += static_cast<size_t>(slot.server->interfaceCount()) *
                  sizeof(usbip::usb_interface);
    }

    HubSendOpReply(socket, usbip::OP_REP_DEVLIST, payload.data(),
                   static_cast<int>(payload.size()));
}

void UsbipCompositeHub::HandleImport(net::socket_t socket)
{
    char busid[usbip::BUS_ID_SIZE] = {};
    if (!HubRecvFull(socket, busid, sizeof(busid))) {
        net::close(socket);
        return;
    }

    UsbipCompositeServer* server = nullptr;
    {
        /* 查找与登记必须在同一把锁内：Remove 也持这把锁移除 slot 并等待客户端
         * 退出，两者互斥才能保证"找到的 server 在 serveImported 期间不会被销毁"。 */
        std::lock_guard<std::mutex> lock(m_mx);
        for (const auto& slot : m_slots) {
            if (slot.busid == busid) {
                server = slot.server;
                break;
            }
        }
        if (server != nullptr)
            m_clients.push_back(ClientEntry{socket, server});
    }
    if (server == nullptr) {
        net::close(socket);
        return;
    }

    uint8_t device[sizeof(usbip::usb_device)] = {};
    server->fillUsbDevice(device);
    if (!HubSendOpReply(socket, usbip::OP_REP_IMPORT, device, sizeof(device))) {
        UnregisterClient(socket);
        net::close(socket);
        return;
    }

    server->serveImported(socket);   /* 阻塞直到断开，内部会关闭 socket */
    UnregisterClient(socket);
}

void UsbipCompositeHub::RegisterClient(net::socket_t socket, UsbipCompositeServer* server)
{
    std::lock_guard<std::mutex> lock(m_mx);
    m_clients.push_back(ClientEntry{socket, server});
}

void UsbipCompositeHub::UnregisterClient(net::socket_t socket)
{
    {
        std::lock_guard<std::mutex> lock(m_mx);
        for (auto it = m_clients.begin(); it != m_clients.end(); ++it) {
            if (it->socket == socket) {
                m_clients.erase(it);
                break;
            }
        }
    }
    m_cv.notify_all();
}
