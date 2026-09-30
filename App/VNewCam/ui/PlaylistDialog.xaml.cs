using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Diagnostics;
using System.Globalization;
using System.Linq;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using System.IO;
using System.Windows;
using Microsoft.Win32;
using VNewCam.ViewModels;

namespace VNewCam
{

    /// <summary>播放列表里的一行（只用于显示；顺序由它在列表中的位置决定）。</summary>
    public sealed class PlaylistItemVm
    {
        public int Index { get; init; }          // 1 基序号 = 播放顺序
        public string Path { get; init; } = "";

        public string Name => System.IO.Path.GetFileName(Path);
        public string Folder => System.IO.Path.GetDirectoryName(Path) ?? "";

        public bool Missing
        {
            get { try { return !File.Exists(Path); } catch { return true; } }
        }

        public string StateText => Missing ? "文件不存在" : "";
    }

    /// <summary>视频文件播放列表编辑窗口（双击主列表的摄像头行打开）。
    ///
    /// 只改视频文件（换文件 / 调顺序），不动分辨率 / 帧格式等参数 —— 那几项是挂载时
    /// 写进 UVC 描述符的，必须"先卸载再编辑"；而播放列表可以在摄像头运行中热替换，
    /// 所以这个窗口【任何状态下】都能打开。
    ///
    /// 新加入的文件必须与摄像头规格一致（分辨率、帧率）：规格来自添加摄像头时选的
    /// 那个素材，写进了 UVC 描述符，运行期改不了 —— 不一致的素材会被拒绝。
    /// </summary>
    public partial class PlaylistDialog : Window
    {
        private readonly MainViewModel _vm;
        private readonly CameraItemVm _cam;
        private readonly List<string> _paths = new();   // 真源：顺序即播放顺序

        private readonly string _baseHint;

        public PlaylistDialog(MainViewModel vm, CameraItemVm cam)
        {
            InitializeComponent();
            _vm = vm;
            _cam = cam;

            HeadText.Text = $"{cam.Name}（{(cam.Type == "net" ? "网络摄像头" : "本地摄像头")}）的视频文件";
            _paths.AddRange(cam.VideoPaths);

            string when = cam.IsAttached
                ? "摄像头正在运行：保存后从【下一个文件边界】生效 —— 当前正在播的文件不会被打断。"
                : "摄像头未运行：保存后下次加载（开始播放）即按新顺序播放。";
            _baseHint = when
                + $"\n新加入的文件必须与摄像头规格一致：{cam.Width}x{cam.Height} @ {cam.Fps}fps"
                + "（规格在添加摄像头时由首个素材决定，运行期改不了）。";
            if (PassthroughCodec is { } codec)
                _baseHint += $"\n本摄像头的帧格式走 {ShowFormat(codec)} 直通（码流不改码），"
                           + $"因此只接受 {ShowFormat(codec)} 素材。";
            HintText.Text = _baseHint;

            RefreshList(0);
        }

        /// <summary>重建列表显示：序号、文件是否存在都会跟着刷新。
        /// from 及之后的行会被选中（&lt; 0 = 不动选中）。</summary>
        private void RefreshList(int from)
        {
            VideoList.ItemsSource = null;
            VideoList.ItemsSource = _paths
                .Select((p, i) => new PlaylistItemVm { Index = i + 1, Path = p })
                .ToList();

            if (from >= 0 && _paths.Count > 0)
            {
                VideoList.SelectedItems.Clear();
                for (int i = Math.Min(from, _paths.Count - 1); i < _paths.Count; i++)
                    VideoList.SelectedItems.Add(VideoList.Items[i]);
            }
        }

        /// <summary>选中的行 -> 在 _paths 里的下标（升序）。</summary>
        private List<int> SelectedIndexes()
            => VideoList.SelectedItems.Cast<PlaylistItemVm>()
                       .Select(x => x.Index - 1)
                       .OrderBy(i => i)
                       .ToList();

        /// <summary>本摄像头的直通腿要求源用哪种编码（null = 不走直通，任何编码都能转）。
        /// H.264 / H.265 以及它们的双格式（"h264+nv12" / "h265+nv12"）都声明了直通腿，
        /// 双格式按主编码判断。
        /// 【必须按编码分别判断】：以前这里写死成"是不是 h264"，H.265 摄像头会被判成
        /// 不走直通，于是拿 H.264 的规则去卡 H.265 素材，两边都不对。</summary>
        private string? PassthroughCodec => _cam.Format.ToLowerInvariant() switch
        {
            "h264" or "h264+mjpeg" or "h264+nv12" => "h264",
            "h265" or "h265+mjpeg" or "h265+nv12" => "h265",
            _                                     => null,
        };

        /// <summary>编码名显示用（探测返回的是 ffmpeg 的 codec 名）。</summary>
        private static string ShowFormat(string f) => f switch
        {
            "h264"      => "H.264",
            "h265"      => "H.265/HEVC",
            "h264+mjpeg" => "H.264（双格式含 MJPEG）",
            "h265+mjpeg" => "H.265/HEVC（双格式含 MJPEG）",
            "h264+nv12"  => "H.264（双格式含 MJPEG）",   // 旧配置，idx1 已改用 MJPEG
            "h265+nv12"  => "H.265/HEVC（双格式含 MJPEG）",
            "mjpeg"     => "MJPEG",
            "yuy2"      => "YUY2",
            _           => f,
        };

        private async void OnAddVideos(object sender, RoutedEventArgs e)
        {
            var dlg = new OpenFileDialog
            {
                Filter = "视频文件|*.mp4;*.avi;*.mkv;*.mov;*.wmv;*.flv|所有文件|*.*",
                Title = "选择视频文件（可多选，按选择顺序追加）",
                Multiselect = true,
            };
            if (dlg.ShowDialog(this) != true || dlg.FileNames.Length == 0)
                return;

            HintText.Text = "正在检查文件的规格（分辨率 / 帧率）…";
            var rejected = new List<string>();
            int added = 0;

            foreach (var f in dlg.FileNames)
            {
                if (_paths.Contains(f))
                    continue;                       // 已经在列表里

                var info = await _vm.ProbeVideoAsync(f);
                if (info is not { } v)
                {
                    rejected.Add($"{System.IO.Path.GetFileName(f)}：无法识别（文件可能损坏或后台不可用）");
                    continue;
                }
                // 「直通的只接受直通的」：直通腿不改码，混进别的编码时库内会直接跳过那个
                // 文件（日志："直通失败: 源编码为 xxx，该文件被跳过"）——与其"加进去了
                // 却不播"，不如在这里就挡掉。按【本摄像头自己的直通编码】判断
                // （H.265 摄像头就该只接受 H.265），不再写死 h264。
                var vfmt = v.Format.ToLowerInvariant();
                if (vfmt == "hevc") vfmt = "h265";     // 兼容探测侧返回 ffmpeg 编码名
                if (PassthroughCodec is { } ptCodec &&
                    !string.Equals(vfmt, ptCodec, StringComparison.OrdinalIgnoreCase))
                {
                    rejected.Add($"{System.IO.Path.GetFileName(f)}：编码为 {ShowFormat(vfmt)}，"
                                 + $"而本摄像头走 {ShowFormat(ptCodec)} 直通，"
                                 + $"只接受 {ShowFormat(ptCodec)} 素材");
                    continue;
                }
                if (v.Width != _cam.Width || v.Height != _cam.Height)
                {
                    rejected.Add($"{System.IO.Path.GetFileName(f)}：{v.Width}x{v.Height}，"
                                 + $"而摄像头是 {_cam.Width}x{_cam.Height}");
                    continue;
                }
                int fps = (int)Math.Round(v.Fps);
                if (fps != _cam.Fps)
                {
                    rejected.Add($"{System.IO.Path.GetFileName(f)}：{fps}fps，而摄像头是 {_cam.Fps}fps");
                    continue;
                }

                _paths.Add(f);
                added++;
            }

            HintText.Text = _baseHint;
            RefreshList(_paths.Count - added);      // 选中新加进来的那几行

            if (rejected.Count > 0)
            {
                MessageBox.Show(this,
                    "以下文件与摄像头规格不一致，未加入 —— 分辨率与帧率必须和首次添加摄像头时"
                    + "选的素材相同（UVC 描述符里的规格在运行期改不了）：\n\n"
                    + string.Join("\n", rejected),
                    "VNewCam", MessageBoxButton.OK, MessageBoxImage.Warning);
            }
            else if (added == 0)
            {
                MessageBox.Show(this, "没有新增文件（可能都已经在列表里了）。", "VNewCam",
                                MessageBoxButton.OK, MessageBoxImage.Information);
            }
        }

        private void OnMoveUp(object sender, RoutedEventArgs e) => MoveBlock(-1);

        private void OnMoveDown(object sender, RoutedEventArgs e) => MoveBlock(+1);

        /// <summary>把选中的若干行整体上移 / 下移一格（支持多选，保持相对顺序）。</summary>
        private void MoveBlock(int delta)
        {
            var sel = SelectedIndexes();
            if (sel.Count == 0)
            {
                MessageBox.Show(this, "请先选中要移动的文件（可按住 Ctrl / Shift 多选）。", "VNewCam",
                                MessageBoxButton.OK, MessageBoxImage.Information);
                return;
            }
            // 到边界就整体不动（不是只挪其中的一部分）
            if (delta < 0 && sel[0] == 0)
                return;
            if (delta > 0 && sel[sel.Count - 1] == _paths.Count - 1)   // net48 无 ^1 索引
                return;

            if (delta < 0)
            {
                foreach (int i in sel)
                    (_paths[i - 1], _paths[i]) = (_paths[i], _paths[i - 1]);
            }
            else
            {
                for (int k = sel.Count - 1; k >= 0; k--)
                {
                    int i = sel[k];
                    (_paths[i + 1], _paths[i]) = (_paths[i], _paths[i + 1]);
                }
            }

            int min = sel[0] + delta;
            RefreshList(min);
            // 只保留"移动后的那一段"选中，避免多选越挪越多
            VideoList.SelectedItems.Clear();
            for (int i = min; i < min + sel.Count; i++)
                VideoList.SelectedItems.Add(VideoList.Items[i]);
        }

        /// <summary>删除选中的全部行（支持多选）。</summary>
        private void OnRemove(object sender, RoutedEventArgs e)
        {
            var sel = SelectedIndexes();
            if (sel.Count == 0)
            {
                MessageBox.Show(this, "请先选中要删除的文件（可按住 Ctrl / Shift 多选）。", "VNewCam",
                                MessageBoxButton.OK, MessageBoxImage.Information);
                return;
            }
            foreach (int i in sel.OrderByDescending(i => i))
                _paths.RemoveAt(i);

            RefreshList(Math.Min(sel[0], _paths.Count - 1));
        }

        private async void OnOk(object sender, RoutedEventArgs e)
        {
            var (ok, err) = await _vm.SetCameraPlaylistAsync(_cam.Id, _paths);
            if (!ok)
            {
                // 模态框必须显式指定 owner，否则可能显示在被禁用的主窗口后面
                MessageBox.Show(this, $"保存播放列表失败：{err}", "VNewCam",
                                MessageBoxButton.OK, MessageBoxImage.Error);
                return;
            }
            DialogResult = true;
        }

        private void OnCancel(object sender, RoutedEventArgs e) => DialogResult = false;
    }
}
