/*
 * UsbipServer.h
 *
 * USB/IP v1.1.1 TCP server for multiple virtual UVC cameras.
 *
 * Multi-camera model (USB/IP standard):
 *   - A single listening TCP port hosts a pool of N cameras.
 *   - OP_REQ_DEVLIST returns all N devices (each with its own busid,
 *     e.g. "1-1", "1-2", ...).
 *   - OP_REQ_IMPORT selects a specific camera by busid. The connection
 *     is then bound to that camera and all subsequent URB/ISO traffic
 *     is serviced for it (its own frame queue + descriptors).
 *
 * Streaming model (P0):
 *   Each camera's MediaPipeline thread calls onVideoFrame(idx, ...) ->
 *   frame pushed into that camera's queue. When the client submits an
 *   ISO IN URB, we cut the next pending bytes out of the current frame
 *   and answer synchronously (empty packets if idle).
 */
#pragma once

#include "NetSocket.h"
#include "UsbipProtocol.h"

#include <cstdint>
#include <string>
#include <thread>
#include <atomic>
#include <functional>
#include <mutex>
#include <condition_variable>
#include <vector>
#include <deque>
#include <memory>

#include "UvcDevice.h"
#include "vcam_usbip_export.h"

// 类本身【不】导出：只导出构造 / 析构 / start / stop（backend 只用到这四个）。
// 若给整个类加 dllexport，其 STL 成员（atomic / thread / vector / function 等）
// 会被逐个要求 dll 接口而触发 C4251，属根本性错误用法。
class UsbipServer {
public:
    using LogFn = std::function<void(const std::string&)>;

    explicit VCAM_USBIP_API UsbipServer(uint16_t port = 3240);
    VCAM_USBIP_API ~UsbipServer();

    // Add a camera to the pool. May be called before start() or at runtime
    // while running (appended to the tail; indices of existing cameras are
    // stable, so already-imported client connections are unaffected).
    // Returns its index (0-based) or -1 on error.
    int addCamera(const UvcDevice::Config& cfg);

    // Remove a camera (0-based index) from the pool at runtime. The slot is
    // left empty (tombstone): indices of the other cameras stay stable, so
    // already-established client connections are unaffected. The removed
    // camera disappears from DEVLIST / import (busid is renumbered compactly
    // over non-empty slots); a connection already bound to it gets EPIPE.
    // Returns false if idx is out of range.
    // 尾部空槽会在安全时（无客户端连接）被回收，见 TrimPool()。
    bool removeCamera(int idx);

    // addDefaultWhenEmpty: if true (CLI default) and the pool is empty, add a
    // single 640x480 camera so the server is always usable. GUI passes false so
    // a cleared pool stays empty (usbip list shows nothing after stop).
    VCAM_USBIP_API bool start(LogFn log = nullptr, bool addDefaultWhenEmpty = true);
    VCAM_USBIP_API void stop();
    bool running() const { return m_running.load(); }

    // Called by the frame producer (MediaPipeline thread) for camera `idx`.
    void onVideoFrame(int idx, const uint8_t* data, size_t len);

    // True if at least one client connection is currently imported/streaming
    // camera `idx`. MediaPipeline uses this to pause encoding when nobody is
    // viewing (saves CPU when idle).
    bool hasActiveClient(int idx) const;

    // True if camera `idx` is currently attached (imported) by a client.
    // Used by the GUI to mark attached cameras and disable re-attach.
    // 判定依据：存在打开的客户端连接（activeClients>0）且最近
    // kAttachIdleMs 内有 URB 活动。活动窗口设得较长（5 分钟），避免
    // "已 attach 但未在播放/暂停/空闲"的客户端被误判为已断开——否则 UI
    // 挂载成功后几秒就变回"就绪"。usbip-win detach 后 socket 残留的
    // 场景仍由该窗口兜底（长时间无 URB 才判定断开）。
    bool isAttached(int idx) const;

    // 槽位总数（含已移除摄像头留下的空槽 tombstone）。
    size_t cameraCount() const { return m_devs.size(); }
    // 有效摄像头数（跳过空槽）。
    size_t activeCameraCount() const;

    // Bytes per isochronous packet (matches USB2 HS ISO wMaxPacketSize
    // 0x1400 = 3 x 1024 = 3072 B/frame).
    static constexpr uint32_t kIsoPacketSize = 3072;

    // 客户端"仍视为已连接"的最大无 URB 活动时间。曾用 5 秒导致挂载后
    // 空闲几秒就变"就绪"（2026-08-28 用户反馈），放宽到 5 分钟：正常
    // attach/播放/暂停周期内状态稳定；真正 detach（socket 残留）时才在
    // 数分钟后变为未连接。
    static constexpr int64_t kAttachIdleMs = 5 * 60 * 1000;

private:
    struct Conn {
        net::socket_t sock = net::kInvalidSocket;
        int           cam  = -1;   // index into m_devs, or -1 before import
        uint64_t      isoLog = 0;
        // ---- throughput diagnostics (temporary) ----
        uint64_t      statBytes = 0;
        uint64_t      statFrames = 0;
        uint64_t      statIsoReq = 0;
        int64_t       statLastMs = 0;
    };

    void acceptLoop();
    void clientLoop(Conn* c);
    void handleCmd(Conn* c, const uint8_t* h,
                   const uint8_t* isoDesc = nullptr, int numpk = 0);
    void handleControl(Conn* c, const uint8_t* h);
    void handleIsoIn(Conn* c, const uint8_t* h,
                     const uint8_t* isoDesc = nullptr, int numpk = 0);

    // 回收池【尾部】的空槽（tombstone），见 UsbipServer.cpp 的实现注释。
    void TrimPool();

    bool recvFull(net::socket_t s, void* buf, int len);
    bool sendAll(net::socket_t s, const void* buf, int len);
    bool sendOpReply(net::socket_t s, uint16_t code, const uint8_t* payload, int payloadLen);
    bool sendRetSubmit(Conn* c, const uint8_t* cmd, int status,
                       const uint8_t* data, int actual,
                       const std::vector<usbip::iso_packet_descriptor>* iso = nullptr);
    void fillUdev(uint8_t* p, const UvcDevice& dev, uint32_t busnum, uint32_t devnum);
    void log(const std::string& msg);

    // Per-camera stream state.
    struct CamStream {
        std::mutex lock;
        std::deque<std::vector<uint8_t>> queue;
        std::vector<uint8_t> cur;
        size_t pos = 0;
        bool   active = false;
        bool   fid = false;
        uint64_t framesSent = 0;
        std::atomic<int> activeClients{0}; // # clients bound & streaming this cam
        // 最后收到该摄像头客户端 URB 数据的时间戳（nowMs()）。usbip-win 客户端
        // detach/停止播放后 TCP 连接可能残留（attacher 进程不退出），仅靠连接
        // 计数无法感知卸载，isAttached() 用它做活动检测（窗口见 kAttachIdleMs）。
        std::atomic<int64_t> lastActivityMs{0};
        // True once usbvideo.sys sends SET_CUR(VS_COMMIT_CONTROL) (i.e. the
        // host actually started streaming this camera), false on stop/detach.
        std::atomic<bool> streaming{false};
    };

    uint16_t m_port;
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_stop{false};
    std::thread m_acceptThread;
    net::socket_t m_listen = net::kInvalidSocket;
    LogFn m_log;

    // Camera pool. NOTE: addCamera() may be called at runtime (not only before
    // start()), so m_poolMutex guards m_devs / m_streams against concurrent
    // readers (onVideoFrame, clientLoop's fillUdev/handleIsoIn). mutable so the
    // const hasActiveClient() can take the lock too.
    mutable std::mutex m_poolMutex;
    std::vector<std::unique_ptr<UvcDevice>> m_devs;
    // Parallel per-camera stream state (index-aligned with m_devs).
    std::vector<std::unique_ptr<CamStream>> m_streams;

    // Track client threads so stop() can wake them (close sockets) and
    // wait for them to finish before cleanup / destruction.
    std::mutex m_clientMtx;
    std::condition_variable m_clientCv;
    std::vector<net::socket_t> m_clients;
    int m_activeClients = 0;
};
