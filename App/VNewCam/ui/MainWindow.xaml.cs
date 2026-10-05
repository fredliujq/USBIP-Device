using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using System.Collections.Specialized;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Media;
using System.Windows.Threading;
using VNewCam.ViewModels;

namespace VNewCam
{

    public partial class MainWindow : Window
    {
        private readonly MainViewModel _vm;

        // ---- 麦克风音量滑块（RowDetails）----
        // 只把【用户交互】引起的值变化下发给后端：拖 Thumb（DragStarted→DragCompleted）
        // 或点轨道跳转（MouseDown→ValueChanged）。程序性设值（列表项创建时的初始绑定、
        // 模板实例化）一律忽略 —— 否则"轮询回填→ValueChanged→回发同值"会造成日志
        // 里刷不完的 100%（曾经的真实 bug）。下发走 400ms 防抖，拖动期间 ValueChanged
        // 连续触发只会不断重置计时器；发送值取【排队瞬间的快照】，不读后来的值。
        private DispatcherTimer? _micVolTimer;
        private CameraItemVm? _micVolPending;
        private int _micVolPendingValue;
        private int _micVolLastSentId = -1;
        private int _micVolLastSentValue = int.MinValue;
        private bool _micVolUserActive;

        private void OnMicVolumeDragStarted(object sender, System.Windows.Controls.Primitives.DragStartedEventArgs e)
        {
            _micVolUserActive = true;
            if (sender is Slider s && s.DataContext is CameraItemVm cam)
                QueueMicVolumeSend(cam, s.Value);
        }

        private void OnMicVolumeDragCompleted(object sender, System.Windows.Controls.Primitives.DragCompletedEventArgs e)
        {
            if (sender is Slider s && s.DataContext is CameraItemVm cam)
                QueueMicVolumeSend(cam, s.Value);
            _micVolUserActive = false;      // 拖完关闭，之后的程序性变化不再回发
        }

        private void OnMicVolumeMouseDown(object sender, MouseButtonEventArgs e)
            => _micVolUserActive = true;    // 点轨道跳转：按下后到抬起前的 ValueChanged 算用户输入

        private void OnMicVolumeSliderChanged(object sender, RoutedPropertyChangedEventArgs<double> e)
        {
            // 非用户交互（初始绑定 / 程序设值）不回发；模板实例化期 DataContext 未挂也跳过
            if (!_micVolUserActive || sender is not Slider s || s.DataContext is not CameraItemVm cam)
                return;
            QueueMicVolumeSend(cam, s.Value);
        }

        private void QueueMicVolumeSend(CameraItemVm cam, double value)
        {
            _micVolPending = cam;
            _micVolPendingValue = Math.Max(0, Math.Min(100, (int)Math.Round(value)));
            if (_micVolTimer == null)
            {
                _micVolTimer = new DispatcherTimer(DispatcherPriority.Background)
                {
                    Interval = TimeSpan.FromMilliseconds(400)
                };
                _micVolTimer.Tick += async (s2, e2) =>
                {
                    _micVolTimer.Stop();
                    var c = _micVolPending;
                    int v = _micVolPendingValue;
                    _micVolPending = null;
                    if (c == null)
                        return;
                    // 同一摄像头、同一值：不上发（去重，日志里不再出现重复的 100%）
                    if (c.Id == _micVolLastSentId && v == _micVolLastSentValue)
                        return;
                    _micVolLastSentId = c.Id;
                    _micVolLastSentValue = v;
                    await _vm.SetMicVolumeAsync(c.Id, v);
                };
            }
            _micVolTimer.Stop();
            _micVolTimer.Start();
        }

        public MainWindow()
        {
            InitializeComponent();
            _vm = new MainViewModel(Dispatcher.CurrentDispatcher);
            DataContext = _vm;

            _vm.AddCameraRequested += () => _ = ShowAddCameraDialogAsync();
            _vm.AddMicRequested += () => _ = ShowAddMicDialogAsync();
            // 系统（Windows 音量滑块）改了音量：清掉"上次下发值"记录，
            // 否则用户把界面滑块拖回该值时会被去重跳过，界面与实际增益对不上。
            // （拖动产生的高频改动已由设备库内合并，界面只做这一件事。）
            _vm.MicVolumeChangedExternally += _ => _micVolLastSentValue = int.MinValue;
            _vm.EditCameraRequested += cam => _ = ShowEditCameraDialogAsync(cam);
            _vm.OpenSettingsRequested += () => ShowSettingsDialog();
            _vm.AboutRequested += () => ShowSettingsDialog(SettingsPage.About);

            // 日志自动滚动到底部：不能在 CollectionChanged 同步通知链里直接访问
            // LogList.Items（会与绑定引擎/ItemContainerGenerator 处理同一批通知产生竞争，
            // 报"生成器收到不一致的 CollectionChanged 序列"）。延迟到通知处理完后再滚动。
            _vm.Logs.CollectionChanged += (_, e) =>
            {
                if (e.Action != NotifyCollectionChangedAction.Add)
                    return;
                // net48 的 BeginInvoke(priority, Delegate) 不接受 lambda（CS1660），必须显式给委托类型
                Dispatcher.BeginInvoke(DispatcherPriority.Background, new Action(() =>
                {
                    if (LogList.Items.Count > 0)
                        LogList.ScrollIntoView(LogList.Items[LogList.Items.Count - 1]);
                }));
            };

            Loaded += async (_, _) =>
            {
                if (!await _vm.EnsureBackendAsync())
                    return;
                // 驱动状态获取失败：多半连上了残留/半死/旧版后端实例（幽灵管道无响应）。
                // 杀光重启干净后端再试，避免把"查询失败"误显示为"未安装驱动"。
                if (!await _vm.RefreshDriversAsync() && _vm.BackendConnected)
                {
                    _vm.StatusText = "驱动状态获取失败，正在重启后台重试…";
                    await _vm.RestartBackendAsync();
                    await _vm.RefreshDriversAsync();
                }
                await _vm.RefreshCamerasAsync();
                await MaybeShowDriverPromptAsync();
            };
        }

        private async Task ShowAddCameraDialogAsync()
        {
            // 先刷新驱动状态：对话框里"本地模式 / H.264 是否可选"取决于 vcambus 是否已安装，
            // 而驱动列表只在主窗口 Loaded 时刷过一次 —— 之后用户用设置页 / 命令行 / 脚本
            // 装了驱动，这里就会拿到过期状态，表现为"本地模式 + 驱动为空 + H.264 灰掉"。
            await _vm.RefreshDriversAsync();

            AddCameraDialog dlg;
            try
            {
                dlg = new AddCameraDialog(_vm) { Owner = this };
            }
            catch (Exception ex)
            {
                // 对话框构造失败以前会被全局异常处理吞掉（Handled=true），
                // 用户只看到"点了没反应"。这里显式记日志并提示。
                App.LogException(ex);
                MessageBox.Show(this, $"打开添加摄像头对话框失败：{ex.Message}", "VNewCam",
                                MessageBoxButton.OK, MessageBoxImage.Error);
                return;
            }
            if (dlg.ShowDialog() != true)
                return;
            int id = await _vm.AddCameraAsync(dlg.CameraType, dlg.CameraName, dlg.ResWidth,
                                              dlg.ResHeight, dlg.Fps, dlg.VideoPaths,
                                              dlg.Format, dlg.UsbVersion, dlg.UvcVersion,
                                              dlg.Driver,
                                              dlg.MjpegQuality, dlg.H264Crf, dlg.H264BrKbps,
                                              dlg.AudioEnabled, dlg.AudioRate, dlg.AudioChannels,
                                              100,   // audioVolume：新建默认原始音量（列表滑块可调）
                                              dlg.VideoGuid, dlg.AudioGuid);
            if (id < 0)
                // 显式 owner：模态框必须在主窗口之上，否则主窗口被禁用却看不到框
                MessageBox.Show(this, "添加摄像头失败（后台不可用）", "VNewCam",
                                MessageBoxButton.OK, MessageBoxImage.Error);
            else
                await _vm.RefreshCamerasAsync();
        }

        /// <summary>打开"添加麦克风"对话框：名称 / 音源文件 / 采样率 / 声道 / 音量 / USB 版本。
        /// 提交走 addCamera（type="mic"）—— 后端用**新麦克风设备库**（MicDevice / micdev-D.dll）
        /// 挂一台纯 UAC 设备；选中的音源文件由库解码播放（留空 = 库内 440Hz 合成音）。</summary>
        private async Task ShowAddMicDialogAsync()
        {
            // 与添加摄像头同理：麦克风也挂在 VCamBus 上，先刷新驱动状态，
            // 免得本地驱动装了但列表还是旧快照
            await _vm.RefreshDriversAsync();

            AddMicDialog dlg;
            try
            {
                dlg = new AddMicDialog(_vm) { Owner = this };
            }
            catch (Exception ex)
            {
                App.LogException(ex);
                MessageBox.Show(this, $"打开添加麦克风对话框失败：{ex.Message}", "VNewCam",
                                MessageBoxButton.OK, MessageBoxImage.Error);
                return;
            }
            if (dlg.ShowDialog() != true)
                return;

            // 麦克风没有视频：分辨率 / 帧率 / 帧格式只是配置里的占位值（后端 MicDevice 不读）；
            // driver 只有 vcambus 一条路；videoPaths 为空；audioEnabled 对纯麦克风无意义（恒 false）。
            int id = await _vm.AddCameraAsync("mic", dlg.MicName, 640, 480, 30,
                                              new List<string>(), "yuy2", dlg.UsbVersion, "",
                                              "vcambus",
                                              -1, -1, -1,
                                              false, dlg.AudioRate, dlg.AudioChannels,
                                              dlg.AudioVolume,
                                              "", dlg.AudioGuid,
                                              dlg.AudioFile);
            if (id < 0)
                MessageBox.Show(this, "添加麦克风失败（后台不可用）", "VNewCam",
                                MessageBoxButton.OK, MessageBoxImage.Error);
            else
                await _vm.RefreshCamerasAsync();
        }

        /// <summary>编辑麦克风参数：复用麦克风对话框（编辑模式预填原值，GUID 沿用不变）。
        /// 走 updateCamera（type 保持 "mic"）；已挂载时后端会拒绝，需先卸载。</summary>
        private async Task ShowEditMicDialogAsync(CameraItemVm cam)
        {
            AddMicDialog dlg;
            try
            {
                dlg = new AddMicDialog(_vm, cam) { Owner = this };
            }
            catch (Exception ex)
            {
                App.LogException(ex);
                MessageBox.Show(this, $"打开编辑麦克风对话框失败：{ex.Message}", "VNewCam",
                                MessageBoxButton.OK, MessageBoxImage.Error);
                return;
            }
            if (dlg.ShowDialog() != true)
                return;

            var (ok, err) = await _vm.UpdateCameraAsync(cam.Id, "mic", dlg.MicName, 640, 480, 30,
                                                        new List<string>(), "yuy2", dlg.UsbVersion, "",
                                                        "vcambus",
                                                        -1, -1, -1,
                                                        false, dlg.AudioRate, dlg.AudioChannels,
                                                        dlg.AudioVolume,
                                                        "", dlg.AudioGuid,
                                                        dlg.AudioFile);
            if (!ok)
            {
                MessageBox.Show(this, $"保存麦克风参数失败：{err}", "VNewCam",
                                MessageBoxButton.OK, MessageBoxImage.Error);
                // 超时场景参数可能已生效，无条件刷一次列表
                await _vm.RefreshCamerasAsync();
                return;
            }
            await _vm.RefreshCamerasAsync();
        }

        /// <summary>编辑参数：麦克风与摄像头字段完全不同，必须分开走各自的对话框 ——
        /// 用摄像头对话框编辑麦克风会把 type 从 "mic" 改成 "local"，麦克风就变成摄像头了。</summary>
        private async Task ShowEditCameraDialogAsync(CameraItemVm cam)
        {
            if (cam.IsMic)
            {
                await ShowEditMicDialogAsync(cam);
                return;
            }

            AddCameraDialog dlg;
            try
            {
                dlg = new AddCameraDialog(_vm, cam) { Owner = this };
            }
            catch (Exception ex)
            {
                App.LogException(ex);
                MessageBox.Show(this, $"打开编辑摄像头对话框失败：{ex.Message}", "VNewCam",
                                MessageBoxButton.OK, MessageBoxImage.Error);
                return;
            }
            if (dlg.ShowDialog() != true)
                return;
            var (ok, err) = await _vm.UpdateCameraAsync(cam.Id, dlg.CameraType, dlg.CameraName, dlg.ResWidth,
                                                        dlg.ResHeight, dlg.Fps, dlg.VideoPaths, dlg.Format,
                                                        dlg.UsbVersion, dlg.UvcVersion, dlg.Driver,
                                                        dlg.MjpegQuality, dlg.H264Crf, dlg.H264BrKbps,
                                                        dlg.AudioEnabled, dlg.AudioRate, dlg.AudioChannels,
                                                        cam.AudioVolume, dlg.VideoGuid, dlg.AudioGuid);
            if (!ok)
            {
                // 注意：这个框是模态的，弹出期间主窗口整片禁用（操作列按钮全灰）。
                // 必须显式指定 owner —— 否则它可能显示在已被禁用的主窗口后面，
                // 用户只看到满屏灰按钮、一个都点不了，却不知道有个框等着确认。
                MessageBox.Show(this, $"保存摄像头参数失败：{err}", "VNewCam",
                                MessageBoxButton.OK, MessageBoxImage.Error);
                // 超时场景参数可能已生效，无条件刷一次列表
                await _vm.RefreshCamerasAsync();
                return;
            }
            await _vm.RefreshCamerasAsync();
        }

        /// <summary>双击摄像头行 = 编辑它的视频文件播放列表（换文件 / 调顺序）。
        ///
        /// 之所以单列一个入口、且【任何状态下都可用】（含正在推流、已挂载）：分辨率 /
        /// 帧格式是挂载时写进 UVC 描述符的，改了必须重新挂载，所以"编辑"按钮在已挂载时
        /// 是禁用的；而视频文件列表由推流库支持运行期热替换，改完从下一个文件边界生效，
        /// 不需要先卸载 —— 用户最常做的正是这件事（换素材、调顺序）。
        /// </summary>
        private void OnCameraRowDoubleClick(object sender, MouseButtonEventArgs e)
        {
            // 双击落在操作列的按钮上时不要弹窗（例如连点两下"加载"）
            // ButtonBase 覆盖 Button 与 ToggleButton（操作列新增的音量按钮）：
            // 只判 Button 的话，双击音量按钮会连带弹出播放列表窗口。
            if (FindAncestor<System.Windows.Controls.Primitives.ButtonBase>(e.OriginalSource as DependencyObject) is not null)
                return;

            var row = ItemsControl.ContainerFromElement((DataGrid)sender,
                                                        e.OriginalSource as DependencyObject) as DataGridRow;
            if (row?.Item is CameraItemVm cam)
                _ = ShowPlaylistDialogAsync(cam);
        }

        /// <summary>从命中元素往上找第一个指定类型的祖先。</summary>
        private static T? FindAncestor<T>(DependencyObject? start) where T : DependencyObject
        {
            for (var d = start; d is not null; d = VisualTreeHelper.GetParent(d))
                if (d is T t)
                    return t;
            return null;
        }

        /// <summary>打开视频文件播放列表编辑窗口。</summary>
        private async Task ShowPlaylistDialogAsync(CameraItemVm cam)
        {
            PlaylistDialog dlg;
            try
            {
                dlg = new PlaylistDialog(_vm, cam) { Owner = this };
            }
            catch (Exception ex)
            {
                App.LogException(ex);
                MessageBox.Show(this, $"打开播放列表窗口失败：{ex.Message}", "VNewCam",
                                MessageBoxButton.OK, MessageBoxImage.Error);
                return;
            }
            if (dlg.ShowDialog() == true)
                await _vm.RefreshCamerasAsync();
        }

        /// <summary>打开设置窗口。默认停在"常用"页。</summary>
        private void ShowSettingsDialog(SettingsPage page = SettingsPage.Common)
        {
            var dlg = new SettingsDialog(_vm, page) { Owner = this };
            dlg.ShowDialog();
        }

        /// <summary>打开设置窗口的"驱动管理"页（安装 / 卸载 / 测试签名）。</summary>
        private void ShowDriverManagerDialog() => ShowSettingsDialog(SettingsPage.Driver);

        /// <summary>首次启动：未装任一驱动且未勾选"记住选择"时，询问是否立即配置驱动。
        /// 提示期间隐藏主界面，用户"进入主界面"或驱动管理对话框关闭后才显示。</summary>
        private async Task MaybeShowDriverPromptAsync()
        {
            // 驱动状态未知（查询失败/后台异常）：不能断言"未安装"，不弹提示，
            // 避免连上半死后端时误报（用户反馈：不退出后台程序运行 UI 显示"驱动没安装"）
            if (!_vm.DriverStateKnown)
                return;
            // 已装任一驱动：不再提示
            if (_vm.AnyDriverInstalled)
                return;
            // 用户已勾选"记住选择，不再提示"
            if (await _vm.GetDriverPromptRememberedAsync())
                return;

            // 显示首次使用提示前隐藏主界面，避免背后露出空窗口
            Hide();

            var prompt = new DriverPromptDialog(_vm) { Owner = this };
            if (prompt.ShowDialog() == true)
            {
                // 立即配置：打开驱动管理对话框，安装成功并关闭后才显示主界面
                ShowDriverManagerDialog();
            }
            Show();
        }
    }
}
