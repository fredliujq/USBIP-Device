// IpcServer.h - 命名管道服务器（JSON 行协议，多客户端）
#pragma once

#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "vendor/nlohmann/json.hpp"

namespace vcam {

class IpcServer {
public:
    using Handler = std::function<nlohmann::json(const nlohmann::json& params, std::string& err)>;

    IpcServer() = default;
    ~IpcServer() { Stop(); }

    bool Start(const std::wstring& pipeName);
    void Stop();
    void SetHandler(const std::string& cmd, Handler h);

    // 同步广播：在【调用线程】上逐个写客户端管道。只应由不关心延迟的线程调用
    // （IPC 命令处理线程）。写管道最坏每客户端 2s + 2s（见 SendTo）。
    void Broadcast(const nlohmann::json& evt);

    // 异步广播：入队后立即返回，由独立的广播线程发送。
    //
    // 日志推送必须走这条：LogLine 的调用方可能是库内的解码 / 推流线程，同步
    // Broadcast 会让实时线程被慢客户端（甚至只是一个没在读管道的 UI）阻塞数秒，
    // 直接表现为帧率抖动 / 丢帧。队列有界，满了丢弃最旧 —— 日志类事件丢几条
    // 无碍，把实时线程拖住不行。
    void PostBroadcast(const nlohmann::json& evt);

    size_t ClientCount() const;

private:
    // 一个已连接的客户端。
    //
    // 管道句柄的生命周期由 shared_ptr 的引用计数管理：只要还有人持有 ClientPtr
    // （ServeClient 线程、Broadcast 的快照副本…），句柄就不会被关闭；最后一个
    // 引用释放时才 Disconnect + CloseHandle（见 ClientDeleter）。
    //
    // 旧实现传裸 HANDLE：Broadcast / Stop 先快照句柄值再逐个使用，而 ServeClient
    // 线程可能已经 CloseHandle 了 —— 句柄值是会被同进程复用的（CreateNamedPipe、
    // CreateEvent 都可能拿到同一个数值），于是 SendTo 会把数据写进一个【无关
    // 对象】，DisconnectNamedPipe 也可能断掉别人的连接。
    struct Client {
        HANDLE pipe = INVALID_HANDLE_VALUE;
        // per-client 发送锁：避免某个慢客户端全局拖累其它客户端的 SendTo。
        // 直接放在 Client 里（跟着引用计数走），不再用 map<HANDLE,...> 另外维护。
        std::shared_ptr<std::mutex> sendLock = std::make_shared<std::mutex>();
    };
    struct ClientDeleter {
        void operator()(Client* c) const noexcept
        {
            if (!c)
                return;
            if (c->pipe != INVALID_HANDLE_VALUE) {
                ::FlushFileBuffers(c->pipe);
                ::DisconnectNamedPipe(c->pipe);
                ::CloseHandle(c->pipe);
            }
            delete c;
        }
    };
    using ClientPtr = std::shared_ptr<Client>;

    void BroadcastLoop();
    void AcceptLoop();
    void ServeClient(ClientPtr c);
    void SendTo(const ClientPtr& c, const nlohmann::json& msg, const char* tag = "send");
    bool Dispatch(const ClientPtr& c, const std::string& line);

    std::wstring m_pipeName;
    std::atomic<bool> m_stop{false};
    std::thread m_acceptThread;
    // 仍在运行中的 ServeClient 线程数。Stop() 靠它等待服务线程收尾，避免
    // 主线程在线程还在操作管道句柄时就退出（详见 Stop() 注释）。
    std::atomic<int> m_activeClients{0};
    mutable std::mutex m_clientsMx;
    // 受 m_clientsMx 保护。元素是 ClientPtr：Broadcast / Stop 取快照时拷贝的是
    // shared_ptr，句柄因此在使用期间一定有效（详见 Client 的注释）。
    std::vector<ClientPtr> m_clients;
    std::mutex m_handlersMx;
    std::map<std::string, Handler> m_handlers;

    // ---- 异步广播队列（见 PostBroadcast）----
    static constexpr size_t kBcastQueueMax = 512;
    std::mutex m_bcastMx;
    std::condition_variable m_bcastCv;
    std::deque<nlohmann::json> m_bcastQueue;
    std::thread m_bcastThread;
};

} // namespace vcam
