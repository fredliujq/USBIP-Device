using System;
using System.Diagnostics;
using System.IO;
using System.Threading.Tasks;
using System.Text.Json.Nodes;
using System.Windows;
using VNewCam.ViewModels;

namespace VNewCam
{

    /// <summary>设置窗口的页。左侧按钮各对应一个。</summary>
    public enum SettingsPage
    {
        Common,     // 常用
        About,      // 关于本项目
    }

    /// <summary>设置窗口：左侧页按钮 + 右侧内容区。</summary>
    public partial class SettingsDialog : Window
    {
        private readonly MainViewModel _vm;

        // ================= 生命周期 =================

        public SettingsDialog(MainViewModel vm, SettingsPage page = SettingsPage.Common)
        {
            InitializeComponent();
            _vm = vm;

            DataDirText.Text = DataDir;

            SelectPage(page);

            Loaded += async (_, _) => await LoadConfigAsync();
        }

        // ================= 页切换 =================

        private void SelectPage(SettingsPage page)
        {
            switch (page)
            {
                case SettingsPage.About:  NavAbout.IsChecked = true; break;
                default:                  NavCommon.IsChecked = true; break;
            }
            // IsChecked 的 Checked 事件在赋值时会触发 Nav_Checked，
            // 但如果赋的是同一个值则不会触发——这里再显式刷一次，保证一定切过去。
            UpdatePageVisibility();
        }

        private void Nav_Checked(object sender, RoutedEventArgs e) => UpdatePageVisibility();

        private void UpdatePageVisibility()
        {
            // Checked 事件在 InitializeComponent 期间就可能触发，那时其它控件还没建好
            if (PageCommon is null || PageAbout is null)
                return;

            bool about = NavAbout.IsChecked == true;

            PageCommon.Visibility = NavCommon.IsChecked == true ? Visibility.Visible : Visibility.Collapsed;
            PageAbout.Visibility  = about ? Visibility.Visible : Visibility.Collapsed;

            // 关于页没有可保存的项，隐藏保存按钮免得误导
            SaveBtn.Visibility = about ? Visibility.Collapsed : Visibility.Visible;
            BottomHint.Text = about ? "" : "改动保存后，对下一次挂载生效。";
        }

        // ================= 常用：读写配置 =================

        private static string DataDir => Path.Combine(
            Environment.GetFolderPath(Environment.SpecialFolder.CommonApplicationData), "USBIPCAM");

        private async Task LoadConfigAsync()
        {
            var cfg = await _vm.GetConfigAsync();
            if (cfg is null)
            {
                BottomHint.Text = "读取配置失败（引擎未就绪）";
                return;
            }

            PortBox.Text = (cfg["usbipPort"]?.GetValue<int>() ?? 3240).ToString();

            var asm = System.Reflection.Assembly.GetExecutingAssembly().GetName().Version;
            AboutVersionText.Text = $"VNewCam v{asm?.ToString(3) ?? "?"}\n" +
                                    $"核心引擎 {_vm.BackendVersionText}";
        }

        private async void SaveBtn_Click(object sender, RoutedEventArgs e)
        {
            if (!int.TryParse(PortBox.Text.Trim(), out int port) || port < 1 || port > 65535)
            {
                BottomHint.Text = "端口必须是 1-65535 之间的整数";
                return;
            }

            var patch = new JsonObject
            {
                ["usbipPort"] = port,
            };

            var (ok, hint) = await _vm.SaveConfigAsync(patch);
            BottomHint.Text = !ok
                ? $"保存失败：{hint ?? "引擎未就绪"}"
                : hint ?? "已保存。改动对下一次挂载生效。";
        }

        private void CloseBtn_Click(object sender, RoutedEventArgs e) => Close();

        private void OpenDataDirBtn_Click(object sender, RoutedEventArgs e) => OpenDir(DataDir);

        private void OpenLogBtn_Click(object sender, RoutedEventArgs e) => OpenDir(Path.Combine(DataDir, "logs"));

        private static void OpenDir(string dir)
        {
            try
            {
                if (Directory.Exists(dir))
                    Process.Start(new ProcessStartInfo("explorer.exe", $"\"{dir}\"") { UseShellExecute = true });
            }
            catch
            {
                // 打不开就算了，不值得弹框打断
            }
        }

    }
}
