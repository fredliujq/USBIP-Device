// IpcCli - 命令行 IPC 调试客户端（与 UI IpcClient 相同管道模式：字节模式 + 异步 + JSON 行协议）
//
// 【改动提醒】协议的权威实现在 App/VNewCam/ui/Services/IpcClient.cs。
// 本文件是它的一份独立副本（行缓冲切分 / id->应答映射 / 超时处理各写了一遍），
// 协议调整时很容易只改一侧。改协议时请以 IpcClient.cs 为准并同步到这里
// （长期方案是让命令行工具直接引用 IpcClient，见审查清单 VNC-35）。
//
// 用法:
//   IpcCli ping
//   IpcCli list
//   IpcCli add --name "Cam1" --type local --width 640 --height 480 --fps 30 --format yuy2
//   IpcCli attach --id 1
//   IpcCli detach --id 1
using System.Collections.Concurrent;
using System.IO.Pipes;
using System.Text;
using System.Text.Json;
using System.Text.Json.Nodes;

var cmd = args.Length > 0 ? args[0] : "ping";
var pipe = new NamedPipeClientStream(".", "VNewCamBackend", PipeDirection.InOut,
                                     PipeOptions.Asynchronous);
try
{
    pipe.Connect(3000);
}
catch (Exception ex)
{
    Console.WriteLine($"CONNECT FAIL: {ex.Message}");
    return 1;
}

// 后台可能先推送 log 事件，这里在后台线程持续消费事件，主线程只处理请求/响应。
var pending = new ConcurrentDictionary<long, TaskCompletionSource<JsonObject?>>();
var bufferLock = new object();
var buffer = "";
long nextId = 0;
var evtCount = 0;

_ = Task.Run(() =>
{
    var buf = new byte[65536];
    while (pipe.IsConnected)
    {
        int n;
        try { n = pipe.Read(buf); }
        catch { break; }
        if (n <= 0) break;
        lock (bufferLock)
        {
            buffer += Encoding.UTF8.GetString(buf, 0, n);
            ProcessBuffer();
        }
    }
});

void ProcessBuffer()
{
    while (true)
    {
        int idx = buffer.IndexOf('\n');
        if (idx < 0) break;
        string line = buffer[..idx];
        buffer = buffer[(idx + 1)..];
        if (string.IsNullOrWhiteSpace(line)) continue;
        try
        {
            using var doc = JsonDocument.Parse(line);
            var root = doc.RootElement;
            if (root.TryGetProperty("evt", out _))
            {
                evtCount++;
            }
            else if (root.TryGetProperty("id", out var idEl))
            {
                long id = idEl.GetInt64();
                if (pending.TryRemove(id, out var tcs))
                    tcs.TrySetResult(JsonNode.Parse(line) as JsonObject ?? new JsonObject());
            }
        }
        catch { }
    }
}

async Task<JsonObject?> SendAsync(string c, JsonObject? prms = null, int timeoutMs = 15000)
{
    long id = Interlocked.Increment(ref nextId);
    var tcs = new TaskCompletionSource<JsonObject?>(TaskCreationOptions.RunContinuationsAsynchronously);
    pending[id] = tcs;
    var req = new JsonObject { ["cmd"] = c, ["id"] = id };
    if (prms is not null) req["params"] = prms;
    var data = Encoding.UTF8.GetBytes(req.ToJsonString() + "\n");
    try { await pipe.WriteAsync(data); }
    catch (Exception ex) { Console.WriteLine($"WRITE FAIL: {ex.Message}"); pending.TryRemove(id, out _); return null; }
    using var cts = new CancellationTokenSource(timeoutMs);
    try { return await tcs.Task.WaitAsync(cts.Token); }
    catch { pending.TryRemove(id, out _); Console.WriteLine($"TIMEOUT after {timeoutMs}ms waiting for {c}"); return null; }
}

static void Dump(JsonObject? r)
{
    if (r is null) { Console.WriteLine("  (no response)"); return; }
    Console.WriteLine($"  {r.ToJsonString(new JsonSerializerOptions { WriteIndented = true })}");
}

try
{
    switch (cmd)
    {
        case "ping":
            Console.WriteLine("== ping ==");
            Dump(await SendAsync("ping", timeoutMs: 5000));
            break;

        case "list":
            Console.WriteLine("== listCameras ==");
            Dump(await SendAsync("listCameras", timeoutMs: 5000));
            break;

        case "add":
        {
            string Get(string name, string def) {
                for (int i = 0; i < args.Length - 1; i++)
                    if (args[i] == name) return args[i + 1];
                return def;
            }
            Console.WriteLine("== addCamera ==");
            var prms = new JsonObject {
                ["type"] = Get("--type", "local"),
                ["name"] = Get("--name", "IpcCli Cam"),
                ["width"] = int.Parse(Get("--width", "640")),
                ["height"] = int.Parse(Get("--height", "480")),
                ["fps"] = int.Parse(Get("--fps", "30")),
                ["format"] = Get("--format", "yuy2"),
                ["videoPath"] = Get("--videoPath", ""),
                ["usbVersion"] = Get("--usb", "2.0"),
                ["driver"] = Get("--driver", "auto"),
            };
            Dump(await SendAsync("addCamera", prms, 10000));
            break;
        }

        case "attach":
        case "detach":
        {
            string Get(string name, string def) {
                for (int i = 0; i < args.Length - 1; i++)
                    if (args[i] == name) return args[i + 1];
                return def;
            }
            int id = int.Parse(Get("--id", "1"));
            Console.WriteLine($"== {cmd}Camera id={id} ==");
            var r = await SendAsync(cmd == "attach" ? "attachCamera" : "detachCamera",
                                    new JsonObject { ["id"] = id }, 20000);
            Dump(r);
            Console.WriteLine("== listCameras after ==");
            Dump(await SendAsync("listCameras", timeoutMs: 5000));
            break;
        }

        case "remove":
        {
            string Get(string name, string def) {
                for (int i = 0; i < args.Length - 1; i++)
                    if (args[i] == name) return args[i + 1];
                return def;
            }
            int id = int.Parse(Get("--id", "1"));
            Console.WriteLine($"== removeCamera id={id} ==");
            Dump(await SendAsync("removeCamera", new JsonObject { ["id"] = id }, 20000));
            break;
        }

        case "hold":
            // 连接后保持不退出（用于多客户端实验），期间持续消费事件
            Console.WriteLine("== hold (5s) ==");
            await Task.Delay(5000);
            break;

        case "startserver":
            Console.WriteLine("== startServer ==");
            Dump(await SendAsync("startServer", timeoutMs: 10000));
            break;

        case "stopserver":
            Console.WriteLine("== stopServer ==");
            Dump(await SendAsync("stopServer", timeoutMs: 10000));
            break;

        default:
            Console.WriteLine($"unknown cmd: {cmd}");
            break;
    }
}
finally
{
    pipe.Dispose();
}

Console.WriteLine($"(received {evtCount} event messages)");
return 0;
