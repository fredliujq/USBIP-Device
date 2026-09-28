// IpcServer.cpp - 命名管道服务器实现
#include "IpcServer.h"

#include <cstdio>
#include <sstream>

#include "Log.h"
#include "Protocol.h"

namespace vcam {

using nlohmann::json;

namespace {
const DWORD kBufSize = 65536;

// ---- IPC 底层 trace（sendto / bcast / flush / sendto_err）----
// 这些是排查"管道写阻塞导致 IPC 卡死"时留下的一次性插桩：每条 IPC 消息都要
// fopen/fprintf/fclose 好几次，长期运行会写满几十 MB 日志（sendto_trace 实测
// 19MB+、bcast_trace 8MB+），正常运行毫无价值。
// 现在默认全部关闭；只有设置环境变量 VCAM_IPC_TRACE=1 并重启后端才会落盘。
bool IpcTraceOn()
{
    static const bool on = []() -> bool {
        const char* v = std::getenv("VCAM_IPC_TRACE");
        return v != nullptr && *v != '\0' && std::strcmp(v, "0") != 0;
    }();
    return on;
}

// 保证 ServeClient 无论正常返回还是异常退出，都把活动客户端计数减回去
// （Stop() 靠这个计数判断服务线程是否都已收尾）。
struct ActiveClientGuard {
    std::atomic<int>& count;
    explicit ActiveClientGuard(std::atomic<int>& c) : count(c) {}
    ~ActiveClientGuard() { --count; }
    ActiveClientGuard(const ActiveClientGuard&) = delete;
    ActiveClientGuard& operator=(const ActiveClientGuard&) = delete;
};

void IpcTrace(const char* file, const char* fmt, ...)
{
    if (!IpcTraceOn())
        return;
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);

    FILE* tf = nullptr;
    if (fopen_s(&tf, (LogDir() + "\\" + file).c_str(), "a") == 0 && tf) {
        SYSTEMTIME st;
        GetLocalTime(&st);
        fprintf(tf, "%02u:%02u:%02u.%03u %s\n",
                st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, msg);
        fclose(tf);
    }
}
}

bool IpcServer::Start(const std::wstring& pipeName)
{
    m_pipeName = pipeName;
    m_stop = false;
    try {
        m_acceptThread = std::thread(&IpcServer::AcceptLoop, this);
        m_bcastThread  = std::thread(&IpcServer::BroadcastLoop, this);
    } catch (const std::exception& e) {
        LogLine("[IPC] accept thread start failed: %s", e.what());
        return false;
    }
    LogLine("[IPC] server started: %ls", m_pipeName.c_str());
    return true;
}

void IpcServer::Stop()
{
    if (m_stop.exchange(true))
        return;

    // 先停广播线程：它正在（或即将）写客户端管道，留着它会在下面的
    // DisconnectNamedPipe 之后继续往已断开的句柄上写。
    m_bcastCv.notify_all();
    if (m_bcastThread.joinable())
        m_bcastThread.join();
    std::vector<ClientPtr> cl;
    {
        std::lock_guard<std::mutex> lock(m_clientsMx);
        cl = m_clients;
        m_clients.clear();
    }
    // 断开客户端即可让 ServeClient 的读循环结束。
    // 【不能在这里 CloseHandle】句柄的生命周期由 ClientPtr 的引用计数管理：
    // 可能有 Broadcast 正持有同一个客户端的引用在写。这里只做"请求断开"，
    // 真正关闭发生在最后一个引用释放时（ClientDeleter）。
    //
    // 注意 cl 里持的是 shared_ptr 副本，所以下面的 DisconnectNamedPipe 一定
    // 作用在一个【仍然有效】的句柄上 —— 这正是旧实现（裸 HANDLE 快照）无法
    // 保证的：那时对手的线程可能已经 CloseHandle，句柄值已被复用。
    for (const ClientPtr& c : cl)
        DisconnectNamedPipe(c->pipe);
    // 等待服务线程收尾：DisconnectNamedPipe 只是让读循环退出，线程还要走完
    // 清理（摘出 m_clients）。不等的话 Stop() 一返回，main 就 LogClose 并退出
    // 进程，这些线程可能还在操作句柄。
    // 计数归零即全部收尾；最多等 2s，超时不再阻塞退出。
    for (int i = 0; i < 40 && m_activeClients.load() > 0; ++i)
        Sleep(50);
    if (m_acceptThread.joinable())
        m_acceptThread.join();
    LogLine("[IPC] server stopped");
}

void IpcServer::SetHandler(const std::string& cmd, Handler h)
{
    std::lock_guard<std::mutex> lock(m_handlersMx);
    m_handlers[cmd] = std::move(h);
}

void IpcServer::PostBroadcast(const json& evt)
{
    {
        std::lock_guard<std::mutex> lock(m_bcastMx);
        // 停止后不再入队：队列已经没有消费者了
        if (m_stop.load())
            return;
        if (m_bcastQueue.size() >= kBcastQueueMax)
            m_bcastQueue.pop_front();   // 丢弃最旧：日志类事件丢几条无碍
        m_bcastQueue.push_back(evt);
    }
    m_bcastCv.notify_one();
}

void IpcServer::BroadcastLoop()
{
    for (;;) {
        std::vector<json> batch;
        {
            std::unique_lock<std::mutex> lock(m_bcastMx);
            m_bcastCv.wait(lock, [this] {
                return m_stop.load() || !m_bcastQueue.empty();
            });
            // 停止中：丢弃剩余队列直接退出。逐条发送要写客户端管道，慢客户端
            // 最多会卡 2s + 2s（见 SendTo），而 Stop() 正 join 着本线程 ——
            // 退出流程不该被一个不读管道的 UI 拖住。
            if (m_stop.load()) {
                m_bcastQueue.clear();
                return;
            }
            if (m_bcastQueue.empty())
                continue;
            batch.reserve(m_bcastQueue.size());
            while (!m_bcastQueue.empty()) {
                batch.push_back(std::move(m_bcastQueue.front()));
                m_bcastQueue.pop_front();
            }
        }
        for (auto& e : batch)
            Broadcast(e);
    }
}

size_t IpcServer::ClientCount() const
{
    std::lock_guard<std::mutex> lock(m_clientsMx);
    return m_clients.size();
}

// ---------------------------------------------------------------------------
// 接收循环：单实例等待连接 + 每个已连接客户端一个服务线程
// ---------------------------------------------------------------------------
void IpcServer::AcceptLoop()
{
    // 【2026-09-14 修复】原实现每 10ms 建一个管道实例并 detach 一个
    // ServeClient 线程，而该线程要等 ConnectNamedPipe 5s 超时才退出 ——
    // 空闲时稳态堆积约 500 个管道实例 + 500 个线程（"近 500 线程"的根因）。
    //
    // 现改为：同一时刻只维护 1 个"等待连接"的实例，由 accept 线程自己重叠
    // 等待客户端连接（每 1s 醒来检查一次 m_stop，保证能及时退出）；只有真正
    // 有客户端连上来时才 detach 一个服务线程，该线程在客户端断开后即退出。
    // 稳态线程数 = 1(accept) + 已连接客户端数，不再随时间堆积。
    while (!m_stop.load()) {
        // 字节模式：.NET NamedPipeClientStream 默认字节模式（消息模式需两端一致，
        // 否则客户端字节流写入后服务端消息模式 ReadFile 永远等不到消息边界而阻塞）。
        // 协议是 JSON 行协议，ServeClient 内自行按 '\n' 切分。
        // FILE_FLAG_OVERLAPPED：服务端所有管道 I/O（连接/读/写）统一走重叠
        // 模式。同步 PeekNamedPipe/WriteFile 会在客户端以异步句柄挂起读时
        // 被 npfs 管道驱动阻塞（见 duckware.com/tech/peeknamedpipe.html 及
        // 实测：UI 的 ReadAsync 挂起后服务端同步 WriteFile 也卡死），
        // 必须用 OVERLAPPED + 超时才能保证线程永不永久阻塞。
        HANDLE pipe = CreateNamedPipeW(
            m_pipeName.c_str(),
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            PIPE_UNLIMITED_INSTANCES,
            kBufSize, kBufSize, 0, nullptr);
        if (pipe == INVALID_HANDLE_VALUE) {
            LogLine("[IPC] CreateNamedPipe failed err=%lu", GetLastError());
            Sleep(500);
            continue;
        }

        // 重叠等待客户端连接：无连接时每 1s 超时一次（既避免忙循环，又让
        // m_stop 能被及时响应）。超时后重建实例，句柄不会累积。
        bool connected = false;
        HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (ev != nullptr) {
            OVERLAPPED ov = {};
            ov.hEvent = ev;
            if (ConnectNamedPipe(pipe, &ov)) {
                connected = true;
            } else {
                const DWORD e = GetLastError();
                if (e == ERROR_PIPE_CONNECTED) {
                    connected = true;               // 客户端已先行连接
                } else if (e == ERROR_IO_PENDING) {
                    // 持续等待【同一个】pending 连接：既不超时取消、也不重建
                    // 实例。若每 1s 取消并重建一次，从销毁到重建之间会有一小段
                    // "没有任何实例在监听"的空窗（还要再 Sleep 一次），客户端
                    // 恰在此时 CreateFile 会直接失败（ERROR_FILE_NOT_FOUND /
                    // ERROR_PIPE_BUSY），表现为 UI 偶发连不上后端。
                    // 这里把 1s 只当作"醒来检查 m_stop"的节拍，连接操作一直
                    // 挂着，因此不存在空窗期。
                    while (!m_stop.load()) {
                        if (WaitForSingleObject(ev, 1000) == WAIT_OBJECT_0) {
                            DWORD dummy = 0;
                            connected = GetOverlappedResult(pipe, &ov, &dummy, FALSE) != 0
                                        || GetLastError() == ERROR_PIPE_CONNECTED;
                            break;
                        }
                    }
                    if (!connected) {
                        // 停止中（或连接失败）：取消挂起的连接后收尾
                        CancelIo(pipe);
                        WaitForSingleObject(ev, 2000);
                    }
                }
            }
            CloseHandle(ev);
        }

        if (m_stop.load()) {
            CloseHandle(pipe);
            break;
        }
        if (!connected) {
            CloseHandle(pipe);
            Sleep(50);      // 防御：异常路径下避免忙循环
            continue;
        }

        // 有客户端：交给独立线程服务（客户端断开后该线程自行退出）。
        // 线程数严格等于"已连接客户端数"，不再随时间堆积。
        //
        // 活动计数必须在 detach【之前】自增：detach 一返回，线程可能还没被
        // 调度起来，若计数由线程自己加，此刻仍是 0 —— Stop() 会据此判定
        // "所有客户端都已收尾"并返回，随后 main 关日志、退出进程，把这个
        // 还没跑起来的线程直接掐断（它可能正要写管道 / 操作客户端列表）。
        //
        // 句柄交给 ClientPtr 托管：从这里开始 pipe 的关闭不再由某个线程
        // 单独负责，而是引用计数归零时自动进行（见 IpcServer.h 的 Client）。
        ClientPtr c(new Client(), ClientDeleter{});
        c->pipe = pipe;
        {
            std::lock_guard<std::mutex> lock(m_clientsMx);
            m_clients.push_back(c);
        }
        ++m_activeClients;
        try {
            std::thread(&IpcServer::ServeClient, this, c).detach();
        } catch (const std::exception&) {
            --m_activeClients;      // 线程没起来，把刚加的计数退回去
            {
                std::lock_guard<std::mutex> lock(m_clientsMx);
                auto it = std::find(m_clients.begin(), m_clients.end(), c);
                if (it != m_clients.end())
                    m_clients.erase(it);
            }
            // c 析构时引用计数归零 -> ClientDeleter 关闭 pipe
        }
    }
}

// ---------------------------------------------------------------------------
// 单客户端服务线程
// ---------------------------------------------------------------------------
void IpcServer::ServeClient(ClientPtr c)
{
    // c 是本线程对客户端的引用：只要它还活着，管道句柄就不会被关闭（引用计数
    // 归零才关，见 IpcServer.h 的 ClientDeleter），所以下面可以放心地用 pipe。
    HANDLE pipe = c->pipe;

    // 传入的 pipe 已由 AcceptLoop 完成客户端连接（ConnectNamedPipe 已成功返回），
    // 这里不再重复 ConnectNamedPipe —— 对已连接的实例再调用它返回的行为不确定
    // （可能返回 ERROR_NO_DATA 而被误判为断线）。客户端也已在 AcceptLoop 里登记。
    //
    // 活动计数由 AcceptLoop 在 detach 之前自增（见那里注释），这里只负责减：
    // 用 RAII 保证正常返回与异常退出都会减，否则 Stop() 会永远等下去。
    ActiveClientGuard activeGuard(m_activeClients);
    LogLine("[IPC] client connected (total=%zu)", ClientCount());
    IpcTrace("flush_trace.txt", "after connected log pipe=%p", pipe);

    // 补发最近日志，让 UI 一打开就能看到历史
    size_t flushed = 0;
    {
        std::vector<std::string> recent;
        GetRecentLogs(recent);
        flushed = recent.size();
        IpcTrace("flush_trace.txt", "got recent logs n=%zu pipe=%p", flushed, pipe);
        IpcTrace("flush_trace.txt", "flush start n=%zu pipe=%p", flushed, pipe);
        for (size_t i = 0; i < recent.size(); i++) {
            SendTo(c, {{"evt", kEvtLog}, {"line", recent[i]}}, "flush");
            IpcTrace("flush_trace.txt", "flush sent %zu/%zu pipe=%p", i + 1, flushed, pipe);
        }
    }
    LogLine("[IPC] recent logs flushed to client (%zu)", flushed);

    char buf[kBufSize];
    std::string lineBuf;   // 字节模式行缓冲
    bool dispatchFailed = false;
    // OVERLAPPED 读：句柄已带 FILE_FLAG_OVERLAPPED，读也走重叠模式。
    // 客户端断开/句柄关闭时挂起读会以失败/0 字节完成，行为与同步读一致。
    HANDLE revt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    while (!m_stop.load() && !dispatchFailed) {
        DWORD rd = 0;
        OVERLAPPED rov = {};
        rov.hEvent = revt;
        BOOL rOk = ReadFile(pipe, buf, kBufSize - 1, &rd, &rov);
        if (!rOk) {
            DWORD rerr = GetLastError();
            if (rerr == ERROR_IO_PENDING) {
                // 原为 WaitForSingleObject(revt, INFINITE)：客户端连上后既不发
                // 数据也不断开时，这个线程会永久挂起，且 Stop() 无法唤醒它
                // （detach 线程，回收不掉）。改为每 500ms 醒来检查一次 m_stop，
                // 保证线程一定能退出。
                // 注意：pending 读期间不能重复发起 ReadFile，所以超时只是
                // "继续等"，不视为断线。
                bool done = false;
                while (!m_stop.load()) {
                    if (WaitForSingleObject(revt, 500) == WAIT_OBJECT_0) {
                        done = true;
                        break;
                    }
                }
                if (!done) {
                    // 停止中：取消挂起的读后退出循环
                    CancelIo(pipe);
                    WaitForSingleObject(revt, 2000);
                    GetOverlappedResult(pipe, &rov, &rd, FALSE);
                    break;
                }
                rOk = GetOverlappedResult(pipe, &rov, &rd, FALSE);
            }
        }
        if (!rOk || rd == 0) {
            LogLine("[IPC] read end (err=%lu)", GetLastError());
            break; // 断线
        }
        buf[rd] = '\0';
        lineBuf.append(buf, rd);
        // 按 '\n' 切分出完整行逐条分发
        size_t pos;
        while (!dispatchFailed && (pos = lineBuf.find('\n')) != std::string::npos) {
            std::string line = lineBuf.substr(0, pos);
            lineBuf.erase(0, pos + 1);
            if (!Dispatch(c, line))
                dispatchFailed = true;
        }
        // 防御：无换行的异常数据防止缓冲无限增长
        if (lineBuf.size() > kBufSize * 8)
            lineBuf.clear();
    }

    {
        // 只从列表里摘掉自己：【不】在这里关句柄。Broadcast / Stop 可能正持有
        // 同一个 ClientPtr 在写管道，CloseHandle 会让它们写到被复用的句柄值上。
        // 真正的关闭由 ClientDeleter 在最后一个引用释放时完成。
        std::lock_guard<std::mutex> lock(m_clientsMx);
        auto it = std::find(m_clients.begin(), m_clients.end(), c);
        if (it != m_clients.end())
            m_clients.erase(it);
    }
    if (revt)
        CloseHandle(revt);
    LogLine("[IPC] client disconnected (total=%zu)", ClientCount());
    // 活动计数由 ActiveClientGuard 在析构时递减
}

// ---------------------------------------------------------------------------
// 分发
// ---------------------------------------------------------------------------
bool IpcServer::Dispatch(const ClientPtr& c, const std::string& line)
{
    // id 放在 try 外面：解析失败时拿不到请求 id，但至少还能回一个 id=-1 的错误
    // 应答；解析成功而 handler 抛异常时，把原 id 带回去，前端才能把这次失败
    // 对应到具体那条命令（否则它只能干等超时，见下面的 catch）。
    long long id = -1;
    try {
        json req = json::parse(line);
        std::string cmd = req.value("cmd", std::string());
        id = req.value("id", -1);
        json params = req.contains("params") ? req["params"] : json::object();

        Handler h;
        {
            std::lock_guard<std::mutex> lock(m_handlersMx);
            auto it = m_handlers.find(cmd);
            if (it != m_handlers.end())
                h = it->second;
        }
        json resp;
        if (!h) {
            resp["id"] = id;
            resp["ok"] = false;
            resp["error"] = "unknown cmd: " + cmd;
        } else {
            std::string err;
            json result = h(params, err);
            resp["id"] = id;
            if (err.empty()) {
                resp["ok"] = true;
                resp["result"] = result;
            } else {
                resp["ok"] = false;
                resp["error"] = err;   // handler 错误串已是 UTF-8（源码 /utf-8 编译）
            }
        }
        SendTo(c, resp, "resp");
        return true;
    } catch (const std::exception& e) {
        LogLine("[IPC] parse/dispatch error: %s", e.what());
        // 必须回应答：旧实现这里什么都不发，客户端只能等自己的超时（5-30s），
        // 最后把原因归成"后台无响应"，而实际可能只是某个字段类型不对
        // （如 width 传成字符串、codec 传 null）。
        try {
            json resp;
            resp["id"] = id;
            resp["ok"] = false;
            resp["error"] = std::string("内部错误: ") + e.what();
            SendTo(c, resp, "resp");
        } catch (...) {
            // 连应答都发不出去就没什么可做的了（多半是管道已经断了）
        }
        return true; // 坏消息不致命，继续等
    }
}

// 落盘记录（SendTo 可能由日志 sink -> Broadcast 触发，不能用 LogLine 避免递归）
static void RecordSendIssue(const char* tag, HANDLE pipe, DWORD err, size_t len,
                            ULONGLONG ms)
{
    IpcTrace("sendto_err.txt", "%s err=%lu len=%zu ms=%llu pipe=%p",
             tag, err, len, ms, pipe);
}

void IpcServer::SendTo(const ClientPtr& c, const json& msg, const char* tag)
{
    // c 是调用方持有的引用：本次 SendTo 期间句柄一定有效（引用计数 > 0）。
    HANDLE pipe = c->pipe;
    if (pipe == INVALID_HANDLE_VALUE)
        return;

    // 防御：含非法 UTF-8 的 JSON 经 dump() 默认 error_handler_t::strict 会抛
    // type_error.316；该异常若发生在 Dispatch 的 try 之外（如后台日志广播线程）
    // 会击穿调用线程致使后端进程直接崩溃（表现为 "VNewCamBackend 报错/已停止工作"）。
    // 统一用 replace 把非法字节替换成 U+FFFD，并加 try/catch 兜底，保证序列化
    // 永不向上抛异常。
    std::string line;
    try {
        line = msg.dump(-1, ' ', false, json::error_handler_t::replace);
    } catch (...) {
        line = "{\"evt\":\"log\",\"line\":\"[IPC] 消息序列化失败，已丢弃\"}";
    }
    line.push_back('\n');
    // per-client 锁：只锁目标客户端自己的写，避免慢客户端全局拖累。
    // 锁就放在 Client 里（随引用计数一同存活），不再需要 map<HANDLE,...>，
    // 也就没有"map 随连接数增长 / 条目被提前析构"的问题。
    std::lock_guard<std::mutex> lock(*c->sendLock);

    // 【关键修复】管道 I/O 统一走 OVERLAPPED + 超时，绝不让 WriteFile 永久阻塞。
    // 实测（2026-08-27）：客户端（.NET NamedPipeClientStream + PipeOptions.
    // Asynchronous）在 ReadAsync 挂起等待数据时，服务端对同一管道调用同步
    // PeekNamedPipe / WriteFile 都会被 npfs 管道驱动阻塞（对应
    // duckware.com/tech/peeknamedpipe.html 描述的同族机制）。此前 IPC 卡死即由
    // 此而来。OVERLAPPED 写 + 2s 超时 + CancelIo 丢弃：正常写入 <1ms 立即完成；
    // 只有"客户端完全停止读取"（写缓冲满）时才等 2s 后丢弃，且只影响该客户端
    // 自己的 per-client 锁，不会拖死 Broadcast/日志推送链路。
    DWORD wr = 0;
    ULONGLONG t0 = GetTickCount64();
    IpcTrace("sendto_trace.txt", "w-before pipe=%p tag=%s len=%zu", pipe, tag, line.size());
    // 写结果：0=成功 1=失败 2=超时丢弃
    int wState = 0;
    DWORD wFinalErr = 0;
    OVERLAPPED wov = {};
    wov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (wov.hEvent) {
        if (!WriteFile(pipe, line.data(), (DWORD)line.size(), &wr, &wov)) {
            DWORD werr = GetLastError();
            if (werr == ERROR_IO_PENDING) {
                DWORD wr2 = WaitForSingleObject(wov.hEvent, 2000);
                if (wr2 == WAIT_TIMEOUT) {
                    // 写超时：取消并丢弃，绝不让线程卡死
                    CancelIo(pipe);
                    WaitForSingleObject(wov.hEvent, 2000); // 等取消完成，避免 OVERLAPPED 析构时 I/O 仍挂起
                    wState = 2;
                } else if (!GetOverlappedResult(pipe, &wov, &wr, FALSE)) {
                    wState = 1;
                    wFinalErr = GetLastError();
                }
            } else {
                wState = 1;
                wFinalErr = werr;
            }
        }
        CloseHandle(wov.hEvent);
    } else {
        // 事件创建失败：无法走 OVERLAPPED，这条消息只能丢弃。记一笔便于诊断
        // （原实现此处完全静默，消息丢了日志里看不出任何痕迹）。
        RecordSendIssue(tag, pipe, GetLastError(), line.size(), 0);
    }
    if (wState == 1) {
        RecordSendIssue(tag, pipe, wFinalErr, line.size(), 0);
    } else if (wState == 2) {
        RecordSendIssue(tag, pipe, ERROR_TIMEOUT, line.size(), GetTickCount64() - t0);
    } else if (GetTickCount64() - t0 > 500) {
        // 写耗时 >500ms：目标客户端读得慢/没在读（管道缓冲满），记录便于诊断
        RecordSendIssue(tag, pipe, 0, line.size(), GetTickCount64() - t0);
    }
    IpcTrace("sendto_trace.txt", "w-after pipe=%p tag=%s state=%d wr=%lu",
             pipe, tag, wState, wr);
}

void IpcServer::Broadcast(const json& evt)
{
    // 拷贝的是 shared_ptr 而不是裸句柄：本次广播期间这些客户端的句柄不会被
    // 关闭，即使某个 ServeClient 线程正好在这一刻断开并释放了它的引用。
    std::vector<ClientPtr> clients;
    {
        std::lock_guard<std::mutex> lock(m_clientsMx);
        clients = m_clients;
    }
    for (size_t i = 0; i < clients.size(); i++) {
        IpcTrace("bcast_trace.txt", "bcast %zu/%zu pipe=%p", i + 1, clients.size(),
                 clients[i]->pipe);
        SendTo(clients[i], evt, "bcast");
        IpcTrace("bcast_trace.txt", "bcast done %zu/%zu", i + 1, clients.size());
    }
}

} // namespace vcam
