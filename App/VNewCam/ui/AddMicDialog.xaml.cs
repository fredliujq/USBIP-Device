using System;
using System.IO;
using System.Windows;
using Microsoft.Win32;
using VNewCam.ViewModels;

namespace VNewCam
{

    /// <summary>"添加 / 编辑麦克风"对话框。
    ///
    /// 麦克风 = 后端 type="mic" 的设备：只挂一台 UAC 虚拟麦克风（不出视频），由**新麦克风
    /// 设备库**（MicDevice / micdev-D.dll，API 前缀 VCamMicDev*）实现。
    ///
    /// 音源三选一（库内优先级：外部 PCM > 音频文件 > 库内合成音），本对话框管中间那档：
    ///   · 选了音源文件 → 挂载时后端调 VCamMicDevSetFile，由库解码并循环播放；
    ///   · 留空         → 库内合成音（440Hz 测试音）。
    /// 选完文件按文件真实参数自动回填采样率 / 声道：设备与文件一致就不必在库内重采样。
    /// </summary>
    public partial class AddMicDialog : Window
    {
        private readonly MainViewModel _vm;

        /// <summary>麦克风名称（报给驱动的设备名 iProduct）。</summary>
        public string MicName => NameBox.Text.Trim();

        /// <summary>音源音频文件路径（空 = 库内合成音）。</summary>
        public string AudioFile => AudioBox.Text.Trim();

        /// <summary>采样率（Hz）：取可编辑下拉的文本；手输非法值按 48000，范围 8000..192000。</summary>
        public int AudioRate
        {
            get
            {
                var t = RateBox.Text?.Trim() ?? "";
                if (!int.TryParse(t, out int r))
                    return 48000;
                if (r < 8000) r = 8000;
                if (r > 192000) r = 192000;
                return r;
            }
        }

        /// <summary>声道数：1 = 单声道，2 = 立体声。</summary>
        public int AudioChannels => ChBox.SelectedIndex == 1 ? 2 : 1;

        /// <summary>音量 0..100（100 = 原始）。库内在当前音源上施加增益，可运行期再调。</summary>
        public int AudioVolume => Math.Max(0, Math.Min(100, (int)Math.Round(VolSlider.Value)));

        /// <summary>USB 版本："2.0" / "3.0"。</summary>
        public string UsbVersion => UsbBox.SelectedIndex == 1 ? "3.0" : "2.0";

        // 设备 GUID：每台麦克风一个，添加配置时生成、之后不改（改配置 / 重插都被驱动
        // 认作同一台设备）。与复合后端的音频设备 GUID 同义。
        private string _audioGuid = "";

        public string AudioGuid
        {
            get
            {
                if (string.IsNullOrEmpty(_audioGuid))
                    _audioGuid = Guid.NewGuid().ToString();
                return _audioGuid;
            }
        }

        public AddMicDialog(MainViewModel vm)
        {
            InitializeComponent();
            _vm = vm;
            _audioGuid = Guid.NewGuid().ToString();
        }

        /// <summary>编辑模式：预填现有参数（音源文件 / 采样率 / 声道 / 音量 / USB 版本）。</summary>
        public AddMicDialog(MainViewModel vm, CameraItemVm cam) : this(vm)
        {
            Title = "编辑麦克风";
            OkButton.Content = "保存";

            NameBox.Text = cam.Name;
            AudioBox.Text = cam.AudioFile;
            RateBox.Text = cam.AudioRate.ToString(System.Globalization.CultureInfo.InvariantCulture);
            ChBox.SelectedIndex = cam.AudioChannels >= 2 ? 1 : 0;
            VolSlider.Value = cam.AudioVolume;
            UsbBox.SelectedIndex = cam.UsbVersion == "3.0" ? 1 : 0;
            // 沿用该麦克风已有的 GUID（旧配置没有就补一个，随保存固定下来）
            _audioGuid = string.IsNullOrEmpty(cam.AudioGuid) ? Guid.NewGuid().ToString() : cam.AudioGuid;
        }

        /// <summary>选择音源文件：选完探测它，按文件真实参数自动回填采样率 / 声道。
        /// 探测走新麦克风库的只读接口（只读容器 / 流信息，不解码），与库内播放同一套解析，
        /// 所以回填值一定和库拿到的一致；设备与文件一致就不需要重采样。</summary>
        private async void OnBrowseAudio(object sender, RoutedEventArgs e)
        {
            var dlg = new OpenFileDialog
            {
                Filter = "音频文件|*.wav;*.mp3;*.aac;*.flac;*.m4a;*.ogg;*.wma|所有文件|*.*",
                Title = "选择音源音频文件",
            };
            if (dlg.ShowDialog(this) != true)
                return;
            AudioBox.Text = dlg.FileName;

            var info = await _vm.ProbeAudioAsync(dlg.FileName);
            if (info is not { } a)
            {
                ProbeText.Text = "无法识别该音频文件（或文件里没有音频流），请手动填写采样率 / 声道。";
                return;
            }
            RateBox.Text = a.Rate.ToString(System.Globalization.CultureInfo.InvariantCulture);
            ChBox.SelectedIndex = a.Channels >= 2 ? 1 : 0;
            ProbeText.Text = $"已按文件自动填充：{a.Rate}Hz / {(a.Channels >= 2 ? "立体声" : "单声道")}"
                           + $"，解码位深 {a.Bits}（USB 传输位深固定 16bit，无需修改）";
        }

        /// <summary>参数不合法时统一提示（挂在对话框上，保证不被主窗口盖住）。</summary>
        private void Warn(string msg)
            => MessageBox.Show(this, msg, "VNewCam", MessageBoxButton.OK, MessageBoxImage.Warning);

        private void OnOk(object sender, RoutedEventArgs e)
        {
            if (MicName.Length == 0)
            { Warn("请输入麦克风名称"); return; }
            if (MicName.Length > 64)
            { Warn("麦克风名称最多 64 个字符"); return; }
            // 设备名里带英文逗号会破坏 ffmpeg dshow 的名字解析
            if (MicName.Contains(","))
            { Warn("麦克风名称不能包含英文逗号（会破坏 ffmpeg / dshow 的名字解析）"); return; }

            // 音源文件可留空（库内合成音）；填了就必须存在 —— 否则挂载时库打不开文件、
            // 会静默退回合成音，用户却以为在放这个文件。
            if (AudioFile.Length > 0 && !File.Exists(AudioFile))
            { Warn("音源文件不存在，请重新选择（留空则使用库内合成音）"); return; }

            DialogResult = true;
        }

        private void OnCancel(object sender, RoutedEventArgs e) => DialogResult = false;
    }
}
