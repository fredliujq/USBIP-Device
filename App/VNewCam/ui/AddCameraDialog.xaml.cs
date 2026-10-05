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
        public string CameraType => IsLocal ? "local" : "net";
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

        // ---- 源视频编码（探测得到，用于"帧格式 ↔ 源编码"联动）----
        // _codecPath 是"被探测过的那条路径"：用户手工改了文件框 / 清空之后，_codec 就
        // 不再可信 —— 宁可当"未知"（不限制帧格式），也不能拿旧文件的编码去卡新文件。
        private string _codecPath = "";
        private string _codec = "";        // 小写 ffmpeg 编码名："h264" / "h265" / 其它

        /// <summary>当前要保存的那个源文件的编码；未知返回空串（= 不限制帧格式）。
        /// 添加模式看文件框，编辑模式看原播放列表首项（编辑态文件框是禁用的）。</summary>
        private string ProbedCodec()
        {
            var want = _editPaths is null ? VideoPath : _editProbePath;
            if (want.Length == 0 || _codecPath != want)
                return "";
            return _codec;
        }

        /// <summary>记下"某个文件是哪种编码"，并据此刷新帧格式可用性。
        /// 只更新可用性、不改已保存的格式值（编辑态回填期尤其不能改，见 VNC-03）。</summary>
        private void ApplySourceCodec(string path, string? fmt)
        {
            var f = (fmt ?? "").Trim().ToLowerInvariant();
            if (f == "hevc") f = "h265";        // 探测侧可能返回 ffmpeg 的编码名
            _codecPath = path ?? "";
            _codec     = f;
            UpdateFormatAvailability(userDriven: false);
        }

        /// <summary>帧格式（idx：3=H.264 / 4=H.265）能不能配当前源视频。
        /// 只有源本身是【同名编码】才允许 —— 264 素材配 264 摄像头、265 配 265 才是
        /// 直通；一旦源与格式不是同一种，出 264/265 码流就得在库内先解码再重新编码，
        /// 而产品不做这件事（那套编码参数已从产品移除）。所以：
        ///   源是 H.264 -> 只能配 H.264 格式（配 H.265 也不许）；
        ///   源是 H.265 -> 只能配 H.265 格式；
        ///   源是别的编码（MJPEG / MPEG4 / …）-> 264 / 265 两种格式都不许。
        /// 源未知（彩条 / 还没探测过）不限制。
        /// 【只卡 264/265 格式】：264/265 素材配 MJPEG / YUY2 / NV12 仍是正常用法
        /// （解码后现编），不在这里限制。</summary>
        private bool FormatAllowedForSource(int idx)
        {
            string c = ProbedCodec();
            if (c.Length == 0)
                return true;                 // 彩条 / 源未知：不限制
            if (idx == 3)
                return c == "h264";
            if (idx == 4)
                return c == "h265";
            return true;                     // 非 264/265 格式：一律允许
        }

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
        /// <summary>帧格式（与 FormatBox 项顺序一致）：
        /// 0=yuy2 1=nv12 2=mjpeg 3=h264 4=h265。
        /// 勾选"同时提供 MJPEG"时拼成 "h264+mjpeg" / "h265+mjpeg" —— 双格式不再单独占
        /// 一种格式，而是"在所选压缩格式之上再声明一路 MJPEG（idx1，兼容腿）"。
        /// 兼容腿用 MJPEG 不用 NV12：MJPEG 是压缩帧，没有"未压缩行宽必须 256 对齐"
        /// 的约束（NV12/YUY2 在 DShow/GraphEdit 上会逐行错位，实测 NV12 1920x1080 /
        /// 640x480、YUY2 320x240 错位，1280x720 正常）。
        /// 【注意】"哪些应用支持 / 不支持压缩格式"未做穷举验证，不作断言。</summary>
        public string Format
        {
            get
            {
                var f = FormatBox.SelectedIndex switch
                {
                    1 => "nv12",
                    2 => "mjpeg",
                    3 => "h264",
                    4 => "h265",
                    _ => "yuy2",
                };
                return DualMjpeg ? f + "+mjpeg" : f;
            }
        }

        /// <summary>是否勾选"同时提供 MJPEG"。只有 H.264 / H.265 有这一项 ——
        /// 其余格式下复选框是隐藏 + 未勾选的（见 UpdateCodecVisibility）。</summary>
        private bool DualMjpeg => DualCheck.IsChecked == true && FormatBox.SelectedIndex is 3 or 4;
        /// <summary>USB 版本："2.0" / "3.0"。</summary>
        public string UsbVersion => UsbBox.SelectedIndex == 1 ? "3.0" : "2.0";
        /// <summary>UVC 版本号（描述符 bcdUVC）："1.0" / "1.1" / "1.5"，默认 1.5。
        /// TODO：以后按系统版本判断 —— Windows 7 的 USB 视频栈只认到 UVC 1.1，
        /// 那时应把可选项限制为 1.0 / 1.1 并默认 1.1。
        /// 注：帧基格式 H.264/H.265 在 1.0/1.1 下同样可用，不受版本限制。</summary>
        public string UvcVersion => UvcBox.SelectedIndex switch
        {
            0 => "1.0",
            1 => "1.1",
            _ => "1.5",
        };
        /// <summary>挂载驱动 id（仅本地模式有效；未选返回空串）。
        /// 下拉里只会有能做本地摄像头的驱动（见 LocalDriverIds），不会再出现 "auto"、
        /// 或已改名的旧 "usbip-win" 这类占位值。</summary>
        public string Driver => DriverBox.SelectedItem is ComboBoxItem { Tag: string tag } ? tag : "";

        // ---- 本摄像头独立的画质 ----
        // 界面只有一个"画质"输入框，且只有 MJPEG 用它（1-100）。H.264 / H.265 / 双格式
        // 都没有可调项：目标是 H.264/H.265 时与源视频编码相同即直通、不经过编码器，
        // 产品自身不做 H.264/H.265 编码，所以没有"本摄像头画质"这回事。
        // -1 = 跟随全局（设置 → 编解码参数）。平均码率不按摄像头设置。

        /// <summary>画质输入框的原始值：空 / 非法 = -1（跟随全局），越界夹到 1-100。</summary>
        private int QualityOpt => ParseOptInt(QualityBox.Text, 1, 100);

        // 按【下拉索引】取值：只有 MJPEG（索引 2）有本摄像头独立的画质。
        public int MjpegQuality => FormatBox.SelectedIndex == 2 ? QualityOpt : -1;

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
        ///      那个勾选框，也就改不了麦克风配置；
        ///   ② 源编码 —— 帧格式的可用性要按它判断（见 UpdateFormatAvailability）。
        /// 只读探测，不改动已保存的分辨率 / 帧率 / 帧格式。</summary>
        private async System.Threading.Tasks.Task ProbeEditSourceAsync()
        {
            if (_editPaths is null || _editProbePath.Length == 0)
                return;                                  // 添加模式 / 彩条：无需处理

            var info = await _vm.ProbeVideoAsync(_editProbePath);
            if (info is not { } v)
                return;
            ApplySourceCodec(_editProbePath, v.Format);  // 源编码：只影响格式可用性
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

        private bool IsLocal => LocalRadio.IsChecked == true;

        private readonly MainViewModel _vm;

        // 回填阶段（构造 / 编辑时预填）标志。此时 SelectedIndex 的变化是程序设值，
        // 不是用户选择，绝不能据此改动用户已保存的帧格式（见 UpdateFormatAvailability）。
        private bool _loading;

        // ---- 全局画质（设置 → 编解码参数），用于预填上面的"画质"输入框 ----
        // 取值口径与设置页一致：未配置 / 越界都按界面默认值（MJPEG 95）显示，
        // 免得出现"设置页写着 95、添加摄像头却是空白"这种对不上的情况。
        // （H.264 的 CRF / 码率两项已从产品里移除：产品不做 H.264 编码。）
        private int _globalMjpegQuality = 95;

        /// <summary>最近一次由程序自动填进"画质"框的文本。用户改动后就不一致了，
        /// 据此区分"自动预填的值"与"用户自己填的值"。</summary>
        private string _autoQuality = "";

        // ---- 能做"本地摄像头"的驱动 id（界面侧的唯一真源）----
        // 本地摄像头挂在哪条虚拟总线上，取决于装了哪个驱动；历史上可选项有两个：
        //   vcambus  —— 自研虚拟总线（当前唯一可用）
        //   usbip-win —— 旧名字，已随改名变成 usbip-win2，且【usbip-win2 的本地模式
        //                还没做】（它现在只做网络摄像头 / USB-IP 客户端），所以不列。
        // 以后 usbip-win2 的本地模式做好了，往这个数组里加一个 id 即可：
        // 下拉列表、本地模式的启用判断都会自动跟着变（后端 local 分支也要同步支持）。
        private static readonly string[] LocalDriverIds = { "vcambus" };

        /// <summary>编辑模式：预填该摄像头现有参数，标题/按钮改为"编辑/保存"。</summary>
        public AddCameraDialog(MainViewModel vm, CameraItemVm cam) : this(vm)
        {
            Title = "编辑摄像头";
            OkButton.Content = "保存";

            // 基础构造里"未装驱动"会把本地模式禁用并切到网络；编辑时不能因此改掉
            // 摄像头原有类型（驱动列表可能只是还没刷新到），放开选项再按原值回填。
            LocalRadio.IsEnabled = true;
            LocalRadio.ToolTip = null;

            if (cam.Type == "net")
                NetRadio.IsChecked = true;
            else
                LocalRadio.IsChecked = true;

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
            // 双格式保存成 "h264+mjpeg" / "h265+mjpeg"：先按主格式选索引，再勾上 MJPEG
            // （早期写出去的 "+nv12" 也认，那批配置现在按 MJPEG 双格式处理）
            FormatBox.SelectedIndex = cam.Format.ToLowerInvariant() switch
            {
                "nv12"                           => 1,
                "mjpeg"                          => 2,
                "h264" or "h264+mjpeg" or "h264+nv12" => 3,
                "h265" or "h265+mjpeg" or "h265+nv12" => 4,
                _                                => 0,
            };
            DualCheck.IsChecked = cam.Format.ToLowerInvariant() is
                                  "h264+mjpeg" or "h265+mjpeg" or "h264+nv12" or "h265+nv12";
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
            SetOptInt(QualityBox, cam.Format.ToLowerInvariant() == "mjpeg" ? cam.MjpegQuality : -1);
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
            // 回填期间禁止降级：先按 cam.Format 设好 SelectedIndex，再由 SelectDriver
            // 补上 driver 项 —— 后者会触发 OnDriverChanged，若当成"用户切了驱动"，
            // H.264 / 双格式就会被静默改成 MJPEG 并在保存时落库。
            _loading = true;
            SelectDriver(cam.Driver);
            UpdateModeEnabled();
            UpdateFormatAvailability(userDriven: false);
            UpdateCodecVisibility();
            _loading = false;
        }

        /// <summary>选中指定挂载驱动。
        ///
        /// 【只认当前能用的本地驱动 id（LocalDriverIds）】，不在名单里的一律当"没指定"：
        ///   * "auto" —— 网络摄像头的 driver 字段就是这个值（后端默认 / 历史配置）。
        ///     以前会把它当成一项【插进列表】，编辑网络摄像头再改成本地摄像头时，
        ///     下拉里就显示成 "auto"（本地挂载根本没有这条路线）。
        ///   * "usbip-win" —— 旧名字；改名成 usbip-win2 后它的本地模式还没做，也不能选。
        /// 这两种情况都退回"第一个真实驱动项"（网络摄像头随后会被 UpdateModeEnabled
        /// 清空，切回本地时再恢复这一项）。
        ///
        /// 名单内的 id 若当前没装（列表里没有）才补一项，免得编辑时把已保存的驱动值
        /// 悄悄丢掉。</summary>
        private void SelectDriver(string driver)
        {
            if (!string.IsNullOrEmpty(driver) && Array.IndexOf(LocalDriverIds, driver) >= 0)
            {
                foreach (ComboBoxItem item in DriverBox.Items)
                {
                    if (item.Tag is string t && t == driver)
                    {
                        DriverBox.SelectedItem = item;
                        return;
                    }
                }
                var added = new ComboBoxItem { Content = driver, Tag = driver };
                DriverBox.Items.Add(added);
                DriverBox.SelectedItem = added;
                return;
            }

            DriverBox.SelectedIndex = DriverBox.Items.Count > 0 ? 0 : -1;
        }

        public AddCameraDialog(MainViewModel vm)
        {
            InitializeComponent();
            _vm = vm;
            // 添加配置时就把视频设备 GUID 生成好（音频设备 GUID 见 AudioGuid 属性，
            // 仅在启用麦克风时才生成）—— 一次固定，之后改配置/重插都不变。
            _videoGuid = Guid.NewGuid().ToString();
            // 挂载驱动下拉：只列【已安装、且能做本地摄像头】的驱动（见 LocalDriverIds）。
            // 没有"自动"选项：放个 "auto" 进去只会让保存下来的 driver 是个占位值。
            //DriverBox.Items.Add(new ComboBoxItem { Content = "自动选择（优先 vcambus）", Tag = "auto" });
            foreach (var d in _vm.Drivers)
            {
                if (!d.Installed)
                    continue;
                if (Array.IndexOf(LocalDriverIds, d.Id) >= 0)
                    DriverBox.Items.Add(new ComboBoxItem { Content = d.Name, Tag = d.Id });
            }
            // 本地摄像头必须显式选择用哪个驱动添加，避免"没选被默认规则猜"
            _loading = true;
            DriverBox.SelectedIndex = 0;
            UpdateCodecVisibility();
            // 一个能做本地的驱动都没装（例如只装了 usbip-win2）时禁用本地模式。
            // 否则会出现"本地模式 + 驱动下拉为空"，而 H.264 的可用性以前是看这个下拉的取值，
            // 于是被误禁用 —— 表现为"添加摄像头时 H.264 不能选"。
            bool localReady = _vm.Drivers.Any(d => Array.IndexOf(LocalDriverIds, d.Id) >= 0 && d.Installed);
            if (localReady)
            {
                LocalRadio.IsChecked = true;
            }
            else
            {
                LocalRadio.IsEnabled = false;
                // 说明文字已从界面移除（本地/网络并排一行），提示改挂在选项本身上
                LocalRadio.ToolTip = "未安装 VCamBus 驱动，本地摄像头无法挂载（请到“设置 → 驱动管理”安装）";
                NetRadio.IsChecked = true;
            }
            UpdateModeEnabled();
            // 放在模式确定之后：格式可用性取决于"本地/网络"，而不是驱动下拉的内容
            UpdateFormatAvailability(userDriven: false);
            _loading = false;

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

        private void OnModeChanged(object sender, RoutedEventArgs e)
        {
            UpdateModeEnabled();
            // 模式变了要重算帧格式可用性：切到网络要禁用 H.264（并把它降回 MJPEG），
            // 切回本地要恢复可用。以前这里不刷新，从网络切回本地后 H.264 一直是灰的。
            UpdateFormatAvailability(userDriven: !_loading);
        }

        /// <summary>挂载驱动仅本地模式有意义：切到网络模式时禁用并清空选择，
        /// 切回本地时把之前的驱动选回来（否则"本地→网络→本地"之后下拉是空的，
        /// 保存时会被 OnOk 拦下"请选择用哪个驱动添加"）。</summary>
        private void UpdateModeEnabled()
        {
            bool local = LocalRadio.IsChecked == true;
            DriverGroup.IsEnabled = local;

            if (!local)
            {
                // 记住当前选择，再清空（网络模式不需要驱动）
                if (DriverBox.SelectedIndex >= 0)
                    _lastDriverIndex = DriverBox.SelectedIndex;
                DriverBox.SelectedIndex = -1;
                return;
            }

            // 切回本地：恢复之前的驱动；没有就选第一项
            if (DriverBox.SelectedIndex < 0 && DriverBox.Items.Count > 0)
            {
                int idx = (_lastDriverIndex >= 0 && _lastDriverIndex < DriverBox.Items.Count)
                          ? _lastDriverIndex
                          : 0;
                DriverBox.SelectedIndex = idx;
            }
        }

        // 切到网络模式时暂存的"挂载驱动"下拉索引（见 UpdateModeEnabled）
        private int _lastDriverIndex = -1;

        /// <summary>帧格式变化时联动"编码参数"区：YUY2 不做压缩，没有可调项；
        /// MJPEG 只有画质；H.264 / 双格式给质量与码率。</summary>
        private void OnFormatChanged(object sender, SelectionChangedEventArgs e)
            => UpdateCodecVisibility();

        /* UVC 版本与帧格式【不做任何联动】：选 1.0 / 1.1 / 1.5 与选 H.264 / H.265
         * 互不影响，各自独立写进描述符。此处不再有 UpdateUvcLink。 */

        private void UpdateCodecVisibility()
        {
            // 【关键】InitializeComponent 解析 XAML 时就会触发本事件 —— FormatBox 的
            // SelectedIndex="1" 在解析阶段赋值，而 CodecPanel 等控件定义在它【后面】，
            // 此刻还是 null。不判空会直接 NullReferenceException，从构造函数抛出后被
            // 全局异常处理吞掉（Handled=true），表现为"点添加摄像头毫无反应"。
            if (CodecPanel is null || QualityLabel is null)
                return;

            // SelectedIndex: 0=YUY2 1=NV12 2=MJPEG 3=H.264 4=H.265
            // 画质区【常驻】：以前整块隐藏，切到 YUY2 / NV12 / H.265 就"画质不见了"，
            // 位置一变更容易被当成丢控件。现在改为始终占位，不适用时置灰 + 文字说明。
            int idx = FormatBox.SelectedIndex;
            bool show = idx == 2;              // 只有 MJPEG 有可调画质
            CodecPanel.Visibility = Visibility.Visible;
            if (!show)
            {
                // 3=H.264 / 4=H.265：与源视频编码相同即直通，产品自身不做 H.264/H.265
                // 编码，所以没有"本摄像头画质"；双格式（+MJPEG）同样不在这里设。
                // 其余（YUY2 / NV12）根本不过编码器。
                bool frameBased = idx is 3 or 4;
                QualityLabel.Text = frameBased
                    ? (DualMjpeg ? "画质（双格式：MJPEG 腿用全局值）"
                                 : $"画质（H.{(idx == 3 ? "264" : "265")} 只直通，无编码参数）")
                    : "画质（未压缩，无编码参数）";
                QualityBox.IsEnabled = false;
                QualityBox.Text = "";
                QualityBox.Tag = "该格式无编码参数";
                QualityBox.ToolTip = frameBased
                    ? "格式与源视频编码相同即直通（零转码），编码参数不参与；"
                    + "编码参数只在「设置 → 编解码参数」里设。"
                    : "YUY2 / NV12 是未压缩格式，不经过编码器，没有可调的画质 / 码率。";
            }

            // "同时提供 MJPEG"只在 H.264 / H.265 出现 —— 这两种是帧基压缩格式，
            // 才需要再挂一路 MJPEG（压缩帧，也没有未压缩格式那种"行宽必须 256 对齐"
            // 的约束）。YUY2 / NV12 / MJPEG 不需要兼容腿。
            // 切到别的格式时要把勾清掉，否则下次切回 H.264 会带着上次的选择。
            bool canDual = idx is 3 or 4;
            DualCheck.Visibility = canDual ? Visibility.Visible : Visibility.Collapsed;
            if (!canDual)
                DualCheck.IsChecked = false;

            if (!show)
                return;

            // 走到这里只剩 MJPEG（索引 2）。
            QualityLabel.Text = "画质（1-100）";
            QualityBox.IsEnabled = true;
            QualityBox.Tag = "留空 = 跟随全局设置";
            QualityBox.ToolTip = "默认取「设置 → 编解码参数」里的全局值，可在此单独修改";
            // 框里若还是自动预填的值就换成当前的全局值
            ApplyGlobalQuality();
        }

        /// <summary>切换挂载驱动时联动帧格式可用性（驱动只决定本地路线用哪个实现）。</summary>
        private void OnDriverChanged(object sender, SelectionChangedEventArgs e)
            => UpdateFormatAvailability(userDriven: !_loading);

        /// <summary>刷新"H.264 / 双格式"是否可选，并在必要时把不兼容的格式降回 MJPEG。
        ///
        /// 判据是【本地 / 网络】而不是驱动下拉里的取值：本地走 VCamBus
        /// （vcambus_device.cpp，支持 H.264 / 双格式），网络走 USB/IP 服务器（只有 YUY2 / MJPEG）。
        /// 以前拿 Driver（下拉选中项）判断，一旦下拉为空（驱动状态还没刷新到、或只装了
        /// usbip-win2 而没装 vcambus）H.264 就被禁用 —— 这就是"添加摄像头时 H.264 不能选"。
        ///
        /// <paramref name="userDriven"/> 必须区分【用户操作】与【构造期回填】：
        /// 回填阶段只允许更新可用性、不许改值，否则编辑摄像头时会把已保存的
        /// H.264 / 双格式静默改成 MJPEG 并落库（VNC-03）。
        ///
        /// 除模式外还要看【源视频编码】（见 FormatAllowedForSource）：H.264 / H.265
        /// 格式只有配【同名编码】的源才可选 —— 源是 MJPEG/MPEG4 等于两种都不给，
        /// 264 源不给 265 格式、265 源不给 264 格式。原因是那些组合都要在库内重新
        /// 编码，而产品不做。264/265 素材配 MJPEG / YUY2 / NV12 不受此处限制。</summary>
        private void UpdateFormatAvailability(bool userDriven)
        {
            bool h264Supported = LocalRadio.IsChecked == true;   // 本地 = VCamBus
            // H.264 / H.265 还要看源编码（见 FormatAllowedForSource）：只有同名编码才
            // 可选 —— 源是 264 就只能配 264、是 265 只能配 265、是别的编码两种都不给。
            FmtH264.IsEnabled = h264Supported && FormatAllowedForSource(3);
            // NV12 / H.265 同样只有本地 VCamBus 路线支持（网络 USB/IP 只有 YUY2 / MJPEG）
            FmtNv12.IsEnabled = h264Supported;
            FmtH265.IsEnabled = h264Supported && FormatAllowedForSource(4);
            // 只有用户自己切了模式 / 换了源，才把"当前选不中"的格式降回 MJPEG（索引 2）：
            // 网络只支持 YUY2 / MJPEG，或与源编码不对应（含 264 源配 265 格式这种跨配）。
            if (userDriven)
            {
                int idx = FormatBox.SelectedIndex;
                bool badByMode  = !h264Supported && idx is 1 or 3 or 4;
                bool badByCodec = idx is 3 or 4 && !FormatAllowedForSource(idx);
                if (badByMode || badByCodec)
                    FormatBox.SelectedIndex = 2;
            }
        }

        /// <summary>选择视频文件（只能选一个）。选完后按它自动填分辨率 / 帧率 / 帧格式 ——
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

            // 自动填充分辨率/帧率/格式（参考 VCamLocalGUI probeVideo）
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
            // 按源编码自动选帧格式（VCamBus 下 H.264 / H.265 都能免转码直推）：
            //   H.264      -> 3 (H.264)
            //   H.265/HEVC -> 4 (H.265)
            // 其余（MJPEG / YUY2 / 未知）回落 MJPEG：压缩传输，高分辨率（4K）也能在
            // USB 2.0 带宽内出图；YUY2 未压缩，4K@60 需 ~1GB/s 远超 USB2.0 实际 ISO 带宽。
            // 注意用 ToLowerInvariant：探测返回的编码名大小写不保证统一。
            FormatBox.SelectedIndex = v.Format.ToLowerInvariant() switch
            {
                "h264"              => 3,
                "h265" or "hevc"    => 4,
                _                   => 2,
            };
            // 记住源编码并按它刷新帧格式可用性（源不是 H.264/H.265 时，这两种格式
            // 会被禁用）。这是探测完视频后的程序设值，不是用户切驱动，不触发降级。
            ApplySourceCodec(dlg.FileName, v.Format);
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
            // 后端与编码器都按偶数处理（vcambus 会 & ~1，H.264 的 YUV420P 直接拒绝奇数），
            // 奇数填进来会被静默改小，不如在这里就挡掉。
            if ((r.Width & 1) != 0 || (r.Height & 1) != 0)
            { Warn("宽和高必须是偶数（YUV420P 限制，例如 641 请改成 640）"); return; }

            // ---- 帧率 ----
            if (Fps <= 0)
            { Warn("帧率必须为正数（小数会自动取整，例如 29.97 → 30）"); return; }
            if (Fps > 240)
            { Warn("帧率超出范围（1-240）"); return; }

            // ---- 帧格式 ↔ 源视频编码 ----
            // 帧格式是 H.264 / H.265 时，源视频必须是【同名编码】：264 素材配 264 摄像头、
            // 265 配 265 才是直通；源与格式不同（MJPEG 源配 264，或 264 素材配 265 摄像头
            // 这种跨配）都要在库内先解码再重新编码成 264/265，而产品不做这件事
            // （那套编码参数已从产品移除）。264/265 素材配 MJPEG / YUY2 / NV12 不受限制
            // —— 那是"解码后现编"，属正常用法。
            // 源未知（未选文件 = 彩条，或文件框里的路径没探测过）不限制。
            int fmtIdx = FormatBox.SelectedIndex;
            if (fmtIdx is 3 or 4 && !FormatAllowedForSource(fmtIdx))
            {
                string src = ProbedCodec();
                Warn(src is "h264" or "h265"
                    ? $"源视频是 {src.ToUpperInvariant()}，帧格式只能选对应的 "
                      + $"H.{(src == "h264" ? "264" : "265")} —— 配 "
                      + $"H.{(fmtIdx == 3 ? "264" : "265")} 摄像头要把源重新编码，产品不做。\n"
                      + "也可以改用 MJPEG / YUY2 / NV12 格式（解码后现编）。"
                    : $"源视频不是 H.264/H.265（探测到 {src}），不能选 "
                      + "H.264 / H.265 格式的摄像头（那需要把源重新编码，产品不做）。\n"
                      + "请改用 MJPEG / YUY2 / NV12 格式。");
                return;
            }

            // ---- 画质（只在 MJPEG 下可填，1-100）----
            // 其它格式（H.264/H.265/双格式/YUY2/NV12）下这个框是禁用的（保存为"跟随全局"），
            // 不需要校验。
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

            // ---- 挂载驱动：本地模式必须显式选择（与添加时刻的下拉选中一致）----
            if (IsLocal && Driver.Length == 0)
            { Warn("本地摄像头请选择用哪个驱动添加（vcambus）"); return; }

            DialogResult = true;
        }

        private void OnCancel(object sender, RoutedEventArgs e)
        {
            DialogResult = false;
        }
    }
}
