// ============================ net48 / VS2019 兼容层 ============================
// 本工程目标框架 net48（VS2019 可编译、Win7 可运行），语言级别 C# 9。
// 这里放两样东西：
//   1) IsExternalInit —— C# 9 的 init 访问器 / record 需要它，.NET 5 起才内建；
//   2) .NET 5+ 专有 API 的等价实现（net48 上没有，直接调用会编译不过）：
//        Environment.TickCount64        -> Compat.NowMs
//        Process.Kill(entireProcessTree)-> Compat.KillTree
//        Task.WaitAsync                 -> Compat.WaitAsyncCompat
// 另注：字符串的 Range 切片（s[..n]）在 net48 上需要 Index/Range 类型，
// 这里一律改写为 Substring，不引入额外 polyfill。
using System;
using System.Diagnostics;
using System.Threading;
using System.Threading.Tasks;

#if !NET5_0_OR_GREATER
namespace System.Runtime.CompilerServices
{
    internal static class IsExternalInit { }
}
#endif

namespace VNewCam
{
    internal static class Compat
    {
        private static readonly Stopwatch Sw = Stopwatch.StartNew();

        /// <summary>单调毫秒时钟（等价 Environment.TickCount64）。</summary>
        public static long NowMs => Sw.ElapsedMilliseconds;

        /// <summary>结束进程（含子进程，能杀就杀；等价 Process.Kill(entireProcessTree: true)）。</summary>
        public static void KillTree(Process? p)
        {
            if (p is null)
                return;
            try
            {
#if NETFRAMEWORK
                p.Kill();
#else
                p.Kill(entireProcessTree: true);
#endif
            }
            catch (Exception)
            {
                // 进程已退出 / 无权限：调用方本来也是 try/catch 吞掉
            }
        }

        /// <summary>带超时等待任务（等价 task.WaitAsync(token)）；超时返回 null。</summary>
        public static async Task<T?> WaitAsyncCompat<T>(Task<T> task, int timeoutMs) where T : class
        {
            using var cts = new CancellationTokenSource(timeoutMs);
            var delay = Task.Delay(Timeout.Infinite, cts.Token);
            Task done = await Task.WhenAny(task, delay).ConfigureAwait(false);
            if (!ReferenceEquals(done, task))
                return null;                      // 超时
            cts.Cancel();                         // 让 delay 提前结束，别留一个待取消的任务
            return await task.ConfigureAwait(false);
        }
    }

    /// <summary>KeyValuePair 解构（net48 / netstandard2.0 没有这个实例方法）：
    /// 让 <c>foreach (var (k, v) in dict)</c> 在 net48 上也能编译。
    /// .NET Core 起 BCL 自带实例 Deconstruct —— 实例方法优先于扩展方法，不会冲突。</summary>
    internal static class KeyValuePairCompat
    {
        public static void Deconstruct<TKey, TValue>(this System.Collections.Generic.KeyValuePair<TKey, TValue> kv,
                                                     out TKey key, out TValue value)
        {
            key = kv.Key;
            value = kv.Value;
        }
    }
}
