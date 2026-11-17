/* UsbipCompositeServer.h —— USB/IP 复合设备服务端
 *
 * 一台复合设备 = 一条监听端口上的【一个】USB/IP 设备（busid "1-1"）：
 * 客户端 import 之后，同一条 TCP 连接上同时跑两套等时流量 ——
 *   ep 2 (0x82) 等时 IN → 视频（UVC）
 *   ep 1 (0x81) 等时 IN → 音频（UAC）
 * 这与【本地 Composite】的"一个复合源喂两台设备"是同一件事，只是出口换成了
 * USB/IP，两台设备合并成一台（见 UsbipCompositeDevice.h）。
 *
 * 供数结构：
 *   m_videoPump 线程按 fps 取 composite_get_video → 帧队列（等时来取）；
 *   m_audioPump 线程按 1ms 取 composite_get_audio → PCM 环（等时来取）。
 *
 * 【为什么音频要经过一个环，而不是在等时回调里直接取】
 * USB/IP 的一条 TCP 连接是【串行】的：服务端必须把一个 URB 回完才能收下一个。
 * 等时回调一旦阻塞（FillAudio 内部要等主时钟），同一连接上的视频 URB 就一起被
 * 拖住 —— 视频会明显卡顿。所以把"按 1ms 节拍生产 PCM"放到独立的泵线程，等时
 * 回调只做"从环里取现成的、不够就补静音"，永不阻塞。环的水位自动跟随主机的
 * 消耗速率（消耗快 → 水位降 → 泵补；消耗慢 → 水位升 → 泵等）。
 */
#pragma once

#include "UsbipCompositeDevice.h"
#include "../SDK/Include/composite_source.h"
#include "../SDK/Include/usbip_composite.h"
#include "../Usbip/NetSocket.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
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

class UsbipCompositeServer;

class UsbipCompositeServer {
public:
    UsbipCompositeServer();
    ~UsbipCompositeServer();
    UsbipCompositeServer(const UsbipCompositeServer&) = delete;
    UsbipCompositeServer& operator=(const UsbipCompositeServer&) = delete;

    int  start(const USBIP_COMP_CONFIG& config);
    void stop();
    void getStats(USBIP_COMP_STATS& stats) const;

    /* ---- 供「共享端口 Hub」使用 ----
     * 同一个 TCP 端口可以承载多台复合设备，靠 busid 区分（1-1 / 1-2 / …）。
     * Hub 负责监听与 DEVLIST/IMPORT 握手，按 busid 找到设备后交给 serveImported
     * 继续跑 URB 阶段。 */
    const std::string& busid() const { return m_busid; }
    uint32_t devnum() const { return m_devnum; }
    void assignBusid(const std::string& busid, uint32_t devnum)
    {
        m_busid = busid;
        m_devnum = devnum;
    }
    uint16_t port() const { return m_port; }
    /* 处理一个已完成 IMPORT 的连接（URB 阶段）。阻塞直到对端断开。 */
    void serveImported(net::socket_t socket);
    /* 生成 DEVLIST/IMPORT 应答里的 usb_device（用本设备的 busid/devnum）。 */
    void fillUsbDevice(uint8_t* output) const;
    uint8_t interfaceCount() const { return m_device.interfaceCount(); }
    bool hasVideo() const { return m_device.hasVideo(); }
    bool hasAudio() const { return m_device.hasAudio(); }
    void markAttached(bool attached) { m_attached.store(attached); }
    void logLine(const std::string& message) const { log(message); }

private:
    struct Connection {
        net::socket_t socket = net::kInvalidSocket;
        bool imported = false;
    };

    void acceptLoop();
    void clientLoop(Connection* connection);
    /* URB 阶段主循环（DEVLIST/IMPORT 已完成）。serveImported 与 clientLoop 共用。 */
    void serveUrb(Connection* connection);
    void handleSubmit(Connection* connection, const uint8_t header[48],
                      const uint8_t* outputData, size_t outputLength,
                      const uint8_t* isoDescriptors, int packetCount);
    void handleControl(Connection* connection, const uint8_t header[48],
                       const uint8_t* outputData, size_t outputLength);
    void handleVideoIsoIn(Connection* connection, const uint8_t header[48],
                          const uint8_t* isoDescriptors, int packetCount);
    void handleAudioIsoIn(Connection* connection, const uint8_t header[48],
                          const uint8_t* isoDescriptors, int packetCount);
    bool sendRetSubmit(Connection* connection, const uint8_t command[48],
                       int status, const uint8_t* data, int actualLength,
                       const std::vector<usbip_iso_reply>* isoReplies,
                       std::chrono::steady_clock::time_point due);
    bool recvFull(net::socket_t socket, void* buffer, int length);
    bool sendAll(net::socket_t socket, const void* buffer, int length);
    bool sendOperationReply(net::socket_t socket, uint16_t code,
                            const uint8_t* payload, int payloadLength);
    void log(const std::string& message) const;

    /* ---- 回包：立即发 or 延迟发 ----
     * 【为什么要有延迟发】音频等时必须按 1ms/包的节拍回包（虚拟总线没有这个
     * 限速，见下面 paceAudioIso 的说明）。若在 USB/IP 客户端线程里直接 sleep
     * packetCount 毫秒，这条 TCP 连接上【视频】的等时 URB 也会一起被堵住 ——
     * usbvideo 组装一帧要若干个连续的包，中间被拖十几毫秒就会判定帧超时，
     * 表现为画面不连续、绿屏。
     * 所以音频回包只入延迟队列，由 replyLoop 线程按 due 时刻发；视频回包
     * 一律立即发。usbip-win2 按 seqnum 匹配 request（wsk_receive.cpp 的
     * dequeue_request(dev, seqnum)），乱序回包是协议允许的。 */
    struct PendingReply {
        net::socket_t socket = net::kInvalidSocket;
        std::vector<uint8_t> bytes;
        std::chrono::steady_clock::time_point due{};
    };
    void replyLoop();
    bool sendOrDeferReply(net::socket_t socket, std::vector<uint8_t>&& bytes,
                          std::chrono::steady_clock::time_point due);

    /* ---- 供数结构（与本地 Composite 一一对应，只是"写网络"而不是"写驱动"）----
     *
     *   本地：CCompositeSink 的推流线程按 fps 取 FillVideo，推给摄像头驱动
     *         （pending 满 = ERROR_BUSY 就重试）；音频由【虚拟麦克风驱动的 PCM
     *         回调】每 1ms 拉一次 composite_get_audio —— 拉取模型，取多少给多少。
     *   这里：videoPumpLoop 是同一个推流线程，按 fps 取 FillVideo 放进帧队列，
     *         等时 IN 来取（队列满丢最旧 ≈ 驱动背压）；音频【没有泵线程、没有
     *         环形缓冲】—— 等时 IN 的每一包就是 1ms，直接在回调里调
     *         composite_get_audio，与驱动的 PCM 回调完全同构。
     *
     * 【为什么音频不再预生产】早先的版本用"泵线程按 1ms 生产 + 环形缓冲"，
     * 等于在源内部的两级缓冲之上又加了一级，于是必须引入源生命周期锁、水位
     * 与等待，停止服务时泵线程与 StopPlay 互相等住 —— 实测卡死。回到拉取模型
     * 后，音频只在主机来取时才调源，没有任何额外线程，也就没有那组竞争。
     *
     * 【videoPumpLoop 同时是"源控制线程"】开播 / 停播（StartPlay / StopPlay）
     * 只在这个线程里做，与本地 CCompositeSink::Loop 按 hostOpen 边沿调
     * StartPlay/StopPlay 完全同构。理由：
     *   ① StopPlay 要 join 解码线程，可能耗时数百毫秒；若在 USB/IP 客户端线程
     *      里做，控制响应会超时（VHCI 驱动等不到 RET_SUBMIT → 设备重置）。
     *   ② StartPlay/StopPlay 与 FillVideo 必须在同一线程串行。 */
    void videoPumpLoop();
    void pushVideoFrame(const uint8_t* data, size_t length);
    /* 音频包字节数（含相位累积，处理"采样率不是 1000 整数倍"） */
    uint32_t nextAudioPacketBytes();
    void resetAudioPacketClock();

    /* 主机开/关流：【只置标志，绝不在这里做重量级操作】—— 真正的开播/停播
     * 由 videoPumpLoop 在自己的线程里执行（理由见该函数的说明）。 */
    void applyStreamingState(bool videoStreaming, bool audioStreaming);

    /* USB/IP 等时负载上限（与 UvcDevice 的 wMaxPacketSize 0x1400 一致：3 x 1024） */
    static constexpr uint32_t kIsoPacketSize = 3072;
    /* 视频帧队列容量（帧）：主机不取时丢最旧，等价于驱动 pending 满时的背压丢弃 */
    static constexpr size_t kFrameQueueCapacity = 12;

    UsbipCompositeDevice m_device;
    composite_source_t* m_source = nullptr;
    std::string m_filePathUtf8;
    uint32_t m_sampleRate = 48000;
    uint32_t m_channels = 2;
    int m_width = 640;
    int m_height = 480;
    int m_fps = 30;
    int m_videoFormat = USBIP_COMP_VF_MJPEG;
    uint16_t m_port = 3240;
    /* USB/IP 设备标识：同一端口下多台设备靠 busid 区分（由 Hub 分配）。 */
    std::string m_busid = "1-1";
    uint32_t m_devnum = 1;
    USBIP_COMP_LOG_FN m_logCallback = nullptr;
    void* m_logContext = nullptr;

    /* 视频帧队列（泵线程写、等时回调取） */
    std::mutex m_frameMutex;
    std::deque<std::vector<uint8_t>> m_frames;
    std::vector<uint8_t> m_currentFrame;
    size_t m_framePosition = 0;
    bool m_frameActive = false;
    bool m_frameId = false;

    uint32_t m_packetPhase = 0;

    /* ---- 音频等时实时节拍（网络侧特有）----
     * 本地路径下这个节拍由【驱动】提供：usbaudio/MicDevice 每 1ms 回调一次取数。
     * USB/IP 的 VHCI 是虚拟总线，没有这一层：服务端回得多快，主机就提交得多快。
     * 不限速的话主机瞬间把整段音频拉完，之后长时间无数据 → 声音一卡一卡，且
     * usbaudio.sys 会因持续供不上而反复重置音频流（"不停显示音频关闭"）。
     * 与 UsbipMicServer 同一套逻辑：每包 = 1ms，一次 URB 处理完 sleep 到
     * packetCount 毫秒之后；落后超过 250ms 就重新起拍，避免越睡越远。 */
    std::mutex m_pacingMutex;
    std::chrono::steady_clock::time_point m_nextIsoDeadline{};
    bool m_pacingInitialized = false;
    void resetAudioPacing(bool preload);
    /* 计算"这一 URB 应该什么时候回包"（不再自己 sleep） */
    std::chrono::steady_clock::time_point paceAudioIso(int packetCount);

    /* 延迟回包队列（只有音频等时用） */
    std::mutex m_replyMutex;
    std::condition_variable m_replyCv;
    std::deque<PendingReply> m_replies;
    std::thread m_replyThread;
    std::atomic<bool> m_replyStop{false};

    /* 停播宽限：只在 videoPumpLoop 线程里读写，无需加锁。
     * 目的是防抖 —— 音频端点抖动（alt1/alt0 快速交替）不应立刻触发 StopPlay，
     * 那样会把视频环一起清空，画面就停在最后一帧不动了。 */
    std::chrono::steady_clock::time_point m_stopPlayAt{};
    static constexpr auto kStopPlayGrace = std::chrono::milliseconds(2000);

    std::atomic<bool> m_running{false};
    std::atomic<bool> m_stopRequested{false};
    std::atomic<bool> m_attached{false};
    std::atomic<bool> m_videoStreaming{false};
    std::atomic<bool> m_audioStreaming{false};
    std::atomic<bool> m_playing{false};
    std::atomic<uint64_t> m_isoRequests{0};
    std::atomic<uint64_t> m_videoFrames{0};
    std::atomic<uint64_t> m_videoBytes{0};
    std::atomic<uint64_t> m_audioPackets{0};
    std::atomic<uint64_t> m_audioBytes{0};
    std::atomic<uint64_t> m_audioUnderruns{0};

    /* 唯一的源线程（推流线程，等价于 CCompositeSink 的线程）。
     * 音频不再有独立线程 —— 它在等时回调里被拉取，与驱动 PCM 回调同构。 */
    std::thread m_videoPump;
    std::atomic<bool> m_pumpsQuit{false};

    /* 最近一次收到 URB 的时刻（GetTickCount64）。用来判断"主机还在不在"：
     * usbip detach 后主机不再发任何 URB，超过 kHostAliveMs 就停播。
     * 不能改用"连接断开"来判断 —— 多客户端时一条连接断开不代表设备没人用了。 */
    std::atomic<uint64_t> m_lastUrbMs{0};
    static constexpr uint64_t kHostAliveMs = 5000;

    net::socket_t m_listenSocket = net::kInvalidSocket;
    std::thread m_acceptThread;
    mutable std::mutex m_clientMutex;
    std::condition_variable m_clientCv;
    std::vector<net::socket_t> m_clients;
    int m_activeClients = 0;
};

/* ==================== 共享端口 Hub ====================
 * 一个监听端口承载多台复合设备：DEVLIST 汇总所有设备的 busid，IMPORT 按 busid
 * 交给对应设备跑 URB 阶段。进程内单例（一个端口 = 一个 Hub 的管理范围）。
 * 第一台设备注册时建监听；最后一台注销时关监听。
 *
 * 【为什么需要它】此前每台设备各自 bind 同一端口：Windows 上 SO_REUSEADDR 允许
 * 重复 bind "成功"，但新连接只会落到其中一处，且各设备 busid 都是 1-1 ——
 * 客户端只能看到/挂上一台设备。改为单监听 + 多 busid 后，一个端口下所有设备
 * 都能被列出并分别 import。 */
class UsbipCompositeHub {
public:
    static UsbipCompositeHub& Instance();

    /* 注册一台设备到 port。成功返回空字符串；失败返回错误描述。
     * 成功时会为设备分配 busid（"1-N"）并写回 server->assignBusid。 */
    std::string Add(UsbipCompositeServer* server, uint16_t port);
    /* 注销设备：关闭它的客户端连接并移出列表；若端口已无设备，关闭监听。 */
    void Remove(UsbipCompositeServer* server);

private:
    UsbipCompositeHub() = default;
    ~UsbipCompositeHub();

    struct Slot {
        UsbipCompositeServer* server = nullptr;
        std::string busid;
        uint32_t devnum = 0;
    };
    struct ClientEntry {
        net::socket_t socket = net::kInvalidSocket;
        UsbipCompositeServer* server = nullptr;   /* 已 IMPORT 的连接归属；DEVLIST 阶段为空 */
    };

    void AcceptLoop();
    void HandleDevlist(net::socket_t socket);
    void HandleImport(net::socket_t socket);
    void RegisterClient(net::socket_t socket, UsbipCompositeServer* server);
    void UnregisterClient(net::socket_t socket);
    void StopListener();

    std::mutex m_mx;
    uint16_t m_port = 0;
    net::socket_t m_listen = net::kInvalidSocket;
    std::thread m_acceptThread;
    std::atomic<bool> m_stop{false};
    std::vector<Slot> m_slots;
    uint32_t m_nextDevnum = 1;
    std::vector<ClientEntry> m_clients;
    std::condition_variable m_cv;   /* 客户端线程退出通知 */

    static void ConfigureClient(net::socket_t client);
};
