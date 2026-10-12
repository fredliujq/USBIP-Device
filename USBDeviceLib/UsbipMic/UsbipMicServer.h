#pragma once

#include "AudioFileSource.h"
#include "UacDevice.h"
#include "usbip_mic.h"
#include "../Usbip/NetSocket.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct usbip_iso_reply {
    uint32_t offset;
    uint32_t length;
    uint32_t actualLength;
    uint32_t status;
};

class UsbipMicServer {
public:
    UsbipMicServer();
    ~UsbipMicServer();
    UsbipMicServer(const UsbipMicServer&) = delete;
    UsbipMicServer& operator=(const UsbipMicServer&) = delete;

    int start(const USBIP_MIC_CONFIG& config);
    void stop();
    void getStats(USBIP_MIC_STATS& stats) const;

private:
    struct Connection {
        net::socket_t socket = net::kInvalidSocket;
        bool imported = false;
    };

    void acceptLoop();
    void clientLoop(Connection* connection);
    void handleSubmit(Connection* connection, const uint8_t header[48],
                      const uint8_t* outputData, size_t outputLength,
                      const uint8_t* isoDescriptors, int packetCount);
    void handleControl(Connection* connection, const uint8_t header[48],
                       const uint8_t* outputData, size_t outputLength);
    void handleIsoIn(Connection* connection, const uint8_t header[48],
                     const uint8_t* isoDescriptors, int packetCount);
    bool sendRetSubmit(Connection* connection, const uint8_t command[48],
                       int status, const uint8_t* data, int actualLength,
                       const std::vector<struct usbip_iso_reply>* isoReplies);
    bool recvFull(net::socket_t socket, void* buffer, int length);
    bool sendAll(net::socket_t socket, const void* buffer, int length);
    bool sendOperationReply(net::socket_t socket, uint16_t code,
                            const uint8_t* payload, int payloadLength);
    void fillUsbDevice(uint8_t* output) const;
    void log(const std::string& message) const;
    void applyDeviceGain(uint8_t* pcm, size_t bytes) const;

    uint16_t m_port = 3240;
    UacDevice m_device;
    AudioFileSource m_source;
    mutable std::mutex m_sourceMutex;
    std::wstring m_filePath;
    bool m_loop = true;
    USBIP_MIC_LOG_FN m_logCallback = nullptr;
    void* m_logContext = nullptr;

    std::atomic<bool> m_running{false};
    std::atomic<bool> m_stopRequested{false};
    std::atomic<bool> m_attached{false};
    std::atomic<bool> m_streaming{false};
    std::atomic<bool> m_playing{false};
    std::atomic<uint64_t> m_isoRequests{0};
    std::atomic<uint64_t> m_isoPackets{0};
    std::atomic<uint64_t> m_audioBytes{0};
    std::atomic<uint64_t> m_sourceUnderruns{0};
    std::mutex m_pacingMutex;
    std::chrono::steady_clock::time_point m_nextIsoDeadline{};
    bool m_pacingInitialized = false;

    net::socket_t m_listenSocket = net::kInvalidSocket;
    std::thread m_acceptThread;
    mutable std::mutex m_clientMutex;
    std::condition_variable m_clientCv;
    std::vector<net::socket_t> m_clients;
    int m_activeClients = 0;
};
