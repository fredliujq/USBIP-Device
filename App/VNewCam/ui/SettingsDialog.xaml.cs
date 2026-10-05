using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Globalization;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Text.Json.Nodes;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using VNewCam.ViewModels;

namespace VNewCam
{

    /// <summary>设置窗口的页。左侧按钮各对应一个。</summary>
    public enum SettingsPage
    {
        Common,     // 常用
        Codec,      // 编解码参数
        Driver,     // 驱动管理
        About,      // 关于本项目
    }

    /// <summary>设置窗口：左侧页按钮 + 右侧内容区。
    ///
    /// 四个页共用一个窗口，而不是四个独立对话框：编解码参数与驱动状态都要读后台，
    /// 合并后只连一次、只刷一次；驱动管理页也是从原 DriverInstallDialog 整体搬进来的。</summary>
    public partial class SettingsDialog : Window
    {
        private readonly MainViewModel _vm;

        // ---- 驱动管理页 ----
        private sealed record DriverOption(string Id, string Name, string Desc);

        private static readonly DriverOption[] DriverOptions =
        {
            new("usbip-win2", "usbip-win2（USB/IP 网络摄像头）",
                "USB/IP 远端客户端：UDE 模拟主机控制器（usbip2_ude）+ USBHUB3 上层过滤驱动"
                + "（usbip2_filter）。微软 WHLK 认证签名，无需测试签名。"
                + "安装期间所有 USB 3.0 Hub 会短暂重启。"),
            new("vcambus", "VCamBus（自研虚拟总线）",
                "虚拟 USB 总线 + 微软原生 usbvideo.sys，抗检测效果好。需开启测试签名并重启。"),
        };

        /// <summary>每张驱动卡片：id -> 状态文本 / 安装按钮 / 卸载按钮。</summary>
        private readonly Dictionary<string, (TextBlock state, Button install, Button uninstall)> _cards = new();

        // ---- 编解码参数页 ----

        /// <summary>参数所在分组：MJPEG / H.264（常显）/ 高级（默认折叠）。</summary>
        private enum CodecGroup { Mjpeg, H264, Advanced }

        /// <summary>编解码参数一项。
        /// Default 是"未配置"时界面上显示的取值 —— 界面不再允许留空。
        /// Min/Max 为合法区间（Max &lt;= Min 表示不校验）。</summary>
        private sealed record CodecField(string Key, string Name, string Hint, int Default,
                                         CodecGroup Group, int Min = 0, int Max = 0);

        /// <summary>编解码参数表的字段定义。Hint 里写清取值范围与默认值的含义——
        /// 这些参数直接决定码流能不能被驱动送出去，界面上必须能看懂。</summary>
        private static readonly CodecField[] CodecFields =
        {
            // ---------------- MJPEG ----------------
            new("mjpegQuality", "MJPEG 质量（1-100）",
                "默认 95。1080p 以上帧率吃紧时可往下调。\n"
                + "【全局默认】摄像头可在“添加/编辑摄像头”里单独设画质覆盖本项。",
                95, CodecGroup.Mjpeg, 1, 100),

            // ---------------- H.264（常显）----------------
            new("h264Crf", "H.264 质量（CRF 1-51）",
                "恒定质量，越小越清晰、码流越大。默认 28。\n"
                + "不接受 0（x264 的 crf=0 是数学无损，体积不可控）。\n"
                + "【全局默认】摄像头可在“添加/编辑摄像头”里单独设质量覆盖本项。",
                28, CodecGroup.H264, 1, 51),

            // ---------------- 高级（默认折叠）----------------
            new("h264BrKbps", "H.264 平均码率（kbps）",
                "默认 0 = 用上面的 CRF 质量模式；填大于 0 改走定码率（ABR）。\n"
                + "【全局默认】摄像头可在“添加/编辑摄像头”里单独设码率覆盖本项。",
                0, CodecGroup.Advanced, 0, 1000000),
            new("h264KeyInt", "H.264 GOP（帧）",
                "两个 IDR 之间的帧数。默认 0 = 跟随标称帧率（即每秒一个 IDR）。"
                + "注意单位是“帧”，只有编码跑满标称帧率时才等价于“每秒一个”。"
                + "开流后前 3 秒会按墙钟每秒强制一个 IDR（覆盖播放器接入窗口），之后才按本项走。",
                0, CodecGroup.Advanced, 0, 3600),
            new("h264VbvKbps", "H.264 单帧预算（kbps）",
                "封住单帧字节上限，避免个别大帧排空太慢（影响时延与平滑度）。"
                + "默认 -1 = 按分辨率自动（4K@60 约 415 KB/帧）；0 = 不限制；大于 0 = 固定值。"
                + "它不决定 IDR 间隔 —— 帧率跟不上导致的“等几秒才出图”与此项无关。",
                -1, CodecGroup.Advanced, -1, 1000000),
            new("idrBurstMs", "开流密集 IDR 时长（ms）",
                "开流后这段时间内按墙钟每秒强制一个 IDR，覆盖播放器接入窗口；"
                + "过了窗口就交回 GOP，不再额外插 IDR（IDR 是帧内编码，码率是 P 帧的好几倍，"
                + "一直插很浪费）。转码跑不满帧率时，按帧数算的 GOP 在这段窗口里不可靠，"
                + "所以需要它。默认 3000；0 = 关闭。",
                3000, CodecGroup.Advanced, 0, 60000),
            new("idrHoldMs", "开流重复推帧时长（ms）",
                "开流后重复推首帧的时长，用于覆盖播放器的接入窗口。默认 300；0 = 关闭。",
                300, CodecGroup.Advanced, 0, 60000),
            new("pushPeriodPct", "推帧周期（%）",
                "50-400，100 = 精确帧周期。默认 100。",
                100, CodecGroup.Advanced, 50, 400),
        };

        private readonly Dictionary<string, TextBox> _codecBoxes = new();

        // 高级参数区（默认折叠，点标题展开）
        private Button? _advToggle;
        private StackPanel? _advPanel;

        // 单帧预算的实时换算（见 UpdateVbvPreview）
        private TextBox? _vbvBox;
        private TextBlock? _vbvPreview;

        /// <summary>单个 ISO URB 的承载量参考值（kB）。
        /// 来源：网络（USB/IP）路径的实测「128 pkts * 3070B ~ 393KB」，那里出现过
        /// "397KB 的帧装不进一个 URB"的实际问题。
        /// 注：参考值原先写在已删除的 engine/net/FrameSource.cpp 注释里，现移到这里。</summary>
        private const double kTransportCapacityKb = 393.0;

        // ================= 生命周期 =================

        public SettingsDialog(MainViewModel vm, SettingsPage page = SettingsPage.Common)
        {
            InitializeComponent();
            _vm = vm;

            BuildCodecRows();
            BuildDriverCards();

            // 订阅安装进度；窗口每次 new 出来，必须在 Closed 时退订，
            // 否则 _vm 长命持有已关闭窗口的引用（泄漏 + 重复触发）
            _vm.DriverProgress += OnDriverProgress;
            Closed += (_, _) => _vm.DriverProgress -= OnDriverProgress;

            DataDirText.Text = DataDir;

            SelectPage(page);

            Loaded += async (_, _) =>
            {
                await LoadConfigAsync();
                // 驱动状态只在真的要看驱动页时才刷，避免每次开设置都跑一次查询
                if (page == SettingsPage.Driver)
                    await RefreshDriversAsync();
            };
        }

        // ================= 页切换 =================

        private void SelectPage(SettingsPage page)
        {
            switch (page)
            {
                case SettingsPage.Codec:  NavCodec.IsChecked  = true; break;
                case SettingsPage.Driver: NavDriver.IsChecked = true; break;
                case SettingsPage.About:  NavAbout.IsChecked  = true; break;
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
            if (PageCommon is null || PageCodec is null || PageDriver is null || PageAbout is null)
                return;

            bool driver = NavDriver.IsChecked == true;
            bool about  = NavAbout.IsChecked == true;

            PageCommon.Visibility = NavCommon.IsChecked == true ? Visibility.Visible : Visibility.Collapsed;
            PageCodec.Visibility  = NavCodec.IsChecked  == true ? Visibility.Visible : Visibility.Collapsed;
            PageDriver.Visibility = driver ? Visibility.Visible : Visibility.Collapsed;
            PageAbout.Visibility  = about ? Visibility.Visible : Visibility.Collapsed;

            // 驱动页/关于页没有可保存的项，隐藏保存按钮免得误导
            SaveBtn.Visibility = (driver || about) ? Visibility.Collapsed : Visibility.Visible;
            BottomHint.Text = (driver || about) ? "" : "改动保存后，对下一次挂载 / 开始播放生效。";

            // 首次进入驱动页时才查驱动状态（进入时刷一次，之后用"重新检测"手动刷）
            if (driver && !_driversLoaded)
                _ = RefreshDriversAsync();
        }

        private bool _driversLoaded;

        // ================= 常用 / 编解码参数：读写配置 =================

        private static string DataDir => Path.Combine(
            Environment.GetFolderPath(Environment.SpecialFolder.CommonApplicationData), "VNewCam");

        private async Task LoadConfigAsync()
        {
            var cfg = await _vm.GetConfigAsync();
            if (cfg is null)
            {
                BottomHint.Text = "读取配置失败（后台不可用）";
                return;
            }

            PortBox.Text = (cfg["usbipPort"]?.GetValue<int>() ?? 3240).ToString();
            RememberPromptBox.IsChecked = cfg["driverPromptRemembered"]?.GetValue<bool>() ?? false;
            // 缺字段 / 非法值都按 PUSH 显示（后端也会把非法值回落成 push）
            IsoModeBox.SelectedIndex = (cfg["isoMode"]?.GetValue<string>() == "pull") ? 1 : 0;
            // 缺字段按默认（勾选）——与后端 Config 的默认值一致
            PurgeGhostBox.IsChecked = cfg["purgeGhosts"]?.GetValue<bool>() ?? true;

            if (cfg["codec"] is JsonObject codec)
            {
                foreach (var f in CodecFields)
                {
                    if (!_codecBoxes.TryGetValue(f.Key, out var box))
                        continue;
                    // 界面不留空：字段缺失 / -1 / 越界都算"没配置"，显示默认值
                    int v = codec[f.Key]?.GetValue<int>() ?? f.Default;
                    if (v < 0 || (f.Max > f.Min && (v < f.Min || v > f.Max)))
                        v = f.Default;
                    box.Text = v.ToString();
                }
            }

            UpdateVbvPreview();   // 载入后先按当前值刷一次换算提示

            var asm = System.Reflection.Assembly.GetExecutingAssembly().GetName().Version;
            AboutVersionText.Text = $"界面程序 v{asm?.ToString(3) ?? "?"}\n" +
                                    $"后台 {_vm.BackendVersionText}";
        }

        private async void SaveBtn_Click(object sender, RoutedEventArgs e)
        {
            if (!int.TryParse(PortBox.Text.Trim(), out int port) || port < 1 || port > 65535)
            {
                BottomHint.Text = "端口必须是 1-65535 之间的整数";
                return;
            }

            var codec = new JsonObject();
            foreach (var f in CodecFields)
            {
                var text = _codecBoxes[f.Key].Text.Trim();
                if (text.Length == 0)
                {
                    codec[f.Key] = f.Default;   // 界面本不允许留空；真被清空就按默认值提交
                    continue;
                }
                if (!int.TryParse(text, out int v))
                {
                    BottomHint.Text = $"“{f.Name}”不是整数";
                    return;
                }
                // 范围校验：后端一律不校验，越界值会被静默截断/降级，
                // 排查时完全看不出是参数填错。这里在提交前挡掉。
                if (f.Max > f.Min && (v < f.Min || v > f.Max))
                {
                    BottomHint.Text = $"“{f.Name}”必须在 {f.Min}-{f.Max} 之间";
                    return;
                }
                codec[f.Key] = v;
            }

            var patch = new JsonObject
            {
                ["usbipPort"] = port,
                ["driverPromptRemembered"] = RememberPromptBox.IsChecked == true,
                ["isoMode"] = IsoModeBox.SelectedIndex == 1 ? "pull" : "push",
                ["purgeGhosts"] = PurgeGhostBox.IsChecked == true,
                ["codec"] = codec,
            };

            var (ok, hint) = await _vm.SaveConfigAsync(patch);
            BottomHint.Text = !ok
                ? $"保存失败：{hint ?? "后台不可用"}"
                : hint ?? "已保存。编解码参数对下一次挂载 / 开始播放生效。";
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

        /// <summary>生成编解码参数页：MJPEG 一组、H.264 一组（质量常显），
        /// H.264 的其余参数收进默认折叠的“高级”。</summary>
        private void BuildCodecRows()
        {
            CodecPanel.Children.Add(GroupHeader("MJPEG"));
            foreach (var f in CodecFields.Where(f => f.Group == CodecGroup.Mjpeg))
                CodecPanel.Children.Add(FieldCard(f));

            CodecPanel.Children.Add(GroupHeader("H.264"));
            foreach (var f in CodecFields.Where(f => f.Group == CodecGroup.H264))
                CodecPanel.Children.Add(FieldCard(f));

            // 高级：平时折叠，点一下展开
            _advToggle = new Button
            {
                Content = kAdvancedTitleCollapsed,
                HorizontalAlignment = HorizontalAlignment.Left,
                Style = (Style)FindResource("SmallBtn"),
                Margin = new Thickness(0, 8, 0, 4),
            };
            _advToggle.Click += (_, _) => ToggleAdvancedPanel();
            CodecPanel.Children.Add(_advToggle);

            _advPanel = new StackPanel { Visibility = Visibility.Collapsed };
            foreach (var f in CodecFields.Where(f => f.Group == CodecGroup.Advanced))
                _advPanel.Children.Add(FieldCard(f));
            CodecPanel.Children.Add(_advPanel);
        }

        private const string kAdvancedTitleCollapsed = "▸ 高级（GOP / 码率控制 / IDR）";
        private const string kAdvancedTitleExpanded  = "▾ 高级（GOP / 码率控制 / IDR）";

        private void ToggleAdvancedPanel()
        {
            if (_advPanel is null || _advToggle is null)
                return;
            bool show = _advPanel.Visibility != Visibility.Visible;
            _advPanel.Visibility = show ? Visibility.Visible : Visibility.Collapsed;
            _advToggle.Content = show ? kAdvancedTitleExpanded : kAdvancedTitleCollapsed;
        }

        private TextBlock GroupHeader(string text) => new()
        {
            Text = text,
            FontSize = 13,
            FontWeight = FontWeights.Bold,
            Foreground = (Brush)FindResource("TextPrimary"),
            Margin = new Thickness(0, 4, 0, 2),
        };

        /// <summary>一项参数：标签 + 输入框 + 说明，包在一张卡片里。</summary>
        private Border FieldCard(CodecField f)
        {
            var panel = new StackPanel();

            panel.Children.Add(new TextBlock
            {
                Text = f.Name,
                FontWeight = FontWeights.SemiBold,
                Foreground = (Brush)FindResource("TextPrimary"),
            });

            var box = new TextBox
            {
                Width = 130,
                HorizontalAlignment = HorizontalAlignment.Left,
                Margin = new Thickness(0, 6, 0, 4),
                // 加高的样式 + 清空后框内的提示（取值区间在下面 f.Hint 的说明里，这里只提示默认值）
                Style = (Style)FindResource("SettingBox"),
                Tag = $"默认 {f.Default}",
                // 界面不留空：先填默认值，LoadConfigAsync 再按配置覆盖
                Text = f.Default.ToString(),
            };
            _codecBoxes[f.Key] = box;
            panel.Children.Add(box);

            panel.Children.Add(new TextBlock
            {
                Text = f.Hint,
                Foreground = (Brush)FindResource("TextSecondary"),
                TextWrapping = TextWrapping.Wrap,
            });

            // 单帧预算是唯一一个"填错量级就完全跑不起来"的项 —— 它填的是 kbps，
            // 而链路真正卡的是"每帧字节数"，两者差一个帧率因子（150 与 150000 差
            // 1000 倍）。所以给它加一行实时换算，填完立刻能看到结果。
            if (f.Key == "h264VbvKbps")
            {
                _vbvBox = box;
                _vbvPreview = new TextBlock
                {
                        Margin = new Thickness(0, 2, 0, 0),
                    TextWrapping = TextWrapping.Wrap,
                    Foreground = (Brush)FindResource("TextSecondary"),
                };
                panel.Children.Add(_vbvPreview);
                _vbvBox.TextChanged += (_, _) => UpdateVbvPreview();
            }

            return new Border { Style = (Style)FindResource("Card"), Child = panel };
        }

        /// <summary>把所有编解码参数恢复成默认值（只改界面，点“保存”才落盘）。</summary>
        private void ResetCodecDefaults_Click(object sender, RoutedEventArgs e)
        {
            foreach (var f in CodecFields)
            {
                if (_codecBoxes.TryGetValue(f.Key, out var box))
                    box.Text = f.Default.ToString();
            }
            UpdateVbvPreview();
            BottomHint.Text = "已恢复默认值，点“保存”写回配置。";
        }

        /// <summary>把"kbps"换算成链路真正卡的"每帧字节数"，并与单帧承载参考值对比。
        ///
        /// 换算：kB/帧 = kbps ÷ fps ÷ 8（kbps 是每秒千比特，除以帧率得每帧千比特，
        /// 再除以 8 得千字节）。代码里也是这么算的：perFrame = vbvKbps / fps，
        /// 结果直接喂给 x264 的 vbv-bufsize。
        ///
        /// 帧率取当前挂载的本地摄像头里**最低**的那个 —— 帧率越低，同一个 kbps 对应的
        /// 每帧字节数越大，是最坏情况。没有本地摄像头时按 60 fps 计。</summary>
        private void UpdateVbvPreview()
        {
            if (_vbvPreview is null)
                return;

            double fps = 60;
            var localFps = _vm.Cameras.Where(c => c.Type == "local" && c.Fps > 0)
                                      .Select(c => (double)c.Fps).ToList();
            if (localFps.Count > 0)
                fps = localFps.Min();

            string text = _vbvBox?.Text.Trim() ?? "";
            if (!int.TryParse(text, out int kbps))
            {
                _vbvPreview.Foreground = new SolidColorBrush(Color.FromRgb(0xDC, 0x26, 0x26));
                _vbvPreview.Text = "请填整数：-1 = 按分辨率自动（默认）；0 = 不限制；大于 0 = 固定 kbps";
                return;
            }
            if (kbps < 0)
            {
                _vbvPreview.Foreground = (Brush)FindResource("TextSecondary");
                _vbvPreview.Text =
                    $"按分辨率自动：4K 自动档约 415 KB/帧，高于单帧承载参考 "
                    + $"{kTransportCapacityKb:0} KB（该参考来自网络路径的实测，仅供参考）。";
                return;
            }
            if (kbps == 0)
            {
                _vbvPreview.Foreground = (Brush)FindResource("TextSecondary");
                _vbvPreview.Text = "0 = 不限制（帧无上限）。";
                return;
            }

            double kb = kbps / fps / 8.0;
            bool over = kb > kTransportCapacityKb;
            _vbvPreview.Foreground = over
                ? new SolidColorBrush(Color.FromRgb(0xDC, 0x26, 0x26))
                : (Brush)FindResource("TextSecondary");
            // 只报数、不下因果结论：这个参考值来自网络路径的实测，拿它断言
            // "超了就一定出问题"是错的（曾经这么写过，误导过一次排查）。
            _vbvPreview.Text = $"{fps:0} fps 时每帧上限 ≈ {kb:0} KB"
                             + (over
                                ? $"，高于单帧承载参考 {kTransportCapacityKb:0} KB"
                                : $"，低于单帧承载参考 {kTransportCapacityKb:0} KB");
        }

        // ================= 驱动管理页（原 DriverInstallDialog 的逻辑） =================

        private void OnDriverProgress(string id, int step, int total, string desc)
        {
            if (total > 0)
                ProgressBar.Maximum = total;
            ProgressBar.IsIndeterminate = false;
            ProgressBar.Value = step;
            ProgressStepText.Text = $"({step}/{total}) {desc}";
        }

        private void ShowProgress(string firstStep)
        {
            ProgressBar.Value = 0;
            ProgressStepText.Text = firstStep;
            ProgressPanel.Visibility = Visibility.Visible;
        }

        private void HideProgress() => ProgressPanel.Visibility = Visibility.Collapsed;

        /// <summary>从驱动包 INF 的 [Version] 段读 DriverVer（格式 MM/DD/YYYY,version），
        /// 让用户在安装前就能看到驱动日期和版本号。</summary>
        private static (string date, string version)? ReadDriverVer(string id)
        {
            try
            {
                // 驱动资源目录 = <exe>\drivers\<id>\（与后端 DriverResDir 同一约定）
                var dir = Path.Combine(AppContext.BaseDirectory, "drivers", id);
                if (!Directory.Exists(dir))
                    return null;
                var inf = Directory.GetFiles(dir, "*.inf").FirstOrDefault();
                if (inf is null)
                    return null;

                foreach (var raw in File.ReadLines(inf))
                {
                    var line = raw.Trim();
                    if (!line.StartsWith("DriverVer", StringComparison.OrdinalIgnoreCase))
                        continue;
                    var eq = line.IndexOf('=');
                    if (eq < 0) continue;
                    var val = line.Substring(eq + 1).Trim();   // net48 无 Range 切片
                    var comma = val.IndexOf(',');
                    if (comma <= 0) continue;

                    var d = val.Substring(0, comma).Trim();
                    var ver = val.Substring(comma + 1).Trim();
                    // INF 日期是 MM/DD/YYYY，转成 YYYY-MM-DD 更符合中文阅读习惯
                    var p = d.Split('/');
                    if (p.Length == 3)
                        d = $"{p[2]}-{p[0].PadLeft(2, '0')}-{p[1].PadLeft(2, '0')}";
                    return (d, ver);
                }
            }
            catch
            {
                // 读不到就不显示，不影响安装
            }
            return null;
        }

        private void BuildDriverCards()
        {
            foreach (var opt in DriverOptions)
            {
                var state = new TextBlock
                {
                    Text = "检测中...",
                        Foreground = (Brush)FindResource("TextSecondary"),
                    VerticalAlignment = VerticalAlignment.Center,
                    Margin = new Thickness(8, 0, 0, 0),
                };
                var installBtn = new Button { Content = "安装", Style = (Style)FindResource("SmallBtn"), IsEnabled = false };
                var uninstallBtn = new Button { Content = "卸载", Style = (Style)FindResource("SmallBtn"), IsEnabled = false };
                installBtn.Click += async (_, _) => await InstallOneAsync(opt.Id);
                uninstallBtn.Click += async (_, _) => await UninstallOneAsync(opt.Id);

                var head = new StackPanel { Orientation = Orientation.Horizontal };
                head.Children.Add(new TextBlock
                {
                    Text = opt.Name,
                    FontWeight = FontWeights.SemiBold,
                    VerticalAlignment = VerticalAlignment.Center,
                });
                head.Children.Add(state);

                var left = new StackPanel();
                left.Children.Add(head);
                left.Children.Add(new TextBlock
                {
                    Text = opt.Desc,
                    Foreground = (Brush)FindResource("TextSecondary"),
                    TextWrapping = TextWrapping.Wrap,
                    Margin = new Thickness(0, 4, 0, 0),
                });

                // 驱动的日期与版本号（从驱动包 INF 的 DriverVer 读），安装前即可见
                var ver = ReadDriverVer(opt.Id);
                if (ver is not null)
                {
                    left.Children.Add(new TextBlock
                    {
                        Text = $"驱动版本 {ver.Value.version} · 日期 {ver.Value.date}",
                                Foreground = (Brush)FindResource("TextSecondary"),
                        Margin = new Thickness(0, 3, 0, 0),
                    });
                }

                var btns = new StackPanel { Orientation = Orientation.Horizontal, VerticalAlignment = VerticalAlignment.Center };
                btns.Children.Add(installBtn);
                btns.Children.Add(new Border { Width = 6 });
                btns.Children.Add(uninstallBtn);

                var grid = new Grid();
                grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
                grid.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
                Grid.SetColumn(left, 0);
                Grid.SetColumn(btns, 1);
                grid.Children.Add(left);
                grid.Children.Add(btns);

                CardsPanel.Children.Add(new Border { Style = (Style)FindResource("Card"), Child = grid });

                _cards[opt.Id] = (state, installBtn, uninstallBtn);
            }
        }

        private void SetResult(string msg) => ResultText.Text = msg;

        /// <summary>刷新驱动状态 + 测试签名状态。</summary>
        private async Task RefreshDriversAsync()
        {
            _driversLoaded = true;
            SetResult("正在检测驱动状态...");
            foreach (var (_, (state, _, _)) in _cards)
            {
                state.Text = "检测中...";
                state.Foreground = (Brush)FindResource("TextSecondary");
            }
            bool queried = await _vm.RefreshDriversAsync();

            foreach (var (id, (state, install, uninstall)) in _cards)
            {
                var d = _vm.Drivers.FirstOrDefault(x => x.Id == id);
                if (d is null)
                {
                    // 后端没有上报这个 id（旧版后端 / 查询失败 / id 不匹配）时，安装按钮
                    // 默认是禁用的，点击会"毫无反应"。这里保持可点击，让点击至少能得到
                    // 一个明确结果（例如后端返回"未知驱动"），而不是静默无响应。
                    state.Text = "未知（后台未上报该驱动）";
                    state.Foreground = (Brush)FindResource("TextSecondary");
                    install.IsEnabled = true;
                    uninstall.IsEnabled = false;
                    continue;
                }
                state.Text = d.Installed ? (d.Running ? "已运行" : "已安装") : "未安装";
                state.Foreground = (Brush)FindResource(d.Installed ? "Accent" : "TextSecondary");
                install.IsEnabled = !d.Installed;
                /* 【卸载前先看设备】还有已加载的设备时，设备节点占着驱动包，卸载必然
                 * 失败 —— 直接把按钮置灰并在状态里说清原因（别等用户点了才报错；
                 * 后台同样有一道拦截，防止 IPC 直接调用绕过界面）。 */
                uninstall.IsEnabled = d.Installed && !HasLoadedDevices();
                if (d.Installed && HasLoadedDevices())
                    state.Text += "（有已加载的设备，卸载设备后才能卸载驱动）";
            }
            await RefreshTestSigningAsync();
            // 查询失败时不能只显示"就绪"：否则卡片停在"未知"、按钮不可用，
            // 用户会以为"点击安装没反应"。这里明确提示失败并指引重试。
            SetResult(queried ? "就绪" : "驱动状态查询失败（后台不可用），可点“重新检测”重试");
        }

        private async Task RefreshTestSigningAsync()
        {
            // 后台没运行时不去问：CheckTestSigningAsync 把"查询失败"也返回 false，
            // 直接采信会显示成"未开启"，用户就会去做一次毫无必要的重启。
            if (!_vm.BackendRunning)
            {
                TsDot.Fill = new SolidColorBrush(Color.FromRgb(0x9C, 0xA3, 0xAF));
                TsText.Text = "测试签名状态未知（后台未运行），可点“重新检测”重试";
                return;
            }
            bool enabled = await _vm.CheckTestSigningAsync();
            TsDot.Fill = new SolidColorBrush(enabled ? Color.FromRgb(0x22, 0xC5, 0x5E)
                                                      : Color.FromRgb(0x9C, 0xA3, 0xAF));
            TsText.Text = enabled ? "测试签名已开启"
                                  : "测试签名未开启";
        }

        private async Task InstallOneAsync(string id)
        {
            // ① 先确认后台在跑：后台没开时所有 IPC 查询都拿不到真实值，
            //    此时问测试签名只会得到 false，再解读成"需要开启测试签名并重启"，
            //    重启完问题依旧 —— 必须先在这里挡掉。
            if (!_vm.BackendRunning)
            {
                SetResult("后台未运行：请先启动后台（工具条“启动后台”），再安装驱动");
                return;
            }

            // ② 后台确认在跑之后，测试签名的返回值才可信：vcambus 先看测试签名
            if (id == "vcambus" && !await _vm.CheckTestSigningAsync())
            {
                var r = MessageBox.Show(this,
                    "安装 VCamBus 需要开启 Windows 测试签名并重启电脑。\n\n是否立即开启测试签名并重启？\n（重启后程序会自动继续安装 VCamBus）",
                    "需要开启测试签名", MessageBoxButton.YesNo, MessageBoxImage.Question);
                if (r != MessageBoxResult.Yes)
                {
                    SetResult("已取消 VCamBus 安装（测试签名未开启）");
                    return;
                }
                var (ok, err) = await _vm.EnableTestSigningAndRebootAsync("vcambus");
                if (!ok)
                {
                    SetResult($"开启测试签名失败：{err}");
                    return;
                }
                SetResult("测试签名已开启，电脑即将重启。重启后会自动继续安装 VCamBus。");
                return; // 即将重启
            }

            // 安装全程约 15 秒（含 3s + 10s 的固定等待），期间禁用按钮并显示进度
            SetBusy(true);
            ShowProgress("正在开始安装…");
            SetResult($"正在安装 {id} ...");

            var (ok2, err2) = await _vm.InstallDriverAsync(id);
            HideProgress();
            SetResult(ok2 ? $"{id} 安装成功" : $"{id} 安装失败：{err2}");
            await RefreshDriversAsync();
        }

        private async Task UninstallOneAsync(string id)
        {
            // 与安装同理：后台没开时卸载请求也发不出去，先把原因说清楚。
            if (!_vm.BackendRunning)
            {
                SetResult("后台未运行：请先启动后台（工具条“启动后台”），再卸载驱动");
                return;
            }
            SetBusy(true);
            // 卸载没有分步上报，用不确定进度条
            ProgressBar.IsIndeterminate = true;
            ShowProgress($"正在卸载 {id} ...");
            SetResult($"正在卸载 {id} ...");

            var (ok, err) = await _vm.UninstallDriverAsync(id);
            ProgressBar.IsIndeterminate = false;
            HideProgress();
            SetResult(ok ? $"{id} 卸载完成" : $"{id} 卸载失败：{err}");
            if (!ok)
                // 【必须弹框】失败原因（例如"还有已加载的设备（xxx），请先卸载设备再卸载
                // 驱动"）原来只进后台日志 + 这行小字，用户看不到 —— 直接弹出来。
                MessageBox.Show(this, err ?? "卸载失败（原因未知，详见后台日志）",
                                "卸载驱动失败", MessageBoxButton.OK, MessageBoxImage.Warning);
            await RefreshDriversAsync();
        }

        /// <summary>是否还有【已加载】的设备：有的话驱动包被设备节点占着，卸载会失败。
        /// 界面用它在"卸载"按钮上做前置拦截（后端另有同样口径的拦截）。</summary>
        private bool HasLoadedDevices() => _vm.Cameras.Any(c => c.IsAttached);

        private void SetBusy(bool busy)
        {
            // 卸载按钮：忙时禁用；空闲时还要看"有没有已加载的设备"（有则保持禁用）——
            // 否则操作结束后会把刚置灰的按钮又点亮。
            foreach (var (_, (_, ins, unins)) in _cards)
            {
                ins.IsEnabled = !busy;
                unins.IsEnabled = !busy && !HasLoadedDevices();
            }
        }

        private async void RefreshTsBtn_Click(object sender, RoutedEventArgs e)
        {
            // "重新检测"要连驱动列表一起刷：此前只刷测试签名，驱动状态一旦首次查询
            // 失败（后台刚启动 / 查询超时），卡片会一直停在"未知"、安装按钮不可点，
            // 表现就是"点击安装驱动没反应"。RefreshDriversAsync 末尾会再刷测试签名。
            await RefreshDriversAsync();
        }
    }
}
