using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Globalization;
using System.Linq;
using System.Text;
using System.Threading.Tasks;
using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Security.Principal;
using System.Threading;
using System.Windows;
using System.Windows.Threading;

namespace VNewCam
{

    public partial class App : Application
    {
        // 异常弹窗节流：同一消息 30 秒内只弹一次，避免轮询类异常把错误框堆成一屏
        private DateTime _lastErrorShown;
        private string? _lastErrorMsg;
        // 累计异常次数：达到阈值时提示用户重启（见 DispatcherUnhandledException）
        private int _errorCount;
        private const int kErrorRestartThreshold = 20;

        // 单实例互斥量（Local\ = 当前登录会话内唯一）。
        // 后端进程自己也有一份互斥量（vcam::kMutexName），两者互不干扰：
        // 后台被杀/重启不影响 UI，UI 重启也不影响后台。
        private const string kSingleInstanceMutex = @"Local\VNewCam_UI_Mutex";

        // 必须一直持有到进程退出：Mutex 是内核对象，若对象被 GC 回收，
        // 句柄关闭 → 互斥量被释放，单实例保护就失效了（别人再启动会成功）。
        private Mutex? _instanceMutex;

        /// <summary>把异常写入 %ProgramData%\USBIPCAM\logs\ui_exception.log，便于定位。</summary>
        internal static void LogException(Exception ex)
        {
            try
            {
                var dir = Path.Combine(
                    Environment.GetFolderPath(Environment.SpecialFolder.CommonApplicationData),
                    "USBIPCAM", "logs");
                Directory.CreateDirectory(dir);
                File.AppendAllText(Path.Combine(dir, "ui_exception.log"),
                    $"{DateTime.Now:yyyy-MM-dd HH:mm:ss.fff} {ex}\n");
            }
            catch
            {
            }
        }

        protected override void OnStartup(StartupEventArgs e)
        {
            // 需求：管理员启动（app.manifest 已声明 requireAdministrator，
            // 这里兜底：非管理员则提权重启自己）
            if (!IsAdministrator())
            {
                // net48 没有 Environment.ProcessPath，用入口程序集位置取自身 exe 路径
                var exe = System.Reflection.Assembly.GetEntryAssembly()?.Location;
                if (exe is not null)
                {
                    try
                    {
                        Process.Start(new ProcessStartInfo(exe) { Verb = "runas", UseShellExecute = true });
                    }
                    catch (Exception)
                    {
                        // 用户取消提权
                    }
                }
                Shutdown();
                return;
            }

            // 单实例：已经有一个 UI 在跑时，把它的窗口提到前台，本进程直接退出。
            //
            // 位置必须在"管理员检查"之后：非管理员的进程会先拉起一个提权进程再退出，
            // 若在那之前就抢到互斥量，被拉起的那个进程会误判"已有实例"而立刻退出，
            // 结果两个进程都没了（表现为双击后什么也没发生）。
            if (!TryTakeSingleInstance())
            {
                ActivateExistingInstance();
                Shutdown();
                return;
            }

            DispatcherUnhandledException += (_, args) =>
            {
                LogException(args.Exception);

                // VNC-29：旧实现一律 Handled = true，进程带着已经坏掉的状态继续跑，
                // 用户却毫不知情（典型症状"点了没反应"）。现在：
                //   1) 仍然节流弹框（1s 轮询可能反复触发，不节流会堆一屏错误框）
                //   2) 但累计到一定次数就明确告诉用户"程序已处于异常状态，建议重启"
                //      —— 把"静默带病运行"变成"用户知情并可处理"
                _errorCount++;
                bool throttled = args.Exception.Message == _lastErrorMsg &&
                                 DateTime.UtcNow - _lastErrorShown <= TimeSpan.FromSeconds(30);
                if (!throttled)
                {
                    _lastErrorShown = DateTime.UtcNow;
                    _lastErrorMsg = args.Exception.Message;
                    string tail = _errorCount >= kErrorRestartThreshold
                        ? $"\n\n已累计 {_errorCount} 次异常，程序可能处于不稳定状态，建议重启 VNewCam。"
                        : "";
                    MessageBox.Show($"发生错误：{args.Exception.Message}{tail}", "VNewCam",
                                    MessageBoxButton.OK, MessageBoxImage.Error);
                }
                args.Handled = true;
            };

            base.OnStartup(e);
        }

        internal static bool IsAdministrator()
        {
            using var identity = WindowsIdentity.GetCurrent();
            var principal = new WindowsPrincipal(identity);
            return principal.IsInRole(WindowsBuiltInRole.Administrator);
        }

        // ================= 单实例 =================

        /// <summary>尝试取得单实例互斥量。已有实例在运行返回 false。</summary>
        private bool TryTakeSingleInstance()
        {
            try
            {
                var m = new Mutex(true, kSingleInstanceMutex, out bool createdNew);
                if (!createdNew)
                {
                    m.Dispose();
                    return false;
                }
                _instanceMutex = m;
                return true;
            }
            catch (Exception ex)
            {
                // 创建失败（极端情况如无权限）不该把用户挡在门外：记日志后放行。
                LogException(ex);
                return true;
            }
        }

        protected override void OnExit(ExitEventArgs e)
        {
            // 不显式 ReleaseMutex：退出时句柄关闭即自动释放互斥量。
            // ReleaseMutex 必须由拥有它的线程调用，这里线程不一定匹配，没必要冒险。
            _instanceMutex?.Dispose();
            _instanceMutex = null;
            base.OnExit(e);
        }

        /// <summary>把已经在运行的那个实例的窗口提到前台（代替弹一个"已在运行"的框）。</summary>
        private static void ActivateExistingInstance()
        {
            try
            {
                using var me = Process.GetCurrentProcess();
                foreach (var p in Process.GetProcessesByName(me.ProcessName))
                {
                    using var proc = p;
                    if (proc.Id == me.Id)
                        continue;
                    var h = proc.MainWindowHandle;
                    if (h == IntPtr.Zero)
                        continue;        // 还没建好主窗口的实例，跳过
                    ShowWindow(h, SW_RESTORE);      // 最小化的先还原
                    SetForegroundWindow(h);
                    return;
                }
            }
            catch (Exception ex)
            {
                LogException(ex);
            }
        }

        private const int SW_RESTORE = 9;

        [DllImport("user32.dll")]
        private static extern bool ShowWindow(IntPtr hWnd, int nCmdShow);

        [DllImport("user32.dll")]
        private static extern bool SetForegroundWindow(IntPtr hWnd);
    }
}
