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
using System.Text.Json.Nodes;
using System.Text.RegularExpressions;
using System.Windows;
using System.Windows.Controls;
using Microsoft.Win32;
using VNewCam.ViewModels;

namespace VNewCam
{

    public partial class AddCameraDialog : Window
    {
        public string CameraType => "net";   // 本程序只添加 USB/IP 网络摄像头
        public string CameraName => NameBox.Text.Trim();

        /// <summary>解析"宽x高"（兼容 x、X、×），格式错误返回 null。</summary>
        private (int Width, int Height)? Resolution
        {
            get
            {
                var m = Regex.Match(ResolutionBox.Text.Trim(), @"^(\d{1,5})\s*[xX×]\s*(\d{1,5})$");
                if (!m.Success)
                    return null;
                return (int.Parse(m.Groups[1].Value), int.Parse(m.Groups[2].Value));
            }
        }

        // 注意：不能叫 Width / Height —— Window 已经有两个同名依赖属性（窗口尺寸），
        // 用 new 遮蔽后，任何 C# 代码写 dlg.Width 拿到的都是【分辨率】而不是窗口宽度，
        // 极易误用（XAML 走依赖属性所以看不出来）。故显式加 Res 前缀。
        public int ResWidth => Resolution?.Width ?? 640;
        public int ResHeight => Resolution?.Height ?? 480;
        /// <summary>帧率：素材常是 29.97/59.94 这类小数，而配置与后端字段是整数，
        /// 所以这里按 double 解析后四舍五入取整（"29.97" -> 30），不再直接判失败。
        /// 早期用 int.TryParse，小数一律变 0 弹"帧率必须为正数"，既误导又保存不了。</summary>
        public int Fps
        {
            get
            {
                var t = FpsBox.Text.Trim();
                if (double.TryParse(t, System.Globalization.NumberStyles.Float,
                                    System.Globalization.CultureInfo.InvariantCulture, out var v) && v > 0)
                    return (int)Math.Round(v);
                return 0;
            }
        }
        /// <summary>本次提交的视频文件列表。
        /// 添加模式：输入框里的那一个文件（空 = 彩条），规格（分辨率/帧率）以它为准。
        /// 编辑模式：摄像头【原有列表原样回传】—— 本对话框不负责改文件（改文件走
        /// 主列表双击），否则只回传首项会把整张播放列表截断。</summary>
        public List<string> VideoPaths =>
            _editPaths ?? (VideoPath.Length > 0 ? new List<string> { VideoPath } : new List<string>());

        /// <summary>编辑模式的原始播放列表（null = 添加模式）。</summary>
        private List<string>? _editPaths;

        /// <summary>编辑模式待探测的视频文件（"" = 添加模式）。视频文件框在编辑态是
        /// 禁用的、不会再走 OnBrowseVideo，所以"文件是否含音轨"要靠它单独探一次 ——
        /// 否则这条配置当初没启用音频时，编辑态永远看不到"是否添加声音"。</summary>
        private string _editProbePath = "";

        // ---- 设备 GUID ----
        // 每台【设备】一个 GUID（不是每个配置一个）：视频设备（UVC/CC10）一个，
        // 启用麦克风时音频设备（UAC/CC20）再单独一个 —— 两者【不共用】。
        // 添加配置时就生成、随 addCamera 一起下发并持久化；以后改分辨率/格式/端口
        // 都不变（重插也被驱动认作同一台设备）。见 docs/GUID-上层接入指南.md。
        private string _videoGuid = "";
        private string _audioGuid = "";

        /// <summary>视频设备（UVC/CC10）的固定 GUID。</summary>
        public string VideoGuid => _videoGuid;

        /// <summary>音频设备（UAC/CC20）的固定 GUID；未启用麦克风时为空串。
        /// 首次启用时生成一次并固定，之后改配置不变。</summary>
        public string AudioGuid
        {
            get
            {
                if (!AudioEnabled)
                    return "";
                if (string.IsNullOrEmpty(_audioGuid))
                    _audioGuid = Guid.NewGuid().ToString();
                return _audioGuid;
            }
        }

        /// <summary>视频文件（单值；仅添加模式可编辑）。</summary>
        public string VideoPath => VideoBox.Text.Trim();
        /// <summary>帧格式（与 FormatBox 项顺序一致）：0=yuy2 1=mjpeg。
        /// 只有这两路 —— USB/IP 复合库（usbip_composite.h）只实现 YUY2 与 MJPEG 两种
        /// 格式描述符，H.264 / H.265 / NV12 都做不到，以前选了也会被后端静默出成 MJPEG。</summary>
        public string Format => FormatBox.SelectedIndex == 1 ? "mjpeg" : "yuy2";

        /// <summary>USB 版本："2.0" / "3.0"。</summary>
        public string UsbVersion => UsbBox.SelectedIndex == 1 ? "3.0" : "2.0";
        /// <summary>UVC 版本号（描述符 bcdUVC）："1.0" / "1.1" / "1.5"，默认 1.5。
        /// TODO：以后按系统版本判断 —— Windows 7 的 USB 视频栈只认到 UVC 1.1，
        /// 那时应把可选项限制为 1.0 / 1.1 并默认 1.1。
        /// 注：YUY2 / MJPEG 两种帧格式在 1.0 / 1.1 / 1.5 下都可用，不受版本限制。</summary>
        public string UvcVersion => UvcBox.SelectedIndex switch
        {
            0 => "1.0",
            1 => "1.1",
            _ => "1.5",
        };
        // ---- 本摄像头独立的画质 ----
        // 界面只有一个"画质"输入框，且只有 MJPEG 用它（1-100）；YUY2 未压缩、不经过
        // 编码器，没有可调项。
        // -1 = 跟随全局（设置 → 编解码参数）。

        /// <summary>画质输入框的原始值：空 / 非法 = -1（跟随全局），越界夹到 1-100。</summary>
        private int QualityOpt => ParseOptInt(QualityBox.Text, 1, 100);

        // 按【下拉索引】取值：只有 MJPEG（索引 1）有本摄像头独立的画质。
        public int MjpegQuality => FormatBox.SelectedIndex == 1 ? QualityOpt : -1;

        // ---- 虚拟麦克风（UAC，可选）----
        // 仅当所选视频文件【含音轨】时，麦克风卡与"是否添加声音"勾选框才出现；
        // 勾选后才展开采样率 / 声道配置（见 ApplyAudioAvailability / OnAudioToggled）。
        /// <summary>是否把文件音轨送虚拟麦克风：未勾选 / 文件无音轨 = false。</summary>
        public bool AudioEnabled =>
            AudioCard.Visibility == Visibility.Visible &&
            AudioEnableCheck.Visibility == Visibility.Visible &&
            AudioEnableCheck.IsChecked == true;
        /// <summary>采样率（Hz）：取可编辑下拉的文本（选文件后已自动填入文件真实值）。
        /// 手输非法值按 48000 兜底，范围 8000..192000。</summary>
        public int AudioRate
        {
            get
            {
                var t = AudioRateBox.Text?.Trim() ?? "";
                if (!int.TryParse(t, out int r))
                    return 48000;
                if (r < 8000) r = 8000;
                if (r > 192000) r = 192000;
                return r;
            }
        }
        /// <summary>声道数：1 = 单声道，2 = 立体声。</summary>
        public int AudioChannels => AudioChBox.SelectedIndex == 1 ? 2 : 1;

        /// <summary>勾选/取消"是否添加声音"：勾选才展开麦克风配置（采样率 / 声道）。</summary>
        private void OnAudioToggled(object sender, RoutedEventArgs e)
        {
            // 解析 XAML 期间 AudioConfigPanel 可能尚未构造（勾选框定义在它前面），判空兜底
            if (AudioConfigPanel is null)
                return;
            AudioConfigPanel.Visibility = AudioEnableCheck.IsChecked == true
                ? Visibility.Visible : Visibility.Collapsed;
        }

        /// <summary>按所选文件是否含音轨显示 / 隐藏麦克风卡。无音轨则整张卡收起、
        /// 勾选清空 —— 行为与纯视频完全一致。</summary>
        private void ApplyAudioAvailability(bool hasAudio)
        {
            AudioCard.Visibility = hasAudio ? Visibility.Visible : Visibility.Collapsed;
            AudioEnableCheck.Visibility = hasAudio ? Visibility.Visible : Visibility.Collapsed;
            if (!hasAudio)
            {
                AudioEnableCheck.IsChecked = false;
                AudioConfigPanel.Visibility = Visibility.Collapsed;
            }
        }

        /// <summary>编辑模式：视频文件框被禁用、不会再触发 OnBrowseVideo，所以在这里
        /// 单独探一次源文件，两个用途：
        ///   ① 文件是否含音轨 —— 否则这条配置当初没勾"添加声音"时，编辑态就永远看不到
        ///      那个勾选框，也就改不了麦克风配置。
        /// 只读探测，不改动已保存的分辨率 / 帧率 / 帧格式。</summary>
        private async System.Threading.Tasks.Task ProbeEditSourceAsync()
        {
            if (_editPaths is null || _editProbePath.Length == 0)
                return;                                  // 添加模式 / 彩条：无需处理

            var info = await _vm.ProbeVideoAsync(_editProbePath);
            if (info is not { } v)
                return;
            if (AudioEnableCheck.IsChecked != true && v.HasAudio)
                ApplyAudioAvailability(true);            // 露出勾选框（默认不勾，用户自行决定）
        }

        /// <summary>解析可留空的整数输入框：留空返回 -1，超范围返回边界值。</summary>
        private static int ParseOptInt(string text, int lo, int hi)
        {
            var t = text?.Trim() ?? "";
            if (t.Length == 0)
                return -1;
            if (!int.TryParse(t, out int v))
                return -1;
            return v < lo ? lo : (v > hi ? hi : v);
        }

        /// <summary>把整数回填到输入框（-1 显示为留空）。</summary>
        private static void SetOptInt(TextBox box, int v)
        {
            box.Text = v < 0 ? "" : v.ToString(System.Globalization.CultureInfo.InvariantCulture);
        }

        private readonly MainViewModel _vm;

        // ---- 全局画质（设置 → 编解码参数），用于预填上面的"画质"输入框 ----
        // 取值口径与设置页一致：未配置 / 越界都按界面默认值（MJPEG 95）显示，
        // 免得出现"设置页写着 95、添加摄像头却是空白"这种对不上的情况。
        private int _globalMjpegQuality = 95;

        /// <summary>最近一次由程序自动填进"画质"框的文本。用户改动后就不一致了，
        /// 据此区分"自动预填的值"与"用户自己填的值"。</summary>
        private string _autoQuality = "";

        /// <summary>编辑模式：预填该摄像头现有参数，标题/按钮改为"编辑/保存"。</summary>
        public AddCameraDialog(MainViewModel vm, CameraItemVm cam) : this(vm)
        {
            Title = "编辑摄像头";
            OkButton.Content = "保存";
            // 本程序只管理 USB/IP 网络摄像头，模式固定为网络。
            NetRadio.IsChecked = true;

            NameBox.Text = cam.Name;
            ResolutionBox.Text = $"{cam.Width}x{cam.Height}";
            FpsBox.Text = cam.Fps.ToString();
            // 视频文件在这里只展示、不允许修改（改文件请双击主列表行）。
            // 回填首项做展示，同时把整张播放列表原样留着回传，避免保存时被截断。
            _editPaths = new List<string>(cam.VideoPaths);
            _editProbePath = cam.VideoPath;   // 编辑态据此判断"是否添加声音"该不该出现
            VideoBox.Text = cam.VideoPath;
            VideoBox.IsEnabled = false;          // 整个文件框禁止（不只是浏览按钮）
            BrowseBtn.IsEnabled = false;
            VideoHintText.Visibility = Visibility.Visible;
            // 帧格式只有两路：只有 "yuy2" 落 YUY2，其余（mjpeg / 老配置里的 nv12、
            // h264、h265、"+mjpeg" 双格式…）一律落 MJPEG —— 与后端
            // Config::SanitizeVideoFormat 的收敛规则一致，后端本来也是按 MJPEG 出图的。
            bool isYuy2 = cam.Format.Trim().ToLowerInvariant() == "yuy2";
            FormatBox.SelectedIndex = isYuy2 ? 0 : 1;
            UsbBox.SelectedIndex = cam.UsbVersion == "3.0" ? 1 : 0;
            UvcBox.SelectedIndex = cam.UvcVersion switch
            {
                "1.0" => 0,
                "1.1" => 1,
                _     => 2,      // 空 / 未知 / "1.5" 都按 1.5（描述符现状）
            };
            // 本摄像头独立的画质（只有 MJPEG 有；-1 显示为留空）。
            // 先清掉"自动预填"标记：下面填的是本摄像头【已保存】的值，不能被当自动值再覆盖
            // —— 否则保存过 95 的摄像头会被全局值静默改写。
            _autoQuality = "";
            SetOptInt(QualityBox, isYuy2 ? -1 : cam.MjpegQuality);
            // 设备 GUID：编辑模式【沿用该摄像头已有的】，改配置不变。
            // 旧配置（升级前没有 GUID）为空的，这里补生成一次，随保存落库固定下来。
            _videoGuid = string.IsNullOrEmpty(cam.VideoGuid) ? Guid.NewGuid().ToString() : cam.VideoGuid;
            _audioGuid = cam.AudioGuid;
            // 麦克风（UAC）：编辑模式下视频文件框是禁用的，无法重新探测音轨，
            // 直接按已保存的配置回填 —— 有过音频就显示勾选框与配置面板。
            if (cam.AudioEnabled)
            {
                AudioCard.Visibility = Visibility.Visible;
                AudioEnableCheck.Visibility = Visibility.Visible;
                AudioEnableCheck.IsChecked = true;
                AudioConfigPanel.Visibility = Visibility.Visible;
                // 采样率下拉已改可编辑：直接回填保存值（任意率都放得下）
                AudioRateBox.Text = cam.AudioRate.ToString();
                AudioChBox.SelectedIndex = cam.AudioChannels >= 2 ? 1 : 0;
            }
            UpdateCodecVisibility();
        }



        public AddCameraDialog(MainViewModel vm)
        {
            InitializeComponent();
            _vm = vm;
            // 添加配置时就把视频设备 GUID 生成好（音频设备 GUID 见 AudioGuid 属性，
            // 仅在启用麦克风时才生成）—— 一次固定，之后改配置/重插都不变。
            _videoGuid = Guid.NewGuid().ToString();
            // 本程序只添加 USB/IP 网络摄像头：固定网络模式，不填充本地驱动下拉，
            // 也不碰隐藏的 LocalRadio（碰它会在 _vm 尚未使用时触发多余的联动）。
            NetRadio.IsChecked = true;
            UpdateCodecVisibility();

            // 全局画质要等窗口显示后再读（读配置走 IPC，是异步的）；读到后就预填"画质"框，
            // 让用户看到一个可直接用的数值，而不是空框。
            Loaded += async (_, _) =>
            {
                await LoadGlobalQualityAsync();
                await ProbeEditSourceAsync();
            };
        }

        /// <summary>读取全局编解码参数，预填"画质"框；后台不可用时保持界面默认值。</summary>
        private async System.Threading.Tasks.Task LoadGlobalQualityAsync()
        {
            var cfg = await _vm.GetConfigAsync();
            if (cfg?["codec"] is JsonObject codec)
            {
                int mq = codec["mjpegQuality"]?.GetValue<int>() ?? -1;
                if (mq is >= 1 and <= 100)
                    _globalMjpegQuality = mq;
            }
            ApplyGlobalQuality();
        }

        /// <summary>把全局 MJPEG 画质填进"画质"输入框（该框只服务 MJPEG）。
        /// 只在框内为空、或框内还是上次自动填的值时填写 —— 用户自己输入的值不覆盖。
        /// 例外：框内的值非法（不在 1-100），留着只会让"确定"被校验拦下，这种也改填全局值。
        /// 其它格式下这个框是禁用的（内容恒为空，见 UpdateCodecVisibility），本条不会被调用到。</summary>
        private void ApplyGlobalQuality()
        {
            if (CodecPanel is null || QualityBox is null)
                return;

            var cur = QualityBox.Text.Trim();
            if (cur.Length > 0 && cur != _autoQuality &&
                int.TryParse(cur, out int cv) && cv >= 1 && cv <= 100)
                return;

            QualityBox.Text = _globalMjpegQuality.ToString(System.Globalization.CultureInfo.InvariantCulture);
            _autoQuality = QualityBox.Text;
        }

        /// <summary>帧格式变化时联动"编码参数"区：YUY2 不做压缩，没有可调项；
        /// MJPEG 只有画质。</summary>
        private void OnFormatChanged(object sender, SelectionChangedEventArgs e)
            => UpdateCodecVisibility();

        /* UVC 版本与帧格式【不做任何联动】：选 1.0 / 1.1 / 1.5 与选 YUY2 / MJPEG
         * 互不影响，各自独立写进描述符。此处不再有 UpdateUvcLink。 */

        private void UpdateCodecVisibility()
        {
            // 【关键】InitializeComponent 解析 XAML 时就会触发本事件 —— FormatBox 的
            // SelectedIndex 在解析阶段赋值，而 CodecPanel 等控件定义在它【后面】，
            // 此刻还是 null。不判空会直接 NullReferenceException，从构造函数抛出后被
            // 全局异常处理吞掉（Handled=true），表现为"点添加摄像头毫无反应"。
            if (CodecPanel is null || QualityLabel is null)
                return;

            // SelectedIndex: 0=YUY2 1=MJPEG
            // 画质区【常驻】：整块隐藏时"画质不见了"，位置一变更容易被当成丢控件。
            // 现在始终占位，不适用时置灰 + 文字说明。
            CodecPanel.Visibility = Visibility.Visible;
            bool show = FormatBox.SelectedIndex == 1;   // 只有 MJPEG 有可调画质
            if (!show)
            {
                // YUY2 是未压缩格式，根本不过编码器。
                QualityLabel.Text = "画质（未压缩，无编码参数）";
                QualityBox.IsEnabled = false;
                QualityBox.Text = "";
                QualityBox.Tag = "该格式无编码参数";
                QualityBox.ToolTip = "YUY2 是未压缩格式，不经过编码器，没有可调的画质。";
                return;
            }

            // 走到这里只剩 MJPEG（索引 1）。
            QualityLabel.Text = "画质（1-100）";
            QualityBox.IsEnabled = true;
            QualityBox.Tag = "留空 = 跟随全局设置";
            QualityBox.ToolTip = "默认取「设置 → 编解码参数」里的全局值，可在此单独修改";
            // 框里若还是自动预填的值就换成当前的全局值
            ApplyGlobalQuality();
        }

        /// <summary>选择视频文件（只能选一个）。选完后按它自动填分辨率 / 帧率 ——
        /// 摄像头的规格就以这个文件为准；以后（双击主列表行）再添加的文件必须同规格。</summary>
        private async void OnBrowseVideo(object sender, RoutedEventArgs e)
        {
            var dlg = new OpenFileDialog
            {
                Filter = "视频文件|*.mp4;*.avi;*.mkv;*.mov;*.wmv;*.flv|所有文件|*.*",
                Title = "选择视频文件",
            };
            if (dlg.ShowDialog(this) != true)
                return;
            VideoBox.Text = dlg.FileName;

            // 自动填充分辨率/帧率（由后端 probeVideo 探测）。
            // 【帧格式不随源编码变】：后端只有 YUY2 / MJPEG 两路，源是什么编码都得由
            // 库内解码后再出，所以自动挑格式只会覆盖用户的选择，没有意义。
            var info = await _vm.ProbeVideoAsync(dlg.FileName);
            if (info is not { } v)
            {
                MessageBox.Show("无法识别该视频文件的大小与格式，请手动填写。", "VNewCam",
                                MessageBoxButton.OK, MessageBoxImage.Warning);
                return;
            }
            ResolutionBox.Text = $"{v.Width}x{v.Height}";
            if (v.Fps > 0)
                // 帧率直接显示取整后的值：素材常见 29.97 / 59.94，而配置与后端字段是
                // 整数，保存时本就会四舍五入。显示小数会让人以为存的是小数（"明明
                // 填了 59.94 怎么变成 60"），这里在探测阶段就四舍五入，所见即所存。
                FpsBox.Text = ((int)Math.Round(v.Fps)).ToString(
                    System.Globalization.CultureInfo.InvariantCulture);
            // 文件是否含音轨：有才出现"是否添加声音"，没有则整张麦克风卡隐藏。
            ApplyAudioAvailability(v.HasAudio);
            // 音频参数自动填进配置：用文件的真实采样率/声道 —— 麦克风声明率与文件
            // 一致时源引擎不用重采样，音视频时间轴天然对齐（不同步的主因就是这里
            // 的率不一致）。填的是文件真实值，用户仍可手动改。
            if (v.HasAudio)
            {
                if (v.AudioRate > 0)
                    AudioRateBox.Text = v.AudioRate.ToString();
                if (v.AudioChannels > 0)
                    AudioChBox.SelectedIndex = v.AudioChannels >= 2 ? 1 : 0;
            }
        }

        /// <summary>参数不合法时统一提示（挂在对话框上，保证不被主窗口盖住）。</summary>
        private void Warn(string msg)
            => MessageBox.Show(this, msg, "VNewCam", MessageBoxButton.OK, MessageBoxImage.Warning);

        /// <summary>确定前的合法性检查：每一项都先验一遍，不合格就明确告诉哪里不对。</summary>
        private void OnOk(object sender, RoutedEventArgs e)
        {
            // ---- 名称 ----
            if (CameraName.Length == 0)
            { Warn("请输入摄像头名称"); return; }
            if (CameraName.Length > 64)
            { Warn("摄像头名称最多 64 个字符"); return; }
            // 设备名里带英文逗号会破坏 ffmpeg dshow 的解析（库内默认名特意避开逗号）
            if (CameraName.Contains(','))
            { Warn("摄像头名称不能包含英文逗号（会破坏 ffmpeg / dshow 的名字解析）"); return; }

            // ---- 图像大小 ----
            if (Resolution is not { } r)
            { Warn("图像大小格式应为 宽x高，例如 640x480"); return; }
            if (r.Width < 16 || r.Height < 16 || r.Width > 8192 || r.Height > 8192)
            { Warn("图像大小的宽和高必须在 16-8192 之间"); return; }
            // 后端与编码器都按偶数处理（YUV420P 直接拒绝奇数），奇数填进来会被静默改小，
            // 不如在这里就挡掉。
            if ((r.Width & 1) != 0 || (r.Height & 1) != 0)
            { Warn("宽和高必须是偶数（YUV420P 限制，例如 641 请改成 640）"); return; }

            // ---- 帧率 ----
            if (Fps <= 0)
            { Warn("帧率必须为正数（小数会自动取整，例如 29.97 → 30）"); return; }
            if (Fps > 240)
            { Warn("帧率超出范围（1-240）"); return; }

            // ---- 画质（只在 MJPEG 下可填，1-100）----
            // YUY2 下这个框是禁用的（保存为"跟随全局"），不需要校验。
            if (CodecPanel.Visibility == Visibility.Visible && QualityBox.IsEnabled)
            {
                var q = QualityBox.Text.Trim();
                if (q.Length > 0)
                {
                    if (!int.TryParse(q, out int qv))
                    { Warn("画质必须是整数"); return; }
                    if (qv < 1 || qv > 100)
                    { Warn("画质必须在 1-100 之间（MJPEG）"); return; }
                }
            }

            DialogResult = true;
        }

        private void OnCancel(object sender, RoutedEventArgs e)
        {
            DialogResult = false;
        }
    }
}
