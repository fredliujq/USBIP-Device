/*
 * UsbipMicServer.h
 *
 * USB/IP v1.1.1 TCP server for a pool of virtual UAC1 microphones.
 *
 * 与网络摄像头的 Usbip/UsbipServer 平行存在（本仓库惯例：每种设备一套独立库，
 * 各留一份实现，Audio/MicDevice 亦然）。差异：
 *   - 池元素是 UacMicDevice（UAC1 麦克风），没有视频帧队列；
 *   - 等时 IN 是"按包拉取 PCM"（setAudioPull），不是"从帧队列切片"；
 *   - "主机在播放"的判定是 SET_INTERFACE(AS, alt1)，不是 VS_COMMIT。
 *
 * Multi-device model (USB/IP standard):
 *   - A single listening TCP port hosts a pool of N microphones.
 *   - OP_REQ_DEVLIST returns all N devices (busid "1-1", "1-2", ...).
 *   - OP_REQ_IMPORT selects one by busid; the connection is then bound to it
 *     and all subsequent URB/ISO traffic is serviced for it.
 */
#pragma once

#include "NetSocket.h"
#include "UsbipProtocol.h"
#include "UacMicDevice.h"
#include "vcam_usbipmic_export.h"

#include <cstdint>
#include <string>
#include <thread>
#include <atomic>
#include <functional>
#include <mutex>
#include <condition_variable>
#include <vector>
#include <memory>

class UsbipMicServer {
public:
    using LogFn = std::function<void(const std::string&)>;

    explicit VCAM_USBIPMIC_API UsbipMicServer(uint16_t port = 3240);
    VCAM_USBIPMIC_API ~UsbipMicServer();

    // Add a microphone to the pool. May be called before start() or at runtime
    // (appended to the tail; indices of existing devices are stable, so
    // already-imported client connections are unaffected).
    // Returns its index (0-based) or -1 on error.
    int addMic(const UacMicDevice::Config& cfg);

    // Remove a microphone (0-based index) at runtime. The slot is left empty
    // (tombstone): indices of the others stay stable; a connection already
    // bound to it gets EPIPE. 尾部空槽会在安全时（无客户端连接）被回收。
    bool removeMic(int idx);

    // 注册音频拉取回调：服务器在等时 IN URB 到达时反复调用它取 PCM，直到本次
    // 需要的数据取满（返回实际写入字节数；0 = 当前没有数据，剩余部分补静音）。
    // 语义与本地麦克风库的 VCamMicSetPcmProvider 一致：S16 交错、"要多少给多少"。
    // 回调在客户端线程上调用，实现里请自行加锁。
    void setAudioPull(int idx, std::function<size_t(uint8_t*, size_t)> pull);

    // 主机开播 / 关播通知（SET_INTERFACE(AS, alt1) / alt0）：
    //   true  = 开播（可以开始推流、打开音源文件）
    //   false = 关播（停推流、关闭音源文件）
    // 【回调在客户端线程触发】实现里请勿反过来调用服务器方法（会自锁）。
    void setStreamCallback(int idx, std::function<void(bool)> cb);

    // 麦克风音量（0..100）/静音状态：主机通过 UAC Feature Unit（SET_CUR）改动后
    // 的最新值；宿主也可主动写（setDeviceVolumePercent，不触发回调）。
    // 越界 / 非麦克风槽位返回默认值（100 / false）。
    int  deviceVolumePercent(int idx) const;
    bool deviceMuted(int idx) const;
    void setDeviceVolumePercent(int idx, int percent);
    // 主机改动音量 / 静音时的通知（值 = 0..100）。回调在客户端线程上触发。
    void setDeviceVolumeCallback(int idx, std::function<void(int)> cb);

    // 等时数据统计（诊断）：自挂载以来累计交付的字节数与 URB 数。
    // 宿主界面用它显示"数据流" —— 数字不动 = 主机没在取数据（或音源没给数据）。
    void deviceIsoStats(int idx, uint64_t* bytes, uint64_t* urbs) const;

    VCAM_USBIPMIC_API bool start(LogFn log = nullptr);
    VCAM_USBIPMIC_API void stop();
    bool running() const { return m_running.load(); }

    // True if the host is actually streaming mic `idx`（已开流，alt1）。
    bool hasActiveClient(int idx) const;
    // True if mic `idx` is currently attached (imported) by a client.
    bool isAttached(int idx) const;

    // 槽位总数（含已移除麦克风留下的空槽 tombstone）。
    size_t micCount() const { return m_devs.size(); }
    // 有效麦克风数（跳过空槽）。
    size_t activeMicCount() const;

    // 客户端"仍视为已连接"的最大无 URB 活动时间（与摄像头服务器同一口径：
    // usbip-win detach 后 TCP 连接可能残留，仅靠连接计数无法感知卸载）。
    static constexpr int64_t kAttachIdleMs = 5 * 60 * 1000;

private:
    struct Conn {
        net::socket_t sock = net::kInvalidSocket;
        int           mic  = -1;   // index into m_devs, or -1 before import
        // ---- 诊断（临时）----
        uint64_t      statBytes = 0;
        uint64_t      statIsoReq = 0;
        int64_t       statLastMs = 0;
        // 控制请求明细限流计数（usbaudio 开流序列只有几十条，打全它）
        int           ctrlLogged = 0;
        int           urbLogged  = 0;
    };

    void acceptLoop();
    void clientLoop(Conn* c);
    void handleCmd(Conn* c, const uint8_t* h,
                   const uint8_t* isoDesc, int numpk,
                   const uint8_t* ctrlOut, size_t ctrlOutLen);
    void handleControl(Conn* c, const uint8_t* h,
                       const uint8_t* ctrlOut, size_t ctrlOutLen);
    // 音频等时 IN：按包拉取 PCM（不足补静音）
    void handleAudioIsoIn(Conn* c, const uint8_t* h,
                          const uint8_t* isoDesc, int numpk);

    // 回收池【尾部】的空槽（tombstone），见 UsbipMicServer.cpp 的实现注释。
    void TrimPool();

    bool recvFull(net::socket_t s, void* buf, int len);
    bool sendAll(net::socket_t s, const void* buf, int len);
    bool sendOpReply(net::socket_t s, uint16_t code, const uint8_t* payload, int payloadLen);
    bool sendRetSubmit(Conn* c, const uint8_t* cmd, int status,
                       const uint8_t* data, int actual,
                       const std::vector<usbip::iso_packet_descriptor>* iso = nullptr);
    void fillUdev(uint8_t* p, const UacMicDevice& dev, uint32_t busnum, uint32_t devnum);
    void log(const std::string& msg);

    // Per-microphone stream state.
    struct MicStream {
        std::mutex lock;
        // 拉取回调（见 setAudioPull）。取副本调用：调用期间不持锁。
        std::function<size_t(uint8_t*, size_t)> pull;
        // 开播 / 关播通知（见 setStreamCallback）。同样取副本后在锁外调用。
        std::function<void(bool)> streamCb;
        std::atomic<int> activeClients{0};  // # clients bound & streaming this mic
        // 最后收到客户端 URB 数据的时间戳（nowMs()），isAttached() 用它兜底。
        std::atomic<int64_t> lastActivityMs{0};
        // True once usbaudio.sys switched the AS interface to alt=1（真正取流中）。
        std::atomic<bool> streaming{false};
        // ---- 音频交付节流状态（见 handleAudioIsoIn，均在 lock 下访问）----
        // 【按墙上时间对齐的内容进度】nextDueUs = 下一份内容应当交付的绝对时刻。
        // 每交付一次 += 本次内容时长；落后太多（主机长时间停顿时）拉回当前，
        // 避免"追赶风暴"；等待上限 20ms 防积压、防卡住 stop。
        // 为何不用"上次交付时刻 + 内容时长"的相对节拍：那会把每次网络/主机周转
        // 开销都累积进来，长期速率只有实时的 ~99.4%（实测漂）。
        int64_t  nextDueUs = 0;
        // 上一次实际交付（回复）的时刻；仅用于抖动诊断。
        int64_t  lastDeliverUs = 0;
        // ---- 交付节拍诊断（每 64 个 URB 汇总一条日志）----
        // 主机把"我们的回复时刻"当设备时钟，所以这些数字直接对应听感抖动：
        // 偏差 = 实际交付间隔 - 应有间隔（内容时长）。
        int64_t  jitMinUs = 0;        // min(偏差)
        int64_t  jitMaxUs = 0;        // max(偏差)
        int64_t  jitSumUs = 0;        // Σ(偏差)
        uint64_t jitCnt   = 0;
        // 等时数据统计（诊断）：累计 URB 数与交付字节数（含补的静音）。
        std::atomic<uint64_t> isoUrbs{0};
        std::atomic<uint64_t> isoBytes{0};
    };

    uint16_t m_port;
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_stop{false};
    std::thread m_acceptThread;
    net::socket_t m_listen = net::kInvalidSocket;
    LogFn m_log;

    // Microphone pool. addMic() may be called at runtime, so m_poolMutex guards
    // m_devs / m_streams against concurrent readers. mutable so the const
    // queries can take the lock too.
    mutable std::mutex m_poolMutex;
    std::vector<std::unique_ptr<UacMicDevice>> m_devs;
    // Parallel per-microphone stream state (index-aligned with m_devs).
    std::vector<std::unique_ptr<MicStream>> m_streams;

    // Track client threads so stop() can wake them (close sockets) and
    // wait for them to finish before cleanup / destruction.
    std::mutex m_clientMtx;
    std::condition_variable m_clientCv;
    std::vector<net::socket_t> m_clients;
    int m_activeClients = 0;
};
