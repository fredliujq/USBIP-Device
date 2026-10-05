using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.Linq;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using System.Collections.ObjectModel;
using System.IO;
using System.Text.Json.Nodes;
using System.Windows;
using System.Windows.Input;
using System.Windows.Threading;
using VNewCam.Services;

namespace VNewCam.ViewModels
{

    /// <summary>主窗口 VM：连接后台、驱动状态、摄像头列表。</summary>
    public sealed class MainViewModel : ObservableObject
    {
        private readonly IpcClient _ipc = new();
        private readonly Dispatcher _ui;
        private readonly DispatcherTimer _statusTimer;
        private bool _statusRefreshing;
        // 本 UI 拉起的后端进程句柄：启动超时/失败时由前端 Kill 掉，避免残留僵尸进程
        private System.Diagnostics.Process? _backendProc;
        // 是否成功从后端获取过驱动状态。查询失败（连上半死/残留后端实例、幽灵管道
        // 无响应）时保持 false：驱动列表为空不代表"未安装"，不得据此弹出"未安装驱动"提示。
        private bool _driverStateKnown;
        // UI 能接受的【最低】后端版本号。
        //
        // 原来是"必须完全相等"，等于把版本号硬编码了两份（后端 main.cpp 的 kVersion
        // 与这里）。任何一侧漏改，UI 就会反复杀掉【正常启动】的后端、最多重启 15 轮，
        // 最后报"VNewCamBackend.exe 启动超时"——真正的原因（版本不匹配）完全被掩盖，
        // 表现出来就是"越重启越起不来"。
        //
        // 改成"最低版本"后：后端版本号只需按语义化版本递增，UI 这边不用跟着改；
        // 只有比这更旧的实例才判为不兼容，并且直接报出两侧版本、不再循环重启。
        private const string MinBackendVersion = "0.1.8";

        // 最近一次版本校验失败的原因（null = 版本没问题）。用它区分"版本过旧"与
        // "连不上 / 无响应"：前者再重启多少次也不会变好，必须停下来告诉用户。
        private string? _versionMismatch;

        // 最近一次 ping 到的实际后端版本号（供"关于"页显示）
        private string? _backendVersion;

        public ObservableCollection<DriverVm> Drivers { get; } = new();
        public ObservableCollection<CameraItemVm> Cameras { get; } = new();
        public ObservableCollection<LogEntryVm> Logs { get; } = new();

        /// <summary>日志面板保留条数。必须 >= 后端 Log.h 的 kMaxLogs（200），
        /// 否则后端补发的历史日志会被前端截断（两处分属两个进程，无法共享常量）。</summary>
        private const int kMaxUiLogs = 500;

        public IpcClient Ipc => _ipc;

        private string _statusText = "正在连接后台...";
        public string StatusText
        {
            get => _statusText;
            set => Set(ref _statusText, value);
        }

        private bool _backendConnected;
        public bool BackendConnected
        {
            get => _backendConnected;
            set
            {
                if (Set(ref _backendConnected, value))
                    CommandManager.InvalidateRequerySuggested();
            }
        }

        // ---- 后台程序（VNewCamBackend.exe）运行状态 ----
        private bool _backendRunning;
        /// <summary>后台是否在运行：IPC 已连接 或 系统里存在 VNewCamBackend 进程。
        /// 每随状态轮询刷新，后台被外部杀掉时指示灯也能同步变红。</summary>
        public bool BackendRunning
        {
            get => _backendRunning;
            set
            {
                if (Set(ref _backendRunning, value))
                {
                    OnPropertyChanged(nameof(BackendButtonText));
                    OnPropertyChanged(nameof(BackendButtonIconGeom));
                    OnPropertyChanged(nameof(BackendStatusText));
                }
            }
        }

        /// <summary>工具条按钮文字：运行中显示"停止后台"，未运行显示"启动后台"。</summary>
        public string BackendButtonText => BackendRunning ? "停止后台" : "启动后台";

        // 工具条图标改用【矢量图形】，不再用 Segoe MDL2 Assets 字形：
        // 那个字体是 Win10 才有的，Win7 上整排图标会全部空白（同 MainWindow.xaml 里的按钮图标）。
        private static readonly System.Windows.Media.Geometry PlayIconGeom =
            System.Windows.Media.Geometry.Parse("M8,5.14 L8,19.14 L19,12.14 Z");
        private static readonly System.Windows.Media.Geometry StopIconGeom =
            System.Windows.Media.Geometry.Parse("M18,18 L6,18 L6,6 L18,6 Z");

        /// <summary>工具条按钮图标（矢量）：运行中 = 停止（方块），未运行 = 播放（三角）。</summary>
        public System.Windows.Media.Geometry BackendButtonIconGeom =>
            BackendRunning ? StopIconGeom : PlayIconGeom;

        /// <summary>工具条最右侧状态文字。</summary>
        public string BackendStatusText => BackendRunning ? "后台运行中" : "后台未运行";

        public RelayCommand RefreshDriversCommand { get; }
        public RelayCommand RefreshCamerasCommand { get; }
        public RelayCommand RemoveCameraCommand { get; }
        public RelayCommand AttachCameraCommand { get; }
        public RelayCommand DetachCameraCommand { get; }
        public RelayCommand EditCameraCommand { get; }
        public RelayCommand AddCameraCommand { get; }
        public RelayCommand AddMicCommand { get; }
        public RelayCommand OpenSettingsCommand { get; }
        public RelayCommand OpenDriverManagerCommand { get; }
        public RelayCommand AboutCommand { get; }
        public RelayCommand ClearLogsCommand { get; }
        public RelayCommand ToggleBackendCommand { get; }

        /// <summary>窗口订阅，弹出对应对话框。</summary>
        public event Action? AddCameraRequested;
        /// <summary>添加麦克风：窗口订阅后弹出"添加麦克风"对话框。</summary>
        public event Action? AddMicRequested;
        public event Action? OpenSettingsRequested;
        public event Action? OpenDriverManagerRequested;
        /// <summary>打开设置窗口的"关于本项目"页。</summary>
        public event Action? AboutRequested;

        /// <summary>后台版本号文本，供"关于本项目"页显示。
        /// 显示【实际连上的】后端版本，而不是 UI 自己硬编码的那个最低版本 ——
        /// 旧实现显示的是硬编码值，后端换版本后这里显示的还是旧号，等于骗人。</summary>
        public string BackendVersionText => "VNewCamBackend v" + (_backendVersion ?? "未知（未连接）");
        /// <summary>编辑摄像头：窗口订阅后弹出"编辑摄像头"对话框。</summary>
        public event Action<CameraItemVm>? EditCameraRequested;
        /// <summary>驱动安装/卸载进度：(id, step, total, desc)。驱动管理对话框订阅用于推进进度条。
        /// 安装流程含 3s + 10s 固定等待，不上报的话 UI 会长时间停在"正在安装"像卡死。</summary>
        public event Action<string, int, int, string>? DriverProgress;

        /// <summary>麦克风音量被外部（Windows 音量滑块）改动：(id)。
        /// 窗口订阅它清掉"上次下发的值"记录 —— 否则用户把界面滑块拖回系统设过的那个值时，
        /// 会被去重逻辑跳过，界面显示与实际增益对不上。
        /// 注：拖动产生的【高频改动已由设备库内合并】（约 150ms 一次），界面不必再节流。</summary>
        public event Action<int>? MicVolumeChangedExternally;

        public MainViewModel(Dispatcher uiDispatcher)
        {
            _ui = uiDispatcher;

            // 事件驱动：后台主动推送摄像头/驱动/日志变化，不再定时轮询
            _ipc.EventReceived += OnEvent;
            _ipc.Disconnected += OnDisconnected;

            RefreshDriversCommand = new RelayCommand(_ => _ = RefreshDriversCommandAsync());
            RefreshCamerasCommand = new RelayCommand(_ => _ = RefreshCamerasCommandAsync());
            ClearLogsCommand = new RelayCommand(_ => Logs.Clear());
            RemoveCameraCommand = new RelayCommand(p => _ = RemoveCameraAsync(p), p => p is int);
            AttachCameraCommand = new RelayCommand(p => _ = AttachCameraAsync(p, true), p => p is int);
            DetachCameraCommand = new RelayCommand(p => _ = AttachCameraAsync(p, false), p => p is int);
            AddCameraCommand = new RelayCommand(_ => AddCameraRequested?.Invoke());
            AddMicCommand = new RelayCommand(_ => AddMicRequested?.Invoke());
            EditCameraCommand = new RelayCommand(p =>
            {
                if (p is CameraItemVm c)
                    EditCameraRequested?.Invoke(c);
            }, p => p is CameraItemVm);
            OpenSettingsCommand = new RelayCommand(_ => OpenSettingsRequested?.Invoke());
            OpenDriverManagerCommand = new RelayCommand(_ => OpenDriverManagerRequested?.Invoke());
            ToggleBackendCommand = new RelayCommand(_ => _ = ToggleBackendAsync());
            // "关于"改为打开设置窗口的"关于本项目"页：原先弹一个 MessageBox，
            // 里面的版本还是写死的 0.1.0，跟实际版本对不上。
            AboutCommand = new RelayCommand(_ => AboutRequested?.Invoke());

            // 播放状态轮询：streaming 由 usbvideo/相机应用触发（VS_COMMIT SET_CUR），
            // 后端不会主动广播该变化，需轻量轮询 listCameras 刷新状态列。
            // ApplyCameras 是差量更新（只改 Status 字段），不会导致列表闪烁。
            _statusTimer = new DispatcherTimer { Interval = TimeSpan.FromSeconds(1) };
            _statusTimer.Tick += async (_, _) =>
            {
                // 后台运行指示每拍刷新：被外部杀掉/本 UI 停掉时指示灯同步变红
                UpdateBackendRunning();
                if (_statusRefreshing || !_ipc.IsConnected)
                    return;
                _statusRefreshing = true;
                try
                {
                    await RefreshCamerasAsync();
                }
                catch (Exception ex)
                {
                    // 轮询失败只记录不弹窗：这类异常会被 1s 定时器反复触发，
                    // 若放任抛到全局会堆叠出一屏错误对话框。
                    App.LogException(ex);
                }
                finally
                {
                    _statusRefreshing = false;
                }
            };
            _statusTimer.Start();
        }

        /// <summary>同步快速连接（手动刷新用）：尝试连接，失败拉起后端再试一次。
        /// 后端启动有超时（约 3 秒），超时则前端直接 Kill 后端进程，不残留僵尸。</summary>
        public bool EnsureBackend()
        {
            if (_ipc.IsConnected)
                return true;
            if (_ipc.Connect(1500))
            {
                OnConnected();
                return true;
            }
            TryStartBackend();
            if (_ipc.Connect(1500))
            {
                OnConnected();
                return true;
            }
            KillBackend();
            StatusText = "无法连接后台进程（VNewCamBackend.exe 启动超时，已结束）";
            return false;
        }

        /// <summary>校验已连接的后端是否为预期版本。旧版/残留实例（含"exe 文件已换新但进程
        /// 内存仍是旧代码"）返回旧版本号或无法响应 ping，一律视为需重启。ping 超时 3 秒，
        /// 旧后端无 ping handler 时也会超时返回 null（同样判定需重启）。</summary>
        public async Task<bool> VerifyBackendAsync()
        {
            var version = await _ipc.PingAsync(3000);
            if (version is null)
            {
                _versionMismatch = null;
                StatusText = "后端无响应，版本校验失败（正在重启后台…）";
                return false;
            }
            if (CompareVersion(version, MinBackendVersion) < 0)
            {
                _versionMismatch = $"后端 {version} < 本程序要求的最低版本 {MinBackendVersion}";
                StatusText = $"后端版本过旧（{_versionMismatch}）";
                return false;
            }
            _versionMismatch = null;
            _backendVersion = version;
            return true;
        }

        /// <summary>比较点分版本号：a&lt;b 返回 -1，相等 0，a&gt;b 返回 1。
        /// 非数字段按 0 处理，段数不等时短的一侧补 0（"0.1" 与 "0.1.0" 视为相等）。</summary>
        private static int CompareVersion(string? a, string? b)
        {
            var pa = (a ?? string.Empty).Split('.');
            var pb = (b ?? string.Empty).Split('.');
            for (int i = 0; i < Math.Max(pa.Length, pb.Length); i++)
            {
                int va = i < pa.Length && int.TryParse(pa[i], out var x) ? x : 0;
                int vb = i < pb.Length && int.TryParse(pb[i], out var y) ? y : 0;
                if (va != vb)
                    return va < vb ? -1 : 1;
            }
            return 0;
        }

        /// <summary>启动用连接：连上后校验后端版本。版本不符或连不上时清掉所有后端进程
        /// （残留/旧代码实例、幽灵管道）再启动干净的。解决"连到旧代码实例导致驱动状态
        /// 误判"问题（文件已替换成新版但运行中的进程未重启，仍在跑旧代码）。</summary>
        public async Task<bool> EnsureBackendAsync()
        {
            // 已连上/能连上：先校验版本，不符则断开，进入清场重启流程。
            if (_ipc.IsConnected || EnsureBackend())
            {
                if (await VerifyBackendAsync())
                    return true;
                _ipc.ResetConnection();
            }
            // 到此说明：连不上 或 连上但版本不符。清掉所有 VNewCamBackend 进程再启动干净的。
            KillAllBackends();
            TryStartBackend();
            for (int i = 0; i < 15 && !_ipc.IsConnected; i++)
            {
                await Task.Delay(1000);
                if (await Task.Run(() => _ipc.Connect(1000)))
                {
                    OnConnected();
                    if (await VerifyBackendAsync())
                        return true;
                    if (_versionMismatch is not null)
                    {
                        // 版本过旧时杀掉重拉也换不出新版本（磁盘上的 exe 就是旧的），
                        // 再循环只会反复杀进程 —— 停下来把两侧版本说清楚。
                        StatusText = $"后端版本不兼容（{_versionMismatch}），请更新 VNewCamBackend.exe";
                        return false;
                    }
                    // 连上但无响应：断开，杀光再拉起重试
                    _ipc.ResetConnection();
                    KillAllBackends();
                    TryStartBackend();
                    continue;
                }
                // 后端进程已退出（启动即崩溃）就不空等，直接判失败
                if (_backendProc is { HasExited: true })
                    break;
            }
            KillBackend();
            StatusText = "无法连接后台进程（VNewCamBackend.exe 启动超时，已结束）";
            return false;
        }

        /// <summary>强制重启后端：杀光所有 VNewCamBackend（含残留/半死/旧代码实例、幽灵管道），
        /// 断开当前连接，从本 UI 目录拉起干净实例再连接，并校验版本。用于"连上后端但命令
        /// 无响应/版本不符"的自我恢复——避免把查询失败误显示为"驱动未安装"。</summary>
        public async Task<bool> RestartBackendAsync()
        {
            KillAllBackends();
            _ipc.ResetConnection();
            await Task.Delay(300);
            TryStartBackend();
            for (int i = 0; i < 15 && !_ipc.IsConnected; i++)
            {
                await Task.Delay(1000);
                if (await Task.Run(() => _ipc.Connect(1000)))
                {
                    OnConnected();
                    if (await VerifyBackendAsync())
                        return true;
                    if (_versionMismatch is not null)
                    {
                        StatusText = $"后端版本不兼容（{_versionMismatch}），请更新 VNewCamBackend.exe";
                        return false;
                    }
                    _ipc.ResetConnection();
                    KillAllBackends();
                    TryStartBackend();
                    continue;
                }
                if (_backendProc is { HasExited: true })
                    break;
            }
            KillBackend();
            StatusText = "无法连接后台进程（VNewCamBackend.exe 启动超时，已结束）";
            return false;
        }

        private void TryStartBackend()
        {
            var exe = Path.Combine(AppContext.BaseDirectory, "VNewCamBackend.exe");
            if (!File.Exists(exe))
                return;
            try
            {
                // 已拉起且存活则复用，避免重复启动多个后端实例抢同一管道
                if (_backendProc is { HasExited: false })
                    return;
                _backendProc = System.Diagnostics.Process.Start(
                    new System.Diagnostics.ProcessStartInfo(exe) { UseShellExecute = false });
            }
            catch (Exception)
            {
                _backendProc = null;
            }
        }

        /// <summary>前端主动结束后端进程（启动超时/启动失败时调用）。</summary>
        private void KillBackend()
        {
            try
            {
                if (_backendProc is { HasExited: false })
                    Compat.KillTree(_backendProc);   // net48 无 Kill(bool)：走 Compat 兼容层
            }
            catch (Exception)
            {
            }
            finally
            {
                _backendProc?.Dispose();
                _backendProc = null;
            }
        }

        /// <summary>清理 VNewCamBackend 进程，用于启动失败时清场，避免残留互斥 /
        /// 幽灵管道阻塞后续连接。
        ///
        /// 【只杀本安装目录下的那一个】旧实现按进程名无差别 kill，会把别的会话 /
        /// 别的目录里正在正常服务的后端一起杀掉（对方表现为"后端突然消失"，VNC-30）。
        /// 现在按 exe 路径比对；路径读不出来时（权限/已退出）才回退到按名字清理，
        /// 并记一条日志说明原因。</summary>
        private void KillAllBackends()
        {
            string mine;
            try
            {
                mine = Path.GetFullPath(Path.Combine(AppContext.BaseDirectory, "VNewCamBackend.exe"));
            }
            catch (Exception)
            {
                mine = "";
            }

            try
            {
                foreach (var p in System.Diagnostics.Process.GetProcessesByName("VNewCamBackend"))
                {
                    using var proc = p;
                    if (!IsSameBackend(proc, mine))
                        continue;
                    try { Compat.KillTree(proc); }
                    catch { }
                    try { proc.WaitForExit(2000); }
                    catch { }
                }
            }
            catch (Exception ex)
            {
                App.LogException(ex);
            }
            _backendProc?.Dispose();
            _backendProc = null;
        }

        /// <summary>判断某个后端进程是否属于本安装目录。路径无法获取时放行
        /// （宁可多杀一个自己目录下的，也不要因为读不到路径就永远清不干净）。</summary>
        private static bool IsSameBackend(System.Diagnostics.Process p, string mine)
        {
            if (string.IsNullOrEmpty(mine))
                return true;
            try
            {
                var path = p.MainModule?.FileName;
                if (string.IsNullOrEmpty(path))
                    return true;
                return string.Equals(Path.GetFullPath(path), mine, StringComparison.OrdinalIgnoreCase);
            }
            catch (Exception)
            {
                // 取不到模块路径（权限/跨会话）：放行并记日志，避免卡住清场
                App.LogException(new InvalidOperationException(
                    $"无法读取后端进程 {p.Id} 的路径，按同名处理"));
                return true;
            }
        }

        private void OnConnected()
        {
            BackendConnected = true;
            StatusText = "已连接后台";
            UpdateBackendRunning(force: true);
        }

        // ------------------------------------------------------------------
        // 后台程序启停（工具条按钮 + 最右侧运行指示灯）
        // ------------------------------------------------------------------

        // 进程快照的节流状态：GetProcessesByName 要枚举系统里全部进程，而定时器
        // 每秒都会调一次 UpdateBackendRunning —— 只为判断"后台是否还活着"不值得。
        private long _lastProcCheckMs;
        private bool _lastProcAlive;

        /// <summary>依据"IPC 已连接 或 进程仍在"刷新运行指示。后台被外部杀掉、
        /// 或本 UI 自己停掉时，指示灯都会同步。
        ///
        /// <paramref name="force"/> 为真时强制查一次进程（状态刚发生变化时用，
        /// 否则可能沿用最多 3 秒前的缓存结果）。</summary>
        public void UpdateBackendRunning(bool force = false)
        {
            // IPC 连着 = 后台一定在跑，此时完全不必去查进程列表（绝大多数拍子走这条）
            if (_ipc.IsConnected)
            {
                BackendRunning = true;
                return;
            }
            long now = Compat.NowMs;   // 等价 Environment.TickCount64（net48 没有）
            if (!force && now - _lastProcCheckMs < 3000)
            {
                BackendRunning = _lastProcAlive;
                return;
            }
            _lastProcCheckMs = now;
            bool procAlive = false;
            try
            {
                procAlive = System.Diagnostics.Process.GetProcessesByName("VNewCamBackend").Length > 0;
            }
            catch
            {
                // 取进程列表失败（权限等）：退化为只看 IPC 连接状态
            }
            _lastProcAlive = procAlive;
            BackendRunning = procAlive;
        }

        /// <summary>工具条按钮：运行中 -> 停止；未运行 -> 启动。</summary>
        private async Task ToggleBackendAsync()
        {
            if (BackendRunning)
            {
                await StopBackendAsync();
                return;
            }
            StatusText = "正在启动后台…";
            if (!await EnsureBackendAsync())
            {
                UpdateBackendRunning(force: true);
                return;
            }
            await RefreshDriversAsync();
            await RefreshCamerasAsync();
            UpdateBackendRunning(force: true);
        }

        /// <summary>停止后台：先发 shutdown 请后台自己退出（让它有机会同步卸载摄像头，
        /// 不留残留 PDO），超时未退出才回落强杀。</summary>
        public async Task StopBackendAsync()
        {
            if (_ipc.IsConnected)
            {
                try { await _ipc.SendAsync("shutdown", null, 1000); }
                catch
                {
                    // 后台可能正在退出，管道断开属预期，不影响下面的等待
                }

                if (await WaitBackendExitAsync(5000))
                {
                    _ipc.ResetConnection();
                    BackendConnected = false;
                    // 优雅退出：后台已经同步卸完了摄像头，这里 idle 是真实状态
                    MarkCamerasStatus("idle");
                    try { _backendProc?.Dispose(); } catch { }
                    _backendProc = null;
                    StatusText = "后台已停止（正常退出）";
                    UpdateBackendRunning(force: true);
                    return;
                }
                // 请求已发出但进程仍在：说明后台卡住或已半死，交给下面的强杀
            }

            KillAllBackends();
            _ipc.ResetConnection();
            BackendConnected = false;
            // 强杀：TerminateProcess 下后台没机会卸载，真实状态无从得知
            MarkCamerasStatus("unknown");
            StatusText = "后台已停止";
            UpdateBackendRunning(force: true);
        }

        /// <summary>等待所有 VNewCamBackend 进程消失。按进程名判断而不是只等
        /// <c>_backendProc</c>：后台也可能由别的 UI / 脚本拉起。</summary>
        private static async Task<bool> WaitBackendExitAsync(int timeoutMs)
        {
            var deadline = Compat.NowMs + timeoutMs;
            while (Compat.NowMs < deadline)
            {
                bool alive;
                try
                {
                    alive = System.Diagnostics.Process.GetProcessesByName("VNewCamBackend").Length > 0;
                }
                catch
                {
                    alive = false;   // 取进程列表失败（权限等）：视为已退出
                }
                if (!alive)
                    return true;
                await Task.Delay(200);
            }
            return false;
        }

        /// <summary>手动刷新前自动重连（后台被杀后可恢复）。查询失败多半是连到了旧代码/
        /// 半死实例，自动重启后端再试，避免把"查询失败"误显示为"驱动未安装"。</summary>
        private async Task RefreshDriversCommandAsync()
        {
            if (!_ipc.IsConnected && !EnsureBackend())
                return;
            if (await RefreshDriversAsync())
                return;
            if (BackendConnected)
            {
                StatusText = "驱动状态获取失败，正在重启后台重试…";
                await RestartBackendAsync();
                await RefreshDriversAsync();
            }
        }

        private async Task RefreshCamerasCommandAsync()
        {
            if (!_ipc.IsConnected && !EnsureBackend())
                return;
            await RefreshCamerasAsync();
        }

        /// <summary>是否已从后端成功取得过驱动状态（false = 查询失败/后台异常，不能断言"未安装"）。</summary>
        public bool DriverStateKnown => _driverStateKnown;

        public async Task<bool> RefreshDriversAsync()
        {
            var resp = await _ipc.SendAsync("queryDrivers");
            if (resp is null)
                return false;
            if (resp["result"]?["drivers"] is JsonArray arr)
            {
                ApplyDrivers(arr);
                _driverStateKnown = true;
                return true;
            }
            // 有响应但结构不符（可能连上了行为不同的旧版后端）：视为状态未知
            return false;
        }

        public async Task<bool> RefreshCamerasAsync()
        {
            var resp = await _ipc.SendAsync("listCameras");
            if (resp is null)
                return false;
            if (resp["result"]?["cameras"] is not JsonArray arr)
                return false;
            ApplyCameras(arr);
            return true;
        }

        /// <summary>应用驱动列表（手动刷新/事件共用）。</summary>
        private void ApplyDrivers(JsonArray arr)
        {
            Drivers.Clear();
            foreach (var d in arr)
            {
                if (d is not JsonObject o)
                    continue;
                var id = (string)o["id"]!;
                Drivers.Add(new DriverVm
                {
                    Id = id,
                    Name = (string?)o["name"] ?? "",
                    Installed = (bool)(o["installed"] ?? false),
                    Running = (bool)(o["running"] ?? false),
                });
            }
            UpdateCameraUsability();
        }

        /// <summary>根据驱动安装状态刷新摄像头可用性：
        /// 本地摄像头需本机安装 VCamBus 驱动，未安装驱动时禁止挂载；网络摄像头恒可用。
        ///
        /// 【重要】驱动状态未知（还没查到过 / 列表为空 / 查询失败）时保持原状，不做
        /// 全量禁用：用户反馈过"改完一个摄像头参数后所有加载按钮一起变灰不能按"，
        /// 只要有一次空/失败的驱动状态，旧逻辑就会把全部本地摄像头判成不可用。</summary>
        private void UpdateCameraUsability()
        {
            bool any = AnyDriverInstalled;
            // 状态未知：直接返回，保留各摄像头当前可用性
            if (!any && (Drivers.Count == 0 || !_driverStateKnown))
                return;

            foreach (var c in Cameras)
                // 本地摄像头与纯麦克风都挂在 VCamBus 上，都要本机驱动；网络摄像头不需要。
                c.CanUse = (c.Type != "local" && c.Type != "mic") || any;
        }

        /// <summary>组装"本摄像头编码参数"片段（-1 = 跟随全局设置）。</summary>
        private static JsonObject CamCodecJson(int mjpegQuality, int h264Crf, int h264BrKbps)
            => new()
            {
                ["mjpegQuality"] = mjpegQuality,
                ["h264Crf"] = h264Crf,
                ["h264BrKbps"] = h264BrKbps,
            };

        /// <summary>读取摄像头自带的编码参数（-1 = 跟随全局设置）。</summary>
        private static void ApplyCamCodec(CameraItemVm vm, JsonObject o)
        {
            if (o["codec"] is not JsonObject cc)
                return;
            vm.MjpegQuality = (int)(cc["mjpegQuality"] ?? -1);
            vm.H264Crf      = (int)(cc["h264Crf"] ?? -1);
            vm.H264BrKbps   = (int)(cc["h264BrKbps"] ?? -1);
        }

        /// <summary>增量更新摄像头列表：只更新状态字段，不重建列表（避免选中/滚动闪烁）。</summary>
        private void ApplyCameras(JsonArray arr)
        {
            var seen = new HashSet<int>();
            foreach (var c in arr)
            {
                if (c is not JsonObject o)
                    continue;
                int id = (int)o["id"]!;
                seen.Add(id);
                var existing = Cameras.FirstOrDefault(x => x.Id == id);
                if (existing is not null)
                {
                    // 编辑摄像头后 id 不变、列表项不重建：必须把全部参数同步过来，
                    // 否则名称/分辨率/视频文件等一直显示编辑前的旧值（"文件明明存在
                    // 却仍显示不可用"就是漏了 VideoPath）。
                    existing.Type       = (string?)o["type"] ?? existing.Type;
                    existing.Name       = (string?)o["name"] ?? existing.Name;
                    existing.Width      = (int)(o["width"] ?? existing.Width);
                    existing.Height     = (int)(o["height"] ?? existing.Height);
                    existing.Fps        = (int)(o["fps"] ?? existing.Fps);
                    existing.Format     = (string?)o["format"] ?? existing.Format;
                    existing.UsbVersion = (string?)o["usbVersion"] ?? existing.UsbVersion;
                    existing.UvcVersion = (string?)o["uvcVersion"] ?? existing.UvcVersion;
                    existing.Driver     = (string?)o["driver"] ?? existing.Driver;
                    existing.VideoPaths = ParseVideoPaths(o);
                    ApplyCamCodec(existing, o);
                    // 虚拟麦克风（UAC）：是否启用 + 采样率 / 声道
                    existing.AudioEnabled  = (bool)(o["audioEnabled"] ?? false);
                    existing.AudioRate     = (int)(o["audioRate"] ?? 48000);
                    existing.AudioChannels = (int)(o["audioChannels"] ?? 1);
                    // 音量【不回填】：音量只在列表项创建时从后端取一次初值，之后归
                    // UI 所有 —— 若轮询回填，滑块绑定值一变就触发 ValueChanged，
                    // 又把回填值（用户拖动前的旧值）原样发回去，日志永远 100%。
                    // 持久化由后端负责，重启后新列表项自然取到保存值。
                    // 设备 GUID：后端没回传时保留列表项已有的（编辑后不丢）
                    existing.VideoGuid = (string?)o["videoGuid"] ?? existing.VideoGuid;
                    existing.AudioGuid = (string?)o["audioGuid"] ?? existing.AudioGuid;
                    // 纯麦克风的音源文件：后端没回传该键时保留列表项已有的（编辑后不丢）
                    existing.AudioFile = (string?)o["audioFile"] ?? existing.AudioFile;
                    existing.Status = (string?)o["status"] ?? "idle";
                    // 网络模式客户端 attach/detach 状态（本地模式默认 true 无影响）
                    existing.ClientConnected = (bool)(o["clientConnected"] ?? true);
                    // 重算"视频文件是否存在 -> 不可用"：文件可能被运行期删掉/改名，
                    // 而 Status 未变不会触发通知，这里显式刷一次。
                    existing.RefreshStatus();
                    continue;
                }
                Cameras.Add(new CameraItemVm
                {
                    Id = id,
                    Type = (string?)o["type"] ?? "",
                    Name = (string?)o["name"] ?? "",
                    Width = (int)(o["width"] ?? 640),
                    Height = (int)(o["height"] ?? 480),
                    Fps = (int)(o["fps"] ?? 30),
                    Format = (string?)o["format"] ?? "yuy2",
                    UsbVersion = (string?)o["usbVersion"] ?? "",
                    UvcVersion = (string?)o["uvcVersion"] ?? "",
                    Driver = (string?)o["driver"] ?? "auto",
                    VideoPaths = ParseVideoPaths(o),
                    AudioEnabled = (bool)(o["audioEnabled"] ?? false),
                    AudioRate = (int)(o["audioRate"] ?? 48000),
                    AudioChannels = (int)(o["audioChannels"] ?? 1),
                    AudioVolume = (int)(o["audioVolume"] ?? 100),
                    VideoGuid = (string?)o["videoGuid"] ?? "",
                    AudioGuid = (string?)o["audioGuid"] ?? "",
                    AudioFile = (string?)o["audioFile"] ?? "",
                    Status = (string?)o["status"] ?? "idle",
                    ClientConnected = (bool)(o["clientConnected"] ?? true),
                });
                ApplyCamCodec(Cameras[Cameras.Count - 1], o);   // net48 无 ^1 索引
            }
            // 移除后端已删除的项
            for (int i = Cameras.Count - 1; i >= 0; i--)
            {
                if (!seen.Contains(Cameras[i].Id))
                    Cameras.RemoveAt(i);
            }
            // 新添加的摄像头也要按驱动状态刷新可用性
            UpdateCameraUsability();
        }

        /// <summary>从摄像头 JSON 取视频文件播放列表。
        /// 新后端给的是 videoPaths（数组，顺序即播放顺序）；旧后端只有 videoPath
        /// 单值时按"只有一个元素"处理。空列表 = 彩条。</summary>
        private static List<string> ParseVideoPaths(JsonObject o)
        {
            var list = new List<string>();
            if (o["videoPaths"] is JsonArray arr)
            {
                foreach (var v in arr)
                {
                    var s = (string?)v;
                    if (!string.IsNullOrEmpty(s))
                        list.Add(s!);        // IsNullOrEmpty 不做非空收窄，这里已确保非空
                }
            }
            if (list.Count == 0)
            {
                var one = (string?)o["videoPath"];
                if (!string.IsNullOrEmpty(one))
                    list.Add(one!);          // 同上
            }
            return list;
        }

        /// <summary>播放列表 -> JSON 数组（顺序必须保持：它就是播放顺序）。</summary>
        private static JsonArray VideoPathsJson(IReadOnlyList<string> paths)
        {
            var arr = new JsonArray();
            foreach (var p in paths)
                if (!string.IsNullOrWhiteSpace(p))
                    arr.Add(p);
            return arr;
        }

        /// <summary>新增摄像头。
        /// mjpegQuality / h264Crf / h264BrKbps 是本摄像头【独立】的编码参数，
        /// 传 -1 表示跟随全局（设置 → 编解码参数）。</summary>
        public async Task<int> AddCameraAsync(string type, string name, int w, int h, int fps,
                                              IReadOnlyList<string> videoPaths, string format,
                                              string usbVersion, string uvcVersion,
                                              string driver = "auto",
                                              int mjpegQuality = -1, int h264Crf = -1,
                                              int h264BrKbps = -1,
                                              bool audioEnabled = false, int audioRate = 48000,
                                              int audioChannels = 1, int audioVolume = 100,
                                              string videoGuid = "", string audioGuid = "",
                                              string audioFile = "")
        {
            // 连接断开时先自动重连（含清理残留后端进程再重启），避免"后台不可用"
            if (!_ipc.IsConnected && !await EnsureBackendAsync())
                return -1;
            var prms = new JsonObject
            {
                ["type"] = type,
                ["name"] = name,
                ["width"] = w,
                ["height"] = h,
                ["fps"] = fps,
                ["videoPaths"] = VideoPathsJson(videoPaths),
                ["format"] = format,
                ["usbVersion"] = usbVersion,
                ["uvcVersion"] = uvcVersion,
                ["driver"] = driver,
                ["codec"] = CamCodecJson(mjpegQuality, h264Crf, h264BrKbps),
                // 虚拟麦克风（UAC，可选）：文件含音轨且用户勾选"是否添加声音"时才为 true。
                // 后端据此在挂载时额外挂一台 CC20 音频设备。
                ["audioEnabled"] = audioEnabled,
                ["audioRate"] = audioRate,
                ["audioChannels"] = audioChannels,
                ["audioVolume"] = audioVolume,
                // 设备 GUID（添加配置时生成、长期固定）：视频设备（CC10）一个；启用
                // 麦克风时音频设备（CC20）再一个，两者不共用。后端持久化后，ATTACH 时
                // 把它当实例 ID 下发给驱动 —— 重插/改配置都被认作同一台设备。
                ["videoGuid"] = videoGuid,
                ["audioGuid"] = audioGuid,
                // 纯麦克风（type=mic）的音源文件：空 = 后端新麦克风库内的合成音
                ["audioFile"] = audioFile,
            };
            var resp = await _ipc.SendAsync("addCamera", prms);
            return resp?["result"]?["id"]?.GetValue<int>() ?? -1;
        }

        /// <summary>编辑已有摄像头参数。后端会把已挂载的先卸载、改完按新参数重新挂载。
        ///
        /// 超时给 20 秒：编辑已挂载的摄像头要走"卸载 -> PnP 摘设备 -> 用新参数重新挂载"，
        /// 比普通命令慢得多。早期用默认 5 秒，慢一点就返回 null 被当成"保存失败"，
        /// 弹出模态错误框把主窗口整片禁用（表现为"操作列按钮全灰、一个都按不了"）。</summary>
        public async Task<(bool ok, string error)> UpdateCameraAsync(int id, string type, string name,
                                                                    int w, int h, int fps,
                                                                    IReadOnlyList<string> videoPaths,
                                                                    string format,
                                                                    string usbVersion, string uvcVersion,
                                                                    string driver,
                                                                    int mjpegQuality = -1,
                                                                    int h264Crf = -1,
                                                                    int h264BrKbps = -1,
                                                                    bool audioEnabled = false,
                                                                    int audioRate = 48000,
                                                                    int audioChannels = 1,
                                                                    int audioVolume = 100,
                                                                    string videoGuid = "",
                                                                    string audioGuid = "",
                                                                    string audioFile = "")
        {
            // 连接断开时先自动重连（含清理残留后端进程再重启）
            if (!_ipc.IsConnected && !await EnsureBackendAsync())
                return (false, "后台不可用");
            var prms = new JsonObject
            {
                ["id"] = id,
                ["type"] = type,
                ["name"] = name,
                ["width"] = w,
                ["height"] = h,
                ["fps"] = fps,
                ["videoPaths"] = VideoPathsJson(videoPaths),
                ["format"] = format,
                ["usbVersion"] = usbVersion,
                ["uvcVersion"] = uvcVersion,
                ["driver"] = driver,
                ["codec"] = CamCodecJson(mjpegQuality, h264Crf, h264BrKbps),
                // 虚拟麦克风（UAC）：是否启用 / 采样率 / 声道 / 音量。
                ["audioEnabled"] = audioEnabled,
                ["audioRate"] = audioRate,
                ["audioChannels"] = audioChannels,
                ["audioVolume"] = audioVolume,
                // 设备 GUID：【改配置不变】—— 沿用该摄像头原本的 GUID 原样回传；
                // 视频 GUID 恒有，音频 GUID 仅在启用麦克风时非空（首启用时生成）。
                ["videoGuid"] = videoGuid,
                ["audioGuid"] = audioGuid,
                // 纯麦克风的音源文件：空串是【有意义的值】（改回库内合成音），照发
                ["audioFile"] = audioFile,
            };
            var resp = await _ipc.SendAsync("updateCamera", prms, 20000);
            if (resp is null)
                return (false, "后台 20 秒无响应（参数可能已生效，请点刷新确认）");
            // 失败形如 {"ok":false,"error":"..."} 或 {"result":{...},"error":"..."}
            var errNode = resp["error"] ?? resp["result"]?["error"];
            if (errNode is not null)
                return (false, (string?)errNode ?? "参数无效");
            await RefreshCamerasAsync();
            return (true, "");
        }

        /// <summary>手动调节虚拟麦克风音量（0..100）。与 SetCameraPlaylistAsync 同语义：
        /// 已挂载时也能改 —— 库内增益立即生效，不用卸载重挂；后端同时持久化，
        /// 重挂后仍是这个值。拖动滑块停手后调用（有防抖，见 MainWindow）。</summary>
        public async Task<bool> SetMicVolumeAsync(int id, int volume)
        {
            if (!_ipc.IsConnected && !await EnsureBackendAsync())
                return false;
            var resp = await _ipc.SendAsync("setMicVolume",
                new JsonObject { ["id"] = id, ["volume"] = volume }, 8000);
            return resp is not null;
        }

        /// <summary>只改某个摄像头的视频文件播放列表（换文件 / 调顺序）。
        ///
        /// 与 UpdateCameraAsync 的关键区别：<b>已挂载的摄像头也能改</b>。分辨率/格式是
        /// 挂载时写进 UVC 描述符的、运行期改不了，所以那几项必须"先卸载再编辑"；而
        /// 视频文件列表不需要重挂 —— 推流库支持运行期热替换，新列表从下一个文件边界
        /// 生效（当前文件播完才换），所以主列表里双击任意一行都能立刻改。
        /// </summary>
        public async Task<(bool ok, string error)> SetCameraPlaylistAsync(
            int id, IReadOnlyList<string> videoPaths)
        {
            if (!_ipc.IsConnected && !await EnsureBackendAsync())
                return (false, "后台不可用");
            var prms = new JsonObject
            {
                ["id"] = id,
                ["videoPaths"] = VideoPathsJson(videoPaths),
            };
            var resp = await _ipc.SendAsync("setCameraPlaylist", prms, 10000);
            if (resp is null)
                return (false, "后台无响应");
            var errNode = resp["error"] ?? resp["result"]?["error"];
            if (errNode is not null)
                return (false, (string?)errNode ?? "保存失败");
            await RefreshCamerasAsync();
            return (true, "");
        }

        /// <summary>探测视频文件（参考 VCamLocalGUI probeVideo）：返回宽、高、帧率、编码格式，
        /// 以及音频流信息（HasAudio + 真实采样率/声道）。无法识别返回 null。
        /// HasAudio 供"添加摄像头"决定是否出现"是否添加声音"勾选框；AudioRate/AudioChannels
        /// 由对话框自动填进麦克风配置 —— 与文件一致可避免运行期重采样（音视频不同步
        /// 的主因之一）。后端未提供这些字段时按"无音频"处理（不显示麦克风卡）。</summary>
        public async Task<(int Width, int Height, double Fps, string Format,
                            bool HasAudio, int AudioRate, int AudioChannels)?> ProbeVideoAsync(string path)
        {
            // 连接断开时先自动重连，避免弹"无法识别该视频文件"（实际是没连上后端）
            if (!_ipc.IsConnected && !await EnsureBackendAsync())
                return null;
            var resp = await _ipc.SendAsync("probeVideo", new JsonObject { ["path"] = path }, 15000);
            var r = resp?["result"] as JsonObject;
            if (r is null)
                return null;
            int w = (int)(r["width"] ?? 0);
            int h = (int)(r["height"] ?? 0);
            if (w <= 0 || h <= 0)
                return null;
            double fps = 0;
            if (r["fps"] is JsonValue fv)
                fps = fv.GetValue<double>();
            string fmt = (string?)r["format"] ?? "";
            bool hasAudio = (bool)(r["hasAudio"] ?? false);
            int audioRate = (int)(r["audioRate"] ?? 0);
            int audioCh = (int)(r["audioChannels"] ?? 0);
            return (w, h, fps, fmt, hasAudio, audioRate, audioCh);
        }

        /// <summary>探测音频文件（添加麦克风用）：走后端新麦克风库的只读探测
        /// （VCamMicDevProbeFile —— 只读容器 / 流信息，不建解码器，很快），返回文件的
        /// 采样率 / 声道 / 解码位深。打不开、或文件里没有音频流返回 null。</summary>
        public async Task<(int Rate, int Channels, int Bits)?> ProbeAudioAsync(string path)
        {
            // 断线先自动重连，避免把"没连上后台"误报成"打不开该音频文件"
            if (!_ipc.IsConnected && !await EnsureBackendAsync())
                return null;
            var resp = await _ipc.SendAsync("probeAudio", new JsonObject { ["path"] = path }, 15000);
            var r = resp?["result"] as JsonObject;
            if (r is null)
                return null;
            int rate = (int)(r["rate"] ?? 0);
            if (rate <= 0)
                return null;
            int ch = (int)(r["channels"] ?? 1);
            if (ch <= 0)
                ch = 1;
            int bits = (int)(r["bits"] ?? 16);
            return (rate, ch, bits);
        }

        private async Task RemoveCameraAsync(object? p)
        {
            if (p is not int id)
                return;
            // 与 AddCamera / UpdateCamera 同规则：连接断开时先自动重连。
            // 少了这一步，后台停止期间点删除会【静默失败】—— SendAsync 返回 null，
            // 界面没有任何反馈，用户以为删掉了、刷新后列表原样。
            if (!_ipc.IsConnected && !await EnsureBackendAsync())
            {
                StatusText = "删除失败：后台不可用";
                return;
            }
            var resp = await _ipc.SendAsync("removeCamera", new JsonObject { ["id"] = id });
            if (resp is null)
            {
                StatusText = "删除失败：后台无响应（请点刷新确认）";
                return;
            }
            await RefreshCamerasAsync();
        }

        private async Task AttachCameraAsync(object? p, bool attach)
        {
            if (p is not int id)
                return;
            string verb = attach ? "挂载" : "卸载";
            try
            {
                // 与 Add / Update / Remove 同规则：断线先重连，再检查应答。
                // 少了这两步，挂载失败（驱动未安装、16 个端口占满、驱动拒绝）时
                // 界面完全没有反馈，用户只能看到状态列变成"错误"却不知道为什么。
                if (!_ipc.IsConnected && !await EnsureBackendAsync())
                {
                    StatusText = $"{verb}失败：后台不可用";
                    return;
                }
                // 挂载/卸载要走 PnP 摘挂设备，比普通命令慢得多，给 20 秒
                var resp = await _ipc.SendAsync(attach ? "attachCamera" : "detachCamera",
                                                new JsonObject { ["id"] = id }, 20000);
                if (resp is null)
                {
                    StatusText = $"{verb}失败：后台无响应（请点刷新确认）";
                    return;
                }
                var errNode = resp["error"] ?? resp["result"]?["error"];
                if (errNode is not null)
                    StatusText = $"{verb}失败：{(string?)errNode ?? "原因未知"}";
                await RefreshCamerasAsync();
            }
            catch (Exception ex)
            {
                App.LogException(ex);
                StatusText = $"{verb}失败：{ex.Message}";
            }
        }

        /// <summary>后台事件推送（在 IPC 读取线程触发，调度回 UI 线程处理）。</summary>
        private void OnEvent(JsonObject evt)
        {
            _ui.InvokeAsync(() =>
            {
                var evtName = (string?)evt["evt"];
                switch (evtName)
                {
                    case "cameras":
                        if (evt["list"] is JsonArray cams)
                            ApplyCameras(cams);
                        break;
                    case "driverState":
                        if (evt["drivers"] is JsonArray drv)
                            ApplyDrivers(drv);
                        break;
                    case "driverProgress":
                        DriverProgress?.Invoke((string?)evt["id"] ?? "",
                                               evt["step"]?.GetValue<int>() ?? 0,
                                               evt["total"]?.GetValue<int>() ?? 0,
                                               (string?)evt["desc"] ?? "");
                        break;
                    // 麦克风音量被"系统音量滑块"改动：直接同步到列表滑块（界面跟着动）。
                    // 高频改动已由设备库内合并（每个值不再逐条推上来），这里不必节流。
                    // 程序性赋值不会回发 setMicVolume（见 MainWindow），不会形成回环。
                    case "micVolume":
                        {
                            int mid = evt["id"]?.GetValue<int>() ?? -1;
                            int mvol = evt["volume"]?.GetValue<int>() ?? -1;
                            if (mid >= 0 && mvol >= 0)
                            {
                                var item = Cameras.FirstOrDefault(c => c.Id == mid);
                                if (item is not null)
                                {
                                    item.AudioVolume = Math.Max(0, Math.Min(100, mvol));
                                    MicVolumeChangedExternally?.Invoke(mid);
                                }
                            }
                        }
                        break;
                    case "log":
                        var line = (string?)evt["line"];
                        if (!string.IsNullOrEmpty(line))
                        {
                            Logs.Add(new LogEntryVm { Line = line! });   // 上面已确保非空
                            // 上限必须 >= 后端环形缓冲容量（Log.h 的 kMaxLogs = 200）：
                            // 后端补发的历史日志是一次性灌进来的，前端上限比它小的话
                            // 刚连上就会丢掉一截历史。
                            while (Logs.Count > kMaxUiLogs)
                                Logs.RemoveAt(0);
                        }
                        break;
                    // serverState：M4 网络服务器开关事件，暂不处理
                }
            });
        }

        private void OnDisconnected()
        {
            _ui.InvokeAsync(() =>
            {
                BackendConnected = false;
                // 后台不在了，摄像头列表保留的是最后一次快照，Status 可能是假的
                // （典型：任务管理器结束进程后仍显示"已挂载"，操作列四个按钮全灰）。
                // 标记为 unknown：IsAttached 变 false，编辑/删除恢复可用（会自动拉起后台）。
                MarkCamerasStatus("unknown");
                StatusText = "后台已断开，点击刷新可重连";
                UpdateBackendRunning(force: true);
            });
        }

        /// <summary>批量改写摄像头状态（后台停止 / 断开时调用）。
        /// 不重建列表项，只改 Status，避免选中行与滚动位置丢失。</summary>
        private void MarkCamerasStatus(string status)
        {
            foreach (var c in Cameras)
                c.Status = status;
        }

        // ------------------------------------------------------------------
        // M2：驱动安装 / 卸载 / 测试签名 / 配置
        // ------------------------------------------------------------------

        /// <summary>安装指定驱动（usbip-win2 / vcambus）。</summary>
        public async Task<(bool ok, string error)> InstallDriverAsync(string id)
        {
            var resp = await _ipc.SendAsync("installDriver",
                                            new JsonObject { ["driver"] = id }, 30000);
            if (resp is null)
                return (false, "后台不可用");
            // 后端失败时回 {ok:false, error:"..."}（顶层 error，无 result 字段）；
            // 成功时回 {ok:true, result:{ok:true}}。两种形态都兼容。
            var errNode = resp["error"] ?? resp["result"]?["error"];
            if (errNode is not null)
                return (false, (string?)errNode ?? "安装失败");
            var r = resp["result"] as JsonObject;
            if (r is not null && (bool)(r["ok"] ?? false))
            {
                await RefreshDriversAsync();
                return (true, "");
            }
            return (false, "安装失败");
        }

        /// <summary>卸载指定驱动。</summary>
        public async Task<(bool ok, string error)> UninstallDriverAsync(string id)
        {
            var resp = await _ipc.SendAsync("uninstallDriver",
                                            new JsonObject { ["driver"] = id }, 30000);
            if (resp is null)
                return (false, "后台不可用");
            var errNode = resp["error"] ?? resp["result"]?["error"];
            if (errNode is not null)
                return (false, (string?)errNode ?? "卸载失败");
            var r = resp["result"] as JsonObject;
            if (r is not null && (bool)(r["ok"] ?? false))
            {
                await RefreshDriversAsync();
                return (true, "");
            }
            return (false, "卸载失败");
        }

        /// <summary>查询测试签名状态。
        ///
        /// 【调用前提：后台必须在运行】本方法把"查询失败"和"确实没开"都返回 false，
        /// 所以调用方必须先用 <c>BackendRunning</c> 确认后台在跑，否则会把"连不上
        /// 后台"误读成"测试签名未开启"，进而提示用户去开测试签名并重启（重启完
        /// 问题依旧）。</summary>
        public async Task<bool> CheckTestSigningAsync()
        {
            var resp = await _ipc.SendAsync("checkTestSigning");
            return resp?["result"]?["enabled"]?.GetValue<bool>() ?? false;
        }

        /// <summary>开启测试签名并重启（重启后续跑安装 driver）。</summary>
        public async Task<(bool ok, string error)> EnableTestSigningAndRebootAsync(string driver)
        {
            var resp = await _ipc.SendAsync("enableTestSigningAndReboot",
                                            new JsonObject { ["driver"] = driver }, 10000);
            if (resp is null)
                return (false, "后台不可用");
            var r = resp["result"] as JsonObject;
            if (r is not null && (bool)(r["rebooting"] ?? false))
                return (true, "");
            // 失败时后端走的是顶层 {"ok":false,"error":...}，result 为空 —— 旧代码只读
            // r?["error"]，恒为 null，于是永远显示"开启测试签名失败"。而实际状态可能
            // 是"测试签名已写入 BCD，只是重启没发起成功"，此时用户该做的是手动重启，
            // 而不是再来一次（再来一次反而可能重复改 BCD）。
            var errNode = (string?)resp["error"] ?? (string?)r?["error"];
            return (false, errNode ?? "开启测试签名失败");
        }

        /// <summary>读取首启提示"记住选择"状态。</summary>
        public async Task<bool> GetDriverPromptRememberedAsync()
        {
            var resp = await _ipc.SendAsync("getConfig");
            return resp?["result"]?["driverPromptRemembered"]?.GetValue<bool>() ?? false;
        }

        public async Task SetDriverPromptRememberedAsync(bool v)
        {
            await _ipc.SendAsync("setConfig",
                                 new JsonObject { ["driverPromptRemembered"] = v });
        }

        /// <summary>是否已装任一驱动（本地/网络摄像头可用）。</summary>
        public bool AnyDriverInstalled => Drivers.Any(d => d.Installed);

        /// <summary>读取完整配置（getConfig 的 result 原样返回）。失败返回 null。</summary>
        public async Task<JsonObject?> GetConfigAsync()
            => (await _ipc.SendAsync("getConfig"))?["result"] as JsonObject;

        /// <summary>保存配置片段（setConfig）。返回是否成功 + 需要告知用户的附加说明
        /// （失败时为原因，成功时可能是"改动尚未生效"的提醒）。
        /// 编解码参数里 -1 表示"未设置"（沿用库内默认）。</summary>
        public async Task<(bool ok, string? hint)> SaveConfigAsync(JsonObject patch)
        {
            var resp = await _ipc.SendAsync("setConfig", patch);
            if (resp is null)
                return (false, null);
            // 失败时后端会给出具体原因（如端口越界），别再笼统说"后台不可用"
            var errNode = resp["error"] ?? resp["result"]?["error"];
            if (errNode is not null)
                return (false, (string?)errNode ?? "保存失败");
            var r = resp["result"] as JsonObject;
            bool ok = (bool)(r?["saved"] ?? false);
            // 端口只在服务器【创建】时读取：已经在跑的服务器不会改用新端口。
            // 以前界面一律显示"已保存"，用户以为改完就生效。
            string? hint = (bool)(r?["serverPortPending"] ?? false)
                ? "端口已保存，但正在运行的 USB/IP 服务器仍在使用旧端口 —— 需要停止后再启动服务器（或重启后台）才会生效。"
                : null;
            return (ok, hint);
        }
    }
}
