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

        public MainWindow()
        {
            InitializeComponent();
            _vm = new MainViewModel(Dispatcher.CurrentDispatcher);
            DataContext = _vm;

            _vm.AddCameraRequested += () => _ = ShowAddCameraDialogAsync();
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
                                              dlg.MjpegQuality, dlg.H264Crf, dlg.H264BrKbps);
            if (id < 0)
                // 显式 owner：模态框必须在主窗口之上，否则主窗口被禁用却看不到框
                MessageBox.Show(this, "添加摄像头失败（后台不可用）", "VNewCam",
                                MessageBoxButton.OK, MessageBoxImage.Error);
            else
                await _vm.RefreshCamerasAsync();
        }

        /// <summary>编辑摄像头参数：复用添加对话框（编辑模式预填原值）。</summary>
        private async Task ShowEditCameraDialogAsync(CameraItemVm cam)
        {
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
                                                        dlg.MjpegQuality, dlg.H264Crf, dlg.H264BrKbps);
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
            if (FindAncestor<Button>(e.OriginalSource as DependencyObject) is not null)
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
