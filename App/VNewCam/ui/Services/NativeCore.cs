using System;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.Json.Nodes;
using System.Threading.Tasks;

namespace VNewCam.Services
{
    /// <summary>
    /// 核心引擎客户端。所有能力都在本进程内完成：直接调用核心库的原生函数，
    /// 命令调用与事件回调都在内存中进行。
    /// </summary>
    public sealed class NativeCore : IDisposable
    {
        private const string DllName = "VNewCamCore.dll";

        // 【必须用 UTF-8 封送】核心库的字符串一律是 UTF-8（中文路径/中文设备名）。
        // 默认 CharSet.Ansi 会按系统 ANSI 代码页（简体中文为 GBK）编码，中文会乱码，
        // 导致"文件路径找不到""探测失败"。UnmanagedType.LPUTF8Str 在 net48（4.7.2+）
        // 可用，按 UTF-8 传递。
        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        private static extern int CoreInitialize();

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        private static extern void CoreShutdown();

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        private static extern IntPtr CoreVersion();

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        private static extern void CoreSetEventCallback(EventCallback cb);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        private static extern void CoreFreeString(IntPtr s);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        private static extern IntPtr CoreInvoke(
            [MarshalAs(UnmanagedType.LPUTF8Str)] string method,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string parameters);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        private static extern IntPtr CoreProbeVideo([MarshalAs(UnmanagedType.LPUTF8Str)] string pathUtf8);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        private static extern IntPtr CoreProbeAudio([MarshalAs(UnmanagedType.LPUTF8Str)] string pathUtf8);

        /// <summary>把原生 UTF-8 C 字符串转成 .NET 字符串。
        /// net48 没有 Marshal.PtrToStringUTF8，必须显式按 UTF-8 解码（PtrToStringAnsi
        /// 会按 GBK 解释，中文设备名/日志会乱码）。</summary>
        private static string? Utf8FromPtr(IntPtr p)
        {
            if (p == IntPtr.Zero) return null;
            int len = 0;
            while (Marshal.ReadByte(p, len) != 0) len++;
            if (len == 0) return string.Empty;
            var buf = new byte[len];
            Marshal.Copy(p, buf, 0, len);
            return Encoding.UTF8.GetString(buf);
        }

        // 必须与 CoreApi.h 的 CoreEventCallback 签名一致（cdecl，两个 UTF-8 字符串）。
        [UnmanagedFunctionPointer(CallingConvention.Cdecl, CharSet = CharSet.Ansi)]
        private delegate void EventCallback(IntPtr evt, IntPtr payload);

        // 持有委托，防止被 GC 回收（原生侧保存的是函数指针）。
        private static EventCallback? s_callback;

        public event Action<JsonObject>? EventReceived;

        public bool IsConnected { get; private set; }

        /// <summary>初始化核心引擎并接入事件回调。</summary>
        public bool Initialize()
        {
            s_callback = OnNativeEvent;
            CoreSetEventCallback(s_callback);
            IsConnected = CoreInitialize() != 0;
            return IsConnected;
        }

        private void OnNativeEvent(IntPtr evtPtr, IntPtr payloadPtr)
        {
            try
            {
                string evt = evtPtr == IntPtr.Zero ? "" : Utf8FromPtr(evtPtr) ?? "";
                string payload = payloadPtr == IntPtr.Zero ? "{}" : Utf8FromPtr(payloadPtr) ?? "{}";
                var body = JsonNode.Parse(payload) as JsonObject ?? new JsonObject();
                // 还原成上层统一处理的事件对象：{"evt":"...", ...payload}
                var obj = new JsonObject { ["evt"] = evt };
                foreach (var kv in body)
                    obj[kv.Key] = kv.Value?.DeepClone();
                EventReceived?.Invoke(obj);
            }
            catch
            {
                // 事件解析失败不能影响原生线程
            }
        }

        /// <summary>发送命令并等待应答。
        /// 【必须在线程池执行】CoreInvoke 是同步阻塞调用；挂载设备、探测视频这类操作
        /// 可能耗时数秒，若在 UI 线程直接执行会冻结界面。核心库内部对共享状态加锁，
        /// 且各设备有独立线程，从任意线程调用都安全。</summary>
        public Task<JsonObject?> SendAsync(string cmd, JsonObject? prms = null, int timeoutMs = 5000)
        {
            if (!IsConnected)
                return Task.FromResult<JsonObject?>(null);

            string parameters = prms?.ToJsonString() ?? "{}";
            return Task.Run(() =>
            {
                IntPtr ptr = IntPtr.Zero;
                try
                {
                    ptr = CoreInvoke(cmd, parameters);
                    if (ptr == IntPtr.Zero)
                        return (JsonObject?)null;
                    string json = Utf8FromPtr(ptr) ?? "";
                    return JsonNode.Parse(json) as JsonObject;
                }
                catch
                {
                    return (JsonObject?)null;
                }
                finally
                {
                    if (ptr != IntPtr.Zero)
                        CoreFreeString(ptr);
                }
            });
        }

        /// <summary>探测视频文件信息。</summary>
        public JsonObject? ProbeVideo(string path)
        {
            IntPtr ptr = IntPtr.Zero;
            try
            {
                ptr = CoreProbeVideo(path);
                if (ptr == IntPtr.Zero) return null;
                return JsonNode.Parse(Utf8FromPtr(ptr) ?? "") as JsonObject;
            }
            catch { return null; }
            finally { if (ptr != IntPtr.Zero) CoreFreeString(ptr); }
        }

        /// <summary>探测媒体文件音频流。</summary>
        public JsonObject? ProbeAudio(string path)
        {
            IntPtr ptr = IntPtr.Zero;
            try
            {
                ptr = CoreProbeAudio(path);
                if (ptr == IntPtr.Zero) return null;
                return JsonNode.Parse(Utf8FromPtr(ptr) ?? "") as JsonObject;
            }
            catch { return null; }
            finally { if (ptr != IntPtr.Zero) CoreFreeString(ptr); }
        }

        public void Dispose()
        {
            if (IsConnected)
            {
                CoreShutdown();
                IsConnected = false;
            }
        }
    }
}
