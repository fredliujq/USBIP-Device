using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Threading;
using System.Threading.Tasks;
using System.Collections.Concurrent;
using System.IO.Pipes;
using System.Text;
using System.Text.Json;
using System.Text.Json.Nodes;

namespace VNewCam.Services
{

    /// <summary>命名管道客户端：JSON 行协议，请求/应答 + 事件推送。</summary>
    ///
    /// 【改动提醒】同一套协议还有第二份实现：App/VNewCam/_IpcCli/Program.cs
    /// （命令行调试客户端）。两处各自实现了行缓冲切分、id -> 应答映射与超时处理，
    /// 协议一旦调整（错误帧格式、新增事件、字段改名）很容易只改一侧。
    /// 改这里时请同步检查 _IpcCli（长期方案是让命令行工具直接复用本类，见 VNC-35）。
    public sealed class IpcClient : IDisposable
    {
        // NamedPipeClientStream 的 pipeName 参数只接受名称（不带 \\.\pipe\ 前缀）
        public const string PipeName = "VNewCamBackend";
        private readonly ConcurrentDictionary<long, TaskCompletionSource<JsonObject>> _pending = new();
        private long _nextId;

        // ---- 连接级状态 ----
        // 以下三项都属于"当前这条连接"。旧实现把连接的生命周期挂在实例级的
        // _closed 标志上，而实例（IpcClient）在 UI 里只有一个、会被反复重连，于是：
        //   1) 旧连接的 ReadLoop 收尾时可能把【新连接】的管道 dispose 掉；
        //   2) _closed 从不复位，第一次 Close 之后所有重连退出时都直接 return，
        //      管道句柄永不释放（反复重启后台会持续涨句柄）；
        //   3) 断线时行缓冲里残留的半行 JSON 会与新连接的第一条消息拼在一起，
        //      那条应答解析失败被丢弃，SendAsync 白等一个超时。
        // 现在改成：ReadLoop 捕获自己的管道实例，收尾只关自己那一条。
        private NamedPipeClientStream? _pipe;
        private string _buffer = "";
        private readonly object _lock = new();

        public event Action<JsonObject>? EventReceived;
        public event Action? Disconnected;

        public bool IsConnected
        {
            get { lock (_lock) { return _pipe is { IsConnected: true }; } }
        }

        /// <summary>连接后台。失败返回 false（UI 可提示并尝试拉起后台进程）。</summary>
        public bool Connect(int timeoutMs = 3000)
        {
            NamedPipeClientStream pipe;
            try
            {
                pipe = new NamedPipeClientStream(".", PipeName, PipeDirection.InOut,
                                                 PipeOptions.Asynchronous);
                pipe.Connect(timeoutMs);
            }
            catch (Exception)
            {
                return false;
            }

            NamedPipeClientStream? stale;
            lock (_lock)
            {
                stale = _pipe;
                _pipe = pipe;
                _buffer = "";   // 残留半行属于旧连接，绝不能带过来
            }
            if (stale is not null)
            {
                try { stale.Dispose(); } catch (Exception) { }
            }

            _ = Task.Run(() => ReadLoop(pipe));
            return true;
        }

        /// <summary>发送命令并等待应答。超时或断线返回 null。</summary>
        public async Task<JsonObject?> SendAsync(string cmd, JsonObject? prms = null,
                                                 int timeoutMs = 5000)
        {
            // 取一次快照：请求发出期间连接可能被 ResetConnection 换掉，
            // 那时应该写失败而不是写到已经被 dispose 的管道上。
            NamedPipeClientStream? pipe;
            lock (_lock) { pipe = _pipe; }
            if (pipe is not { IsConnected: true })
                return null;

            long id = Interlocked.Increment(ref _nextId);
            var tcs = new TaskCompletionSource<JsonObject>(TaskCreationOptions.RunContinuationsAsynchronously);
            _pending[id] = tcs;

            var req = new JsonObject { ["cmd"] = cmd, ["id"] = id };
            if (prms is not null)
                req["params"] = prms;
            var data = Encoding.UTF8.GetBytes(req.ToJsonString() + "\n");
            try
            {
                await pipe.WriteAsync(data, 0, data.Length);   // net48 无 WriteAsync(byte[]) 重载
            }
            catch (Exception)
            {
                _pending.TryRemove(id, out _);
                return null;
            }

            // 超时等待：net48 没有 Task.WaitAsync，用 Compat.WaitAsyncCompat 等价实现
            try
            {
                var resp = await Compat.WaitAsyncCompat(tcs.Task, timeoutMs);
                if (resp is null)
                    _pending.TryRemove(id, out _);   // 超时：把挂起的请求摘掉
                return resp;
            }
            catch (Exception)
            {
                _pending.TryRemove(id, out _);
                return null;
            }
        }

        /// <summary>发送 ping 并返回后端版本号；后端无响应/响应无版本字段时返回 null
        /// （用于识别旧版/残留/半死实例——它们可能能连上管道但返回不了正确版本）。</summary>
        public async Task<string?> PingAsync(int timeoutMs = 3000)
        {
            var resp = await SendAsync("ping", null, timeoutMs);
            var node = resp?["result"]?["version"];
            return node?.GetValue<string>();
        }

        /// <summary>读取循环。<paramref name="pipe"/> 是本循环自己的管道：
        /// 全程只用这个参数，不再读实例字段 —— 否则当连接已被替换时，
        /// 旧循环的收尾会把新连接的管道给 dispose 掉。</summary>
        private async Task ReadLoop(NamedPipeClientStream pipe)
        {
            var buf = new byte[65536];
            try
            {
                while (pipe.IsConnected)
                {
                    int n;
                    try
                    {
                        n = await pipe.ReadAsync(buf, 0, buf.Length);   // net48 无 ReadAsync(byte[]) 重载
                    }
                    catch (Exception)
                    {
                        break;
                    }
                    if (n <= 0)
                        break;

                    List<(long? id, JsonObject obj)> msgs;
                    lock (_lock)
                    {
                        // 已经不是当前连接（被 ResetConnection 或新连接取代）：
                        // 立刻停手，不碰任何属于新连接的字段。
                        if (!ReferenceEquals(_pipe, pipe))
                            return;
                        _buffer += Encoding.UTF8.GetString(buf, 0, n);
                        msgs = DrainMessagesLocked();
                    }
                    Dispatch(msgs);
                }
            }
            finally
            {
                ClosePipe(pipe);
            }
        }

        /// <summary>把缓冲里的完整行切出来解析。调用方持锁。
        /// 解析结果不在锁内分发：EventReceived / TrySetResult 是外部回调，
        /// 在锁里触发有死锁风险。</summary>
        private List<(long? id, JsonObject obj)> DrainMessagesLocked()
        {
            var msgs = new List<(long?, JsonObject)>();
            while (true)
            {
                int idx = _buffer.IndexOf('\n');
                if (idx < 0)
                    break;
                string line = _buffer.Substring(0, idx);       // net48 无 Range 切片
                _buffer = _buffer.Substring(idx + 1);
                if (string.IsNullOrWhiteSpace(line))
                    continue;
                try
                {
                    var obj = JsonNode.Parse(line) as JsonObject;
                    if (obj is null)
                        continue;
                    if (obj.ContainsKey("evt"))
                    {
                        msgs.Add((null, obj));                 // 事件推送
                    }
                    else if (obj["id"] is JsonValue idNode &&
                             idNode.TryGetValue<long>(out long id))
                    {
                        msgs.Add((id, obj));                   // 命令应答
                    }
                }
                catch (Exception)
                {
                    // 坏消息忽略
                }
            }
            return msgs;
        }

        private void Dispatch(List<(long? id, JsonObject obj)> msgs)
        {
            foreach (var (id, obj) in msgs)
            {
                if (id is null)
                {
                    EventReceived?.Invoke(obj);
                    continue;
                }
                if (_pending.TryRemove(id.Value, out var tcs))
                    tcs.TrySetResult(obj);
            }
        }

        /// <summary>关闭【指定】这条连接。只有它仍是当前连接时才清理实例字段并
        /// 唤醒挂起的请求 —— 被取代的旧连接只安静地释放自己的句柄。</summary>
        private void ClosePipe(NamedPipeClientStream pipe)
        {
            bool wasCurrent;
            lock (_lock)
            {
                wasCurrent = ReferenceEquals(_pipe, pipe);
                if (wasCurrent)
                {
                    _pipe = null;
                    _buffer = "";
                }
            }
            try { pipe.Dispose(); } catch (Exception) { }

            // 只有"当前连接"断开才需要通知外部：旧连接被替换是主动操作，
            // 触发 Disconnected 会让 UI 显示一次并不存在的"后台已断开"。
            if (wasCurrent)
            {
                FailPending();
                Disconnected?.Invoke();
            }
        }

        /// <summary>强制断开当前连接（后端重启前清理半死/幽灵管道连接）。
        /// 与 Dispose 效果相同，但语义上后续还会再次 Connect。</summary>
        public void ResetConnection()
        {
            NamedPipeClientStream? pipe;
            lock (_lock)
            {
                pipe = _pipe;
                _pipe = null;
                _buffer = "";   // 残留半行会污染下一条连接的首条应答
            }
            if (pipe is not null)
            {
                try { pipe.Dispose(); } catch (Exception) { }
            }
            FailPending();
        }

        private void FailPending()
        {
            foreach (var kv in _pending)
                kv.Value.TrySetResult(new JsonObject { ["ok"] = false, ["error"] = "disconnected" });
            _pending.Clear();
        }

        public void Dispose() => ResetConnection();
    }
}
