#include "UsbipMicServer.h"

#include "../Usbip/UsbipProtocol.h"

#include <algorithm>
#include <chrono>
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

UsbipMicServer::UsbipMicServer() = default;

UsbipMicServer::~UsbipMicServer()
{
    stop();
}

void UsbipMicServer::log(const std::string& message) const
{
    if (m_logCallback != nullptr)
        m_logCallback(message.c_str(), m_logContext);
}

bool UsbipMicServer::recvFull(net::socket_t socket, void* buffer, int length)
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

bool UsbipMicServer::sendAll(net::socket_t socket, const void* buffer, int length)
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

bool UsbipMicServer::sendOperationReply(net::socket_t socket, uint16_t code,
                                        const uint8_t* payload, int payloadLength)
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

void UsbipMicServer::fillUsbDevice(uint8_t* output) const
{
    std::memset(output, 0, sizeof(usbip::usb_device));
    std::snprintf(reinterpret_cast<char*>(output), 256,
                  "/sys/devices/platform/qvusbipmic/usb1/1-1");
    std::snprintf(reinterpret_cast<char*>(output) + 256, 32, "1-1");
    writeNetwork32(output + 288, 1);
    writeNetwork32(output + 292, 1);
    writeNetwork32(output + 296, m_device.config().speed);
    uint16_t value = htons(m_device.config().idVendor);
    std::memcpy(output + 300, &value, 2);
    value = htons(m_device.config().idProduct);
    std::memcpy(output + 302, &value, 2);
    value = htons(m_device.config().bcdDevice);
    std::memcpy(output + 304, &value, 2);
    output[306] = 0x00;
    output[307] = 0x00;
    output[308] = 0x00;
    output[309] = 0x01;
    output[310] = 0x01;
    output[311] = 0x02;
}

bool UsbipMicServer::sendRetSubmit(
    Connection* connection, const uint8_t command[48], int status,
    const uint8_t* data, int actualLength,
    const std::vector<usbip_iso_reply>* isoReplies)
{
    const size_t dataLength = actualLength > 0
        ? static_cast<size_t>(actualLength) : 0u;
    std::vector<uint8_t> reply(48 + dataLength, 0);
    writeNetwork32(reply.data(), usbip::RET_SUBMIT);
    std::memcpy(reply.data() + 4, command + 4, 4);
    std::memcpy(reply.data() + 8, command + 8, 4);
    std::memcpy(reply.data() + 16, command + 16, 4);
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

    return sendAll(connection->socket, reply.data(), static_cast<int>(reply.size()));
}

void UsbipMicServer::applyDeviceGain(uint8_t* pcm, size_t bytes) const
{
    const double gain = m_device.gain();
    if (gain >= 0.99999)
        return;
    int16_t* samples = reinterpret_cast<int16_t*>(pcm);
    const size_t count = bytes / sizeof(int16_t);
    for (size_t i = 0; i < count; ++i) {
        const long value = std::lround(static_cast<double>(samples[i]) * gain);
        samples[i] = static_cast<int16_t>(std::clamp<long>(
            value, std::numeric_limits<int16_t>::min(),
            std::numeric_limits<int16_t>::max()));
    }
}

void UsbipMicServer::handleControl(Connection* connection,
                                    const uint8_t header[48],
                                    const uint8_t* outputData,
                                    size_t outputLength)
{
    uint8_t response[1024] = {};
    size_t responseLength = 0;
    const uint8_t* setup = header + 40;
    const int status = m_device.handleSetup(setup, outputData, outputLength,
        response, sizeof(response), &responseLength);

    const uint8_t request = setup[1];
    const uint16_t value = static_cast<uint16_t>(setup[2] | (setup[3] << 8));
    const uint16_t index = static_cast<uint16_t>(setup[4] | (setup[5] << 8));
    if ((setup[0] & 0x60u) == 0 && request == 0x0B &&
        (index & 0xFFu) == 1) {
        const bool enabled = (value & 0xFFu) != 0;
        m_streaming.store(enabled);
        {
            std::lock_guard<std::mutex> lock(m_pacingMutex);
            m_nextIsoDeadline = std::chrono::steady_clock::now() -
                                std::chrono::milliseconds(enabled ? 80 : 0);
            m_pacingInitialized = enabled;
        }
        if (enabled) {
            std::string error;
            bool opened = false;
            m_playing.store(false);
            {
                std::lock_guard<std::mutex> lock(m_sourceMutex);
                m_source.close();
                opened = m_source.open(m_filePath, m_device.config().sampleRate,
                                       m_device.config().channels, m_loop, &error);
                if (opened) {
                    m_device.resetPacketClock();
                    m_playing.store(true);
                }
            }
            if (opened)
                log("[usbip-mic] 主机已开流，音频文件已打开并开始推流");
            else
                log("[usbip-mic] 主机已开流，但音频文件打开失败: " + error);
        } else {
            m_playing.store(false);
            {
                std::lock_guard<std::mutex> lock(m_sourceMutex);
                m_source.close();
            }
            log("[usbip-mic] 主机已停流，音频文件已关闭，设备保持挂载");
        }
    }

    sendRetSubmit(connection, header, status,
                  responseLength != 0 ? response : nullptr,
                  static_cast<int>(responseLength), nullptr);
}

void UsbipMicServer::handleIsoIn(Connection* connection,
                                  const uint8_t header[48],
                                  const uint8_t* isoDescriptors,
                                  int packetCount)
{
    if (packetCount <= 0 || packetCount > 1024) {
        sendRetSubmit(connection, header, -usbip::EPIPE_LNX, nullptr, 0, nullptr);
        return;
    }

    const int32_t transferLength = static_cast<int32_t>(readNetwork32(header + 24));
    size_t remaining = transferLength > 0
        ? static_cast<size_t>(transferLength) : 0u;
    std::vector<uint8_t> payload;
    payload.reserve(std::min<size_t>(
        remaining, static_cast<size_t>(packetCount) * m_device.maxPacketBytes()));
    std::vector<usbip_iso_reply> replies;
    replies.reserve(static_cast<size_t>(packetCount));

    for (int packetIndex = 0; packetIndex < packetCount; ++packetIndex) {
        const uint8_t* sourceDescriptor = isoDescriptors != nullptr
            ? isoDescriptors + static_cast<size_t>(packetIndex) * 16u : nullptr;
        usbip_iso_reply reply{};
        reply.offset = sourceDescriptor != nullptr
            ? readNetwork32(sourceDescriptor) : static_cast<uint32_t>(payload.size());
        reply.length = sourceDescriptor != nullptr
            ? readNetwork32(sourceDescriptor + 4) : m_device.maxPacketBytes();
        if (reply.length == 0)
            reply.length = m_device.maxPacketBytes();

        size_t bytes = 0;
        const size_t oldSize = payload.size();
        if (m_playing.load()) {
            std::lock_guard<std::mutex> lock(m_sourceMutex);
            if (m_playing.load() && m_source.isOpen()) {
                bytes = m_device.nextPacketBytes();
                bytes = std::min<size_t>(bytes, reply.length);
                bytes = std::min(bytes, remaining);
                payload.resize(oldSize + bytes, 0);
                if (bytes != 0) {
                    const size_t supplied = m_source.read(payload.data() + oldSize, bytes);
                    if (supplied < bytes) {
                        std::memset(payload.data() + oldSize + supplied, 0, bytes - supplied);
                        m_sourceUnderruns.fetch_add(1);
                    }
                }
            }
        }
        if (bytes != 0)
            applyDeviceGain(payload.data() + oldSize, bytes);
        reply.actualLength = static_cast<uint32_t>(bytes);
        reply.status = 0;
        replies.push_back(reply);
        remaining -= bytes;
    }

    std::chrono::steady_clock::time_point deadline;
    {
        std::lock_guard<std::mutex> lock(m_pacingMutex);
        const auto now = std::chrono::steady_clock::now();
        if (!m_pacingInitialized || m_nextIsoDeadline + std::chrono::milliseconds(250) < now) {
            m_nextIsoDeadline = now;
            m_pacingInitialized = true;
        }
        m_nextIsoDeadline += std::chrono::milliseconds(packetCount);
        deadline = m_nextIsoDeadline;
    }
    std::this_thread::sleep_until(deadline);

    m_isoRequests.fetch_add(1);
    m_isoPackets.fetch_add(static_cast<uint64_t>(packetCount));
    m_audioBytes.fetch_add(payload.size());
    sendRetSubmit(connection, header, 0,
                  payload.empty() ? nullptr : payload.data(),
                  static_cast<int>(payload.size()), &replies);
}

void UsbipMicServer::handleSubmit(Connection* connection,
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
    if (endpoint == 1 && direction == usbip::EP_DIR_IN) {
        handleIsoIn(connection, header, isoDescriptors, packetCount);
        return;
    }
    sendRetSubmit(connection, header, -usbip::EPIPE_LNX, nullptr, 0, nullptr);
}

void UsbipMicServer::clientLoop(Connection* connection)
{
    log("[usbip-mic] USB/IP 客户端已连接");
    uint8_t header[48] = {};

    for (;;) {
        uint8_t operation[8] = {};
        if (!recvFull(connection->socket, operation, sizeof(operation)))
            goto done;
        const uint16_t version = static_cast<uint16_t>((operation[0] << 8) | operation[1]);
        const uint16_t code = static_cast<uint16_t>((operation[2] << 8) | operation[3]);
        if (version != usbip::VERSION)
            goto done;

        if (code == usbip::OP_REQ_DEVLIST) {
            std::vector<uint8_t> payload(4 + sizeof(usbip::usb_device) +
                                         2 * sizeof(usbip::usb_interface), 0);
            writeNetwork32(payload.data(), 1);
            fillUsbDevice(payload.data() + 4);
            uint8_t* interfaces = payload.data() + 4 + sizeof(usbip::usb_device);
            interfaces[0] = 0x01; interfaces[1] = 0x01;
            interfaces[2] = 0x00; interfaces[3] = 0x00;
            interfaces[4] = 0x01; interfaces[5] = 0x02;
            interfaces[6] = 0x00; interfaces[7] = 0x00;
            if (!sendOperationReply(connection->socket, usbip::OP_REP_DEVLIST,
                                    payload.data(), static_cast<int>(payload.size())))
                goto done;
        } else if (code == usbip::OP_REQ_IMPORT) {
            char busId[usbip::BUS_ID_SIZE] = {};
            if (!recvFull(connection->socket, busId, sizeof(busId)))
                goto done;
            if (std::strcmp(busId, "1-1") != 0 && std::strcmp(busId, "1-0") != 0)
                goto done;
            uint8_t device[sizeof(usbip::usb_device)] = {};
            fillUsbDevice(device);
            if (!sendOperationReply(connection->socket, usbip::OP_REP_IMPORT,
                                    device, sizeof(device)))
                goto done;
            connection->imported = true;
            m_attached.store(true);
            log("[usbip-mic] 设备 1-1 已挂载，进入 URB 阶段");
            break;
        } else {
            goto done;
        }
    }

    for (;;) {
        if (!recvFull(connection->socket, header, 4))
            break;
        const uint32_t command = readNetwork32(header);
        if (command == usbip::CMD_SUBMIT) {
            if (!recvFull(connection->socket, header + 4, 44))
                break;
            const int32_t transferLength = static_cast<int32_t>(
                readNetwork32(header + 24));
            const uint32_t direction = readNetwork32(header + 12);
            const int32_t packetCount = static_cast<int32_t>(
                readNetwork32(header + 32));

            std::vector<uint8_t> outputData;
            if (direction != usbip::EP_DIR_IN && transferLength > 0) {
                if (transferLength > 16 * 1024 * 1024)
                    break;
                outputData.resize(static_cast<size_t>(transferLength));
                if (!recvFull(connection->socket, outputData.data(), transferLength))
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
            /* 【CMD_UNLINK 与 CMD_SUBMIT 同为 48 字节】
             * usbip 包头是 base(20) + union(cmd_submit 28 / ret_submit 20 /
             * cmd_unlink 4 / ret_unlink 4)，union 取最大成员 -> 整个头固定
             * 48 字节，客户端按 sizeof(usbip_header) 收发（见 usbip-win2 的
             * include/usbip_proto.h）。
             * 只读 4+20=24 字节会少读 24 -> 字节流错位：下一次会把后续数据
             * 当命令读，落入 unknown command 分支 break，连接被关；驱动侧收到
             * EOF 就 sched_plugout_and_delete，表现为"停播后设备被卸载"。
             * 主机停流（SET_INTERFACE alt0）时 usbaudio.sys 会取消在途等时
             * URB 并逐条发 CMD_UNLINK，所以音频路径必然踩到（摄像头路径几乎
             * 不发 UNLINK，故 UsbipServer.cpp 里同样的写法一直没暴露）。 */
            if (!recvFull(connection->socket, header + 4, 44))   // 48 = 4 + 44
                break;
            // RET_UNLINK 同样 48 字节：base(20) + status(4) + 24 字节占位
            uint8_t reply[48] = {};
            writeNetwork32(reply, usbip::RET_UNLINK);
            std::memcpy(reply + 4, header + 4, 4);   // seqnum
            std::memcpy(reply + 8, header + 8, 4);   // devid
            writeNetwork32(reply + 20, 0);           // status（base 之后第一个字段）
            if (!sendAll(connection->socket, reply, sizeof(reply)))
                break;
        } else {
            break;
        }
    }

done:
    if (connection->imported) {
        m_streaming.store(false);
        m_attached.store(false);
    }
    log("[usbip-mic] USB/IP 客户端已断开");
    net::close(connection->socket);
}

void UsbipMicServer::acceptLoop()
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
                m_clients.erase(std::remove(m_clients.begin(), m_clients.end(), client),
                                m_clients.end());
                if (--m_activeClients == 0)
                    m_clientCv.notify_all();
            }
        }).detach();
    }
}

int UsbipMicServer::start(const USBIP_MIC_CONFIG& config)
{
    if (m_running.load())
        return USBIP_MIC_E_STATE;
    if (config.filePath == nullptr || config.filePath[0] == L'\0')
        return USBIP_MIC_E_INVALID_ARGUMENT;

    UacDevice::Config deviceConfig;
    const std::string name = wideToUtf8(config.deviceName);
    if (!name.empty())
        deviceConfig.name = name;
    deviceConfig.sampleRate = config.sampleRate;
    deviceConfig.channels = static_cast<uint8_t>(config.channels);
    deviceConfig.bitsPerSample = 16;
    deviceConfig.idVendor = config.idVendor != 0 ? config.idVendor : 0xBB20;
    deviceConfig.idProduct = config.idProduct != 0 ? config.idProduct : 0xCC20;
    deviceConfig.initialVolumePercent = static_cast<int>(config.initialVolumePercent);
    m_device = UacDevice(std::move(deviceConfig));
    m_port = config.tcpPort != 0 ? config.tcpPort : 3240;
    m_logCallback = config.logCallback;
    m_logContext = config.logContext;
    m_playing.store(false);
    {
        std::lock_guard<std::mutex> lock(m_sourceMutex);
        m_source.close();
        m_filePath = config.filePath;
        m_loop = config.loop != 0;
    }

    if (!net::init()) {
        return USBIP_MIC_E_SOCKET;
    }
    m_listenSocket = socket(AF_INET, SOCK_STREAM, 0);
    if (m_listenSocket == net::kInvalidSocket) {
        net::cleanup();
        return USBIP_MIC_E_SOCKET;
    }
    int reuse = 1;
    setsockopt(m_listenSocket, SOL_SOCKET, SO_REUSEADDR,
               reinterpret_cast<const char*>(&reuse), sizeof(reuse));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(m_port);
    if (bind(m_listenSocket, reinterpret_cast<sockaddr*>(&address),
             sizeof(address)) < 0 || listen(m_listenSocket, 4) < 0) {
        log("[usbip-mic] 无法监听 TCP 端口 " + std::to_string(m_port) +
            "，错误 " + std::to_string(net::lastError()));
        net::close(m_listenSocket);
        m_listenSocket = net::kInvalidSocket;
        net::cleanup();
        return USBIP_MIC_E_SOCKET;
    }

    m_isoRequests.store(0);
    m_isoPackets.store(0);
    m_audioBytes.store(0);
    m_sourceUnderruns.store(0);
    m_attached.store(false);
    m_streaming.store(false);
    m_stopRequested.store(false);
    m_running.store(true);
    m_acceptThread = std::thread(&UsbipMicServer::acceptLoop, this);
    log("[usbip-mic] 正在监听 0.0.0.0:" + std::to_string(m_port) +
        "，设备 busid=1-1，" + std::to_string(m_device.config().sampleRate) +
        "Hz/" + std::to_string(m_device.config().channels) + "ch/16bit");
    return USBIP_MIC_OK;
}

void UsbipMicServer::stop()
{
    if (!m_running.exchange(false))
        return;
    m_playing.store(false);
    m_stopRequested.store(true);
    if (m_listenSocket != net::kInvalidSocket) {
#ifdef _WIN32
        shutdown(m_listenSocket, SD_BOTH);
#endif
        net::close(m_listenSocket);
        m_listenSocket = net::kInvalidSocket;
    }
    {
        std::lock_guard<std::mutex> lock(m_clientMutex);
        for (net::socket_t socket : m_clients) {
#ifdef _WIN32
            shutdown(socket, SD_BOTH);
#endif
            net::close(socket);
        }
    }
    if (m_acceptThread.joinable())
        m_acceptThread.join();
    {
        std::unique_lock<std::mutex> lock(m_clientMutex);
        m_clientCv.wait(lock, [this] { return m_activeClients == 0; });
        m_clients.clear();
    }
    m_streaming.store(false);
    m_attached.store(false);
    {
        std::lock_guard<std::mutex> lock(m_sourceMutex);
        m_source.close();
    }
    net::cleanup();
    log("[usbip-mic] 服务已停止");
}

void UsbipMicServer::getStats(USBIP_MIC_STATS& stats) const
{
    std::memset(&stats, 0, sizeof(stats));
    stats.structSize = sizeof(stats);
    stats.running = m_running.load() ? 1u : 0u;
    stats.attached = m_attached.load() ? 1u : 0u;
    stats.streaming = m_streaming.load() ? 1u : 0u;
    stats.playing = m_playing.load() ? 1u : 0u;
    stats.isoRequests = m_isoRequests.load();
    stats.isoPackets = m_isoPackets.load();
    stats.audioBytes = m_audioBytes.load();
    stats.sourceUnderruns = m_sourceUnderruns.load();
}
