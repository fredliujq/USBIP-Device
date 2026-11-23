using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Diagnostics;
using System.Globalization;
using System.Linq;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using System.ComponentModel;
using System.IO;
using System.Runtime.CompilerServices;
using System.Windows.Input;
using System.Windows.Media;

namespace VNewCam.ViewModels
{

    /// <summary>INotifyPropertyChanged 基类。</summary>
    public abstract class ObservableObject : INotifyPropertyChanged
    {
        public event PropertyChangedEventHandler? PropertyChanged;

        protected bool Set<T>(ref T field, T value, [CallerMemberName] string? name = null)
        {
            if (EqualityComparer<T>.Default.Equals(field, value))
                return false;
            field = value;
            OnPropertyChanged(name);
            return true;
        }

        protected void OnPropertyChanged([CallerMemberName] string? name = null)
            => PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(name));
    }

    /// <summary>简单 ICommand。</summary>
    public sealed class RelayCommand : ICommand
    {
        private readonly Action<object?> _execute;
        private readonly Func<object?, bool>? _canExecute;

        public RelayCommand(Action<object?> execute, Func<object?, bool>? canExecute = null)
        {
            _execute = execute;
            _canExecute = canExecute;
        }

        public event EventHandler? CanExecuteChanged
        {
            add => CommandManager.RequerySuggested += value;
            remove => CommandManager.RequerySuggested -= value;
        }

        public bool CanExecute(object? parameter) => _canExecute?.Invoke(parameter) ?? true;
        public void Execute(object? parameter) => _execute(parameter);
    }

    /// <summary>摄像头列表项。</summary>
    public sealed class CameraItemVm : ObservableObject
    {
        public int Id { get; init; }

        // 以下字段都可为 set：编辑摄像头时后端 id 不变、列表项不重建，
        // 若字段是只读(init)，改完参数后 UI 仍会显示编辑前的旧值（含视频文件路径，
        // 于是"文件已存在但状态还是不可用"）。
        private string _type = "";
        public string Type
        {
            get => _type;
            set
            {
                if (Set(ref _type, value))
                {
                    OnPropertyChanged(nameof(IsMic));
                    OnPropertyChanged(nameof(HasVolumeControl));
                    OnPropertyChanged(nameof(SpecFormatText));
                    OnPropertyChanged(nameof(AdjustToolTip));
                    // 麦克风与摄像头的"文件 / 状态"不同源（麦克风看音源文件），一起刷新
                    OnPropertyChanged(nameof(VideoText));
                    OnPropertyChanged(nameof(VideoPathsToolTip));
                    OnPropertyChanged(nameof(FileMissing));
                    OnPropertyChanged(nameof(StatusToolTip));
                    OnPropertyChanged(nameof(StatusText));
                }
            }
        }
        /// <summary>纯麦克风设备（type=mic，只出一台 UAC，后端走新麦克风库 MicDevice）。</summary>
        public bool IsMic => Type == "mic" || Type == "usbip-mic";

        /// <summary>是否显示操作列的音量按钮：纯麦克风，或带虚拟麦克风的复合设备。</summary>
        public bool HasVolumeControl => IsMic || AudioEnabled;

        // 操作列音量按钮的图标（矢量几何，不用字体图标）：喇叭。
        private static readonly Geometry VolumeIconGeom =
            Geometry.Parse("M14,3.23V5.29C16.89,6.15 19,8.83 19,12C19,15.17 16.89,17.85 14,18.71V20.77C18,19.86 21,16.28 21,12C21,7.72 18,4.14 14,3.23M16.5,12C16.5,10.23 15.5,8.71 14,7.97V16C15.5,15.29 16.5,13.77 16.5,12M3,9V15H7L12,20V4L7,9H3Z");

        /// <summary>操作列音量按钮图标：喇叭。</summary>
        public Geometry AdjustIconGeom => VolumeIconGeom;

        /// <summary>操作列音量按钮的悬浮提示。</summary>
        public string AdjustToolTip => "调节音量";

        private string _name = "";
        public string Name { get => _name; set => Set(ref _name, value); }

        private int _width, _height, _fps;
        public int Width  { get => _width;  set { if (Set(ref _width, value))  NotifySpec(); } }
        public int Height { get => _height; set { if (Set(ref _height, value)) NotifySpec(); } }
        public int Fps    { get => _fps;    set { if (Set(ref _fps, value))    NotifySpec(); } }

        /// <summary>规格类派生属性一起通知：列表里"规格 / 格式"是合并列，
        /// 麦克风走的音频规格也在同一个属性里。</summary>
        private void NotifySpec()
        {
            OnPropertyChanged(nameof(Spec));
            OnPropertyChanged(nameof(SpecFormatText));
        }

        private string _format = "yuy2";
        public string Format
        {
            get => _format;
            set
            {
                if (Set(ref _format, value))
                {
                    OnPropertyChanged(nameof(FormatText));
                    OnPropertyChanged(nameof(SpecFormatText));
                }
            }
        }

        private string _usbVersion = "";
        public string UsbVersion
        {
            get => _usbVersion;
            set { if (Set(ref _usbVersion, value)) OnPropertyChanged(nameof(UsbText)); }
        }

        // UVC 版本号（描述符 bcdUVC）："1.0" / "1.1" / "1.5"
        private string _uvcVersion = "";
        public string UvcVersion
        {
            get => _uvcVersion;
            set => Set(ref _uvcVersion, value);
        }

        // ---- 视频文件播放列表 ----
        // 顺序即播放顺序（播完最后一个回到第一个）。空列表 = 彩条。
        // VideoPath 保留为"首项"镜像：列表列显示、文件存在性判断都基于整张列表，
        // 而需要单个路径的地方（悬浮提示等）取首项。
        private List<string> _videoPaths = new();
        public List<string> VideoPaths
        {
            get => _videoPaths;
            set
            {
                _videoPaths = value ?? new List<string>();
                _videoPath = _videoPaths.Count > 0 ? _videoPaths[0] : "";
                OnPropertyChanged(nameof(VideoPaths));
                OnPropertyChanged(nameof(VideoPath));
                OnPropertyChanged(nameof(VideoText));
                OnPropertyChanged(nameof(VideoPathsToolTip));
                RefreshStatus();     // 路径变了要立刻重算"文件是否存在"
            }
        }

        private string _videoPath = "";
        /// <summary>播放列表首项（空 = 彩条）。只读：改列表请用 VideoPaths。</summary>
        public string VideoPath => _videoPath;

        // ---- 本摄像头独立的编码参数 ----
        // -1 = 用库内默认 95。只有 MJPEG 画质按摄像头区分：
        // YUY2 是未压缩格式，不经过编码器，没有可调项。
        private int _mjpegQuality = -1;
        public int MjpegQuality
        {
            get => _mjpegQuality;
            set => Set(ref _mjpegQuality, value);
        }

        // ---- 虚拟麦克风（UAC，可选）----
        // 只有所选视频文件【含音轨】、且用户勾选"是否添加声音"时才挂载。
        // 列表据此在摄像头行下方错位显示一条"麦克风"子行（见 MainWindow 的 RowDetails）。
        private bool _audioEnabled;
        public bool AudioEnabled
        {
            get => _audioEnabled;
            // 行详情（麦克风子行）的显隐直接绑定 AudioEnabled，值变化自身即会刷新，
            // 这里无需再额外通知 AudioSpecText（它只依赖采样率 / 声道）。
            // 操作列的音量按钮也看它：有虚拟麦克风才有音量可调。
            set
            {
                if (Set(ref _audioEnabled, value))
                    OnPropertyChanged(nameof(HasVolumeControl));
            }
        }

        private int _audioRate = 48000;
        public int AudioRate
        {
            get => _audioRate;
            set
            {
                if (Set(ref _audioRate, value))
                {
                    OnPropertyChanged(nameof(AudioSpecText));
                    OnPropertyChanged(nameof(SpecFormatText));
                }
            }
        }

        private int _audioChannels = 1;
        public int AudioChannels
        {
            get => _audioChannels;
            set
            {
                if (Set(ref _audioChannels, value))
                {
                    OnPropertyChanged(nameof(AudioSpecText));
                    OnPropertyChanged(nameof(SpecFormatText));
                }
            }
        }

        /// <summary>麦克风规格显示："48000Hz 单声道" / "24000Hz 立体声"。</summary>
        public string AudioSpecText => $"{AudioRate}Hz {(AudioChannels >= 2 ? "立体声" : "单声道")}";

        // ---- 麦克风音量（0..100，100 = 原始）----
        // 列表"麦克风"子行里的滑块双向绑定它；拖动停止后由 MainWindow 防抖下发
        // setMicVolume（已挂载立即生效，未挂载只在下次挂载生效）。后端每次
        // listCameras 会回传保存值，回填时注意别把用户正在拖的值冲掉（见 MainWindow）。
        private int _audioVolume = 100;
        public int AudioVolume
        {
            get => _audioVolume;
            set => Set(ref _audioVolume, value);
        }
        // 注：音量只在列表项创建时由后端初值填充，之后归 UI 所有（见 MainViewModel
        // ApplyCameras 的注释）—— 轮询不回填，避免"回填→ValueChanged→回发"死循环。

        // ---- 设备 GUID（每台设备一个，添加配置时生成、之后不变）----
        /// <summary>视频设备（UVC/CC10）固定 GUID；空 = 旧配置 / 后端未回传。</summary>
        private string _videoGuid = "";
        public string VideoGuid
        {
            get => _videoGuid;
            set => Set(ref _videoGuid, value);
        }

        /// <summary>音频设备（UAC/CC20）固定 GUID；未启用麦克风时为空串。</summary>
        private string _audioGuid = "";
        public string AudioGuid
        {
            get => _audioGuid;
            set => Set(ref _audioGuid, value);
        }

        // ---- 纯麦克风（type == "mic"）的音源文件 ----
        // 音频文件（wav/mp3/aac/flac…）；空 = 后端新麦克风库内的合成音（440Hz 测试音）。
        // 麦克风没有视频文件，列表的"视频文件"列显示的就是它。
        private string _audioFile = "";
        public string AudioFile
        {
            get => _audioFile;
            set
            {
                if (Set(ref _audioFile, value))
                {
                    OnPropertyChanged(nameof(VideoText));
                    OnPropertyChanged(nameof(VideoPathsToolTip));
                    OnPropertyChanged(nameof(FileMissing));
                    OnPropertyChanged(nameof(StatusToolTip));
                    OnPropertyChanged(nameof(StatusText));
                }
            }
        }

        public string Spec => $"{Width}x{Height}@{Fps}";

        /// <summary>列表"规格 / 格式"合并列。
        /// 摄像头 = 视频规格 + 帧格式（"1280x720@30  MJPEG"）；
        /// 麦克风 = 音频规格（"48000Hz 单声道"）—— 麦克风没有视频规格 / 帧格式。</summary>
        public string SpecFormatText => IsMic ? AudioSpecText : $"{Spec}  {FormatText}";

        /// <summary>帧格式显示名：YUY2 / MJPEG，与后端收敛规则一致。</summary>
        public string FormatText => Format.Trim().ToLowerInvariant() switch
        {
            "yuy2"  => "YUY2",
            _       => "MJPEG",
        };
        public string UsbText => string.IsNullOrEmpty(UsbVersion) ? "-" : $"USB {UsbVersion}";
        /// <summary>视频文件显示名：空 = 彩条；多个文件显示"首文件 等 N 个"。
        /// 纯麦克风没有视频文件，这里显示它的音源文件（空 = 库内合成音）。</summary>
        public string VideoText => IsMic
            ? (string.IsNullOrEmpty(_audioFile) ? "库内合成音" : Path.GetFileName(_audioFile))
            : _videoPaths.Count switch
            {
                0 => "彩条",
                1 => Path.GetFileName(_videoPaths[0]),
                _ => $"{Path.GetFileName(_videoPaths[0])} 等 {_videoPaths.Count} 个",
            };

        /// <summary>悬浮提示：摄像头 = 完整播放列表（一行一个，顺序即播放顺序）；
        /// 麦克风 = 音源文件全路径。</summary>
        public string VideoPathsToolTip => IsMic
            ? (string.IsNullOrEmpty(_audioFile) ? "库内合成音（440Hz 测试音）" : "音源文件：" + _audioFile)
            : (_videoPaths.Count == 0
                ? "彩条（未关联视频文件）"
                : "播放顺序：\n" + string.Join("\n", _videoPaths.Select((p, i) => $"{i + 1}. {p}")));

        private string _status = "idle";
        public string Status
        {
            get => _status;
            set
            {
                if (Set(ref _status, value))
                {
                    OnPropertyChanged(nameof(StatusText));
                    OnPropertyChanged(nameof(IsAttached));
                }
            }
        }

        /// <summary>是否已挂载（attached/streaming 均视为挂载中）。
        /// 挂载后挂载按钮禁用、卸载按钮启用；未挂载时相反。</summary>
        public bool IsAttached => Status is "attached" or "streaming";

        /// <summary>网络模式：是否有客户端 usbip attach 连接中（detach 后为 false）。
        /// 本地模式无此概念，后端不下发该字段，默认 true 保持"已挂载"显示。</summary>
        private bool _clientConnected = true;
        public bool ClientConnected
        {
            get => _clientConnected;
            set
            {
                if (Set(ref _clientConnected, value))
                    OnPropertyChanged(nameof(StatusText));
            }
        }

        /// <summary>关联的文件是否缺失（彩条摄像头 / 无音源的麦克风恒为 false）。
        /// 摄像头：播放列表里【任意一个】文件被删掉/改名即为 true；
        /// 麦克风：它的音源文件被删掉/改名即为 true。
        /// 为 true 时状态列显示"不可用"、加载按钮一并禁用。</summary>
        public bool FileMissing => IsMic
            ? (!string.IsNullOrEmpty(_audioFile) && !FileOk(_audioFile))
            : (_videoPaths.Count > 0 && _videoPaths.Any(p => !FileOk(p)));

        /// <summary>状态列悬浮提示：文件缺失时列出缺的那个文件。</summary>
        public string StatusToolTip
        {
            get
            {
                if (IsMic)
                    return string.IsNullOrEmpty(_audioFile) || FileOk(_audioFile)
                        ? ""
                        : "音源文件不存在：\n" + _audioFile;
                if (_videoPaths.Count == 0)
                    return "";
                var missing = _videoPaths.Where(p => !FileOk(p)).ToList();
                return missing.Count == 0
                    ? ""
                    : "关联的视频文件不存在：\n" + string.Join("\n", missing);
            }
        }

        /// <summary>路径非法/无权限时按"正常"处理，避免误报"不可用"。</summary>
        private static bool FileOk(string path)
        {
            try { return File.Exists(path); }
            catch { return true; }
        }

        public string StatusText => FileMissing ? "不可用" : Status switch
        {
            "streaming" => "推流中",
            "attached" => Type == "net" && !ClientConnected ? "就绪" : "已挂载",
            "error" => "错误",
            _ => "空闲",
        };

        /// <summary>列表每次刷新后调用：强制重算与文件相关的状态显示。
        /// 视频文件可能在运行期被删除/改名，而 FileMissing 是计算属性，
        /// 没有自己的变更通知，只靠 Status 变化触发会显示不及时。</summary>
        public void RefreshStatus()
        {
            OnPropertyChanged(nameof(FileMissing));
            OnPropertyChanged(nameof(StatusText));
            OnPropertyChanged(nameof(StatusToolTip));
        }

    }

    /// <summary>日志列表条目（整行含时间戳）。</summary>
    public sealed class LogEntryVm
    {
        public string Line { get; init; } = "";
    }

}
