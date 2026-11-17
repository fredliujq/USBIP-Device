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

    /// <summary>主窗口 VM：驱动状态、摄像头列表（核心能力均在本进程内完成）。</summary>
    public sealed class MainViewModel : ObservableObject
    {
        private readonly NativeCore _ipc = new();
        private readonly Dispatcher _ui;
        private readonly DispatcherTimer _statusTimer;
        private bool _statusRefreshing;
        // 是否成功获取过驱动状态。查询失败时保持 false：驱动列表为空不代表"未安装"。
        private bool _driverStateKnown;
        // 核心引擎版本号（供"关于"页显示）
        private string? _backendVersion;

        public ObservableCollection<DriverVm> Drivers { get; } = new();
        public ObservableCollection<CameraItemVm> Cameras { get; } = new();
        public ObservableCollection<LogEntryVm> Logs { get; } = new();

        /// <summary>日志面板保留条数。必须 >= 后端 Log.h 的 kMaxLogs（200），
        /// 否则后端补发的历史日志会被前端截断（两处分属两个进程，无法共享常量）。</summary>
        private const int kMaxUiLogs = 500;

        public NativeCore Ipc => _ipc;

        private string _statusText = "正在初始化...";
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

        // ---- 引擎运行状态（进程内核心，恒就绪）----
        private bool _backendRunning;
        /// <summary>核心引擎是否已就绪（所有能力都在本进程内运行）。</summary>
        public bool BackendRunning
        {
            get => _backendRunning;
            set
            {
                if (Set(ref _backendRunning, value))
                    OnPropertyChanged(nameof(BackendStatusText));
            }
        }

        /// <summary>引擎状态文字。</summary>
        public string BackendStatusText => BackendRunning ? "引擎就绪" : "引擎未就绪";

        /// <summary>USB/IP 驱动（usbip-win2 / UDE）是否已安装并运行。</summary>
        private DriverVm? UsbipDriver => Drivers.FirstOrDefault(d =>
            d.Id.IndexOf("usbip", StringComparison.OrdinalIgnoreCase) >= 0 ||
            d.Name.IndexOf("usbip", StringComparison.OrdinalIgnoreCase) >= 0);
        public bool UsbipDriverOk => UsbipDriver is { Installed: true };
        public string UsbipDriverText
        {
            get
            {
                var d = UsbipDriver;
                if (d is null)
                    return "USB/IP 驱动未知";
                if (d.Running)
                    return "USB/IP 驱动 已运行";
                return d.Installed ? "USB/IP 驱动 已安装" : "USB/IP 驱动 未安装";
            }
        }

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
        /// <summary>添加 USB/IP 麦克风：窗口订阅后弹出添加麦克风对话框。</summary>
        public event Action? AddMicRequested;
        public event Action? OpenSettingsRequested;
        public event Action? OpenDriverManagerRequested;
        /// <summary>打开设置窗口的"关于本项目"页。</summary>
        public event Action? AboutRequested;

        /// <summary>引擎版本号文本，供"关于本项目"页显示。        /// 显示【实际连上的】后端版本，而不是 UI 自己硬编码的那个最低版本 ——
        /// 旧实现显示的是硬编码值，后端换版本后这里显示的还是旧号，等于骗人。</summary>
        public string BackendVersionText => "VNewCam v" + (_backendVersion ?? "未知");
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

            // 事件驱动：核心引擎主动推送摄像头/驱动/日志变化。
            _ipc.EventReceived += OnEvent;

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

        /// <summary>确保核心引擎已初始化。进程内调用，只需初始化一次。</summary>
        public bool EnsureBackend()
        {
            if (_ipc.IsConnected)
                return true;
            if (_ipc.Initialize())
            {
                OnConnected();
                return true;
            }
            StatusText = "核心引擎初始化失败";
            return false;
        }

        /// <summary>读取核心引擎版本号。</summary>
        public async Task<bool> VerifyBackendAsync()
        {
            var version = await _ipc.SendAsync("ping");
            _backendVersion = (string?)version?["result"]?["version"];
            return _backendVersion is not null;
        }

        /// <summary>确保引擎就绪（进程内，始终可用）。</summary>
        public async Task<bool> EnsureBackendAsync()
        {
            if (!_ipc.IsConnected && !EnsureBackend())
                return false;
            return await VerifyBackendAsync();
        }

        /// <summary>引擎在进程内运行，无需重启。保留接口以兼容调用方。</summary>
        public async Task<bool> RestartBackendAsync()
        {
            return await EnsureBackendAsync();
        }

        private void OnConnected()
        {
            BackendConnected = true;
            StatusText = "就绪";
            UpdateBackendRunning(force: true);
        }

        // ------------------------------------------------------------------
        // 引擎状态（进程内核心，随本程序启动/退出）
        // ------------------------------------------------------------------

        /// <summary>刷新引擎运行指示（进程内核心已连接即为就绪）。</summary>
        public void UpdateBackendRunning(bool force = false)
        {
            BackendRunning = _ipc.IsConnected;
        }

        /// <summary>保留接口以兼容调用方；引擎在进程内，初始化即就绪。</summary>
        private async Task ToggleBackendAsync()
        {
            if (!await EnsureBackendAsync())
                return;
            await RefreshDriversAsync();
            await RefreshCamerasAsync();
        }

        /// <summary>关闭核心引擎（程序退出时调用）：卸载所有设备并保存配置。</summary>
        public void StopBackend()
        {
            _ipc.Dispose();
            BackendConnected = false;
            MarkCamerasStatus("idle");
            StatusText = "已停止";
            UpdateBackendRunning(force: true);
        }

        /// <summary>手动刷新驱动状态。</summary>
        private async Task RefreshDriversCommandAsync()
        {
            if (!_ipc.IsConnected && !EnsureBackend())
                return;
            await RefreshDriversAsync();
        }

        private async Task RefreshCamerasCommandAsync()
        {
            if (!_ipc.IsConnected && !EnsureBackend())
                return;
            await RefreshCamerasAsync();
        }

        /// <summary>是否已成功取得过驱动状态（false = 查询失败，不能断言"未安装"）。</summary>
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
            OnPropertyChanged(nameof(UsbipDriverOk));
            OnPropertyChanged(nameof(UsbipDriverText));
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

        /// <summary>组装"本摄像头编码参数"片段（-1 = 跟随全局设置）。
        /// 只剩 MJPEG 画质一项：H.264/H.265 与源编码相同即直通，产品自身不做
        /// H.264/H.265 编码，所以没有按摄像头区分的编码参数。</summary>
        private static JsonObject CamCodecJson(int mjpegQuality)
            => new()
            {
                ["mjpegQuality"] = mjpegQuality,
            };

        /// <summary>读取摄像头自带的编码参数（-1 = 跟随全局设置）。</summary>
        private static void ApplyCamCodec(CameraItemVm vm, JsonObject o)
        {
            if (o["codec"] is not JsonObject cc)
                return;
            vm.MjpegQuality = (int)(cc["mjpegQuality"] ?? -1);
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
        /// mjpegQuality 是本摄像头【独立】的 MJPEG 画质（H.264/H.265 直通，没有
        /// 按摄像头区分的编码参数），传 -1 表示跟随全局（设置 → 编解码参数）。</summary>
        public async Task<int> AddCameraAsync(string type, string name, int w, int h, int fps,
                                              IReadOnlyList<string> videoPaths, string format,
                                              string usbVersion, string uvcVersion,
                                              string driver = "auto",
                                              int mjpegQuality = -1,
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
                ["codec"] = CamCodecJson(mjpegQuality),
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
                return (false, "引擎未就绪");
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
                ["codec"] = CamCodecJson(mjpegQuality),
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
                return (false, "引擎 20 秒无响应（参数可能已生效，请点刷新确认）");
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
                return (false, "引擎未就绪");
            var prms = new JsonObject
            {
                ["id"] = id,
                ["videoPaths"] = VideoPathsJson(videoPaths),
            };
            var resp = await _ipc.SendAsync("setCameraPlaylist", prms, 10000);
            if (resp is null)
                return (false, "引擎无响应");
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

        /// <summary>探测音频文件（添加 USB/IP 麦克风用），返回采样率/声道/位深。</summary>
        public async Task<(int Rate, int Channels, int Bits)?> ProbeAudioAsync(string path)
        {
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
            if (ch <= 0) ch = 1;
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
                StatusText = "删除失败：引擎未就绪";
                return;
            }
            var resp = await _ipc.SendAsync("removeCamera", new JsonObject { ["id"] = id });
            if (resp is null)
            {
                StatusText = "删除失败：引擎无响应（请点刷新确认）";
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
                    StatusText = $"{verb}失败：引擎未就绪";
                    return;
                }
                // 挂载/卸载要走 PnP 摘挂设备，比普通命令慢得多，给 20 秒
                var resp = await _ipc.SendAsync(attach ? "attachCamera" : "detachCamera",
                                                new JsonObject { ["id"] = id }, 20000);
                if (resp is null)
                {
                    StatusText = $"{verb}失败：引擎无响应（请点刷新确认）";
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

        /// <summary>批量改写摄像头状态（引擎关闭时调用）。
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
                return (false, "引擎未就绪");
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
                return (false, "引擎未就绪");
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

        /// <summary>查询测试签名状态。查询失败与"确实没开"都返回 false。</summary>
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
                return (false, "引擎未就绪");
            var r = resp["result"] as JsonObject;
            if (r is not null && (bool)(r["rebooting"] ?? false))
                return (true, "");
            // 失败时走顶层 {"ok":false,"error":...}，result 为空 —— 旧代码只读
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
            // 失败时会给出具体原因（如端口越界），别再笼统说"引擎未就绪"
            var errNode = resp["error"] ?? resp["result"]?["error"];
            if (errNode is not null)
                return (false, (string?)errNode ?? "保存失败");
            var r = resp["result"] as JsonObject;
            bool ok = (bool)(r?["saved"] ?? false);
            // 端口只在服务器【创建】时读取：已经在跑的服务器不会改用新端口。
            // 以前界面一律显示"已保存"，用户以为改完就生效。
            string? hint = (bool)(r?["serverPortPending"] ?? false)
                ? "端口已保存，但正在运行的 USB/IP 服务器仍在使用旧端口 —— 需要停止后再启动服务器才会生效。"
                : null;
            return (ok, hint);
        }
    }
}
