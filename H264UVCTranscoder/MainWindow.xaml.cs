using System.Collections.ObjectModel;
using System.IO;
using System.Windows;
using System.Windows.Controls;
using Microsoft.Win32;
using H264UVCTranscoder.Core;
using H264UVCTranscoder.Models;

namespace H264UVCTranscoder;

public partial class MainWindow : Window
{
    private readonly AppSettings _settings = AppSettings.Load();
    private readonly ObservableCollection<TranscodeJob> _jobs = new();
    private EngineBundle? _bundle;
    private CancellationTokenSource? _cts;
    private bool _busy;

    public MainWindow()
    {
        InitializeComponent();
        Grid.ItemsSource = _jobs;
        SldConc.Value = _settings.Concurrency;
        TxtFfmpeg.Text = _settings.FfmpegPath;
        Loaded += OnLoaded;
        Closed += (_, _) => SaveSettings();
    }

    private async void OnLoaded(object sender, RoutedEventArgs e)
    {
        await ReloadEngineAsync();
    }

    private async Task ReloadEngineAsync()
    {
        TxtHardware.Text = "正在检测硬件加速…";
        TxtSdk.Text = "探测中…";
        try
        {
            _bundle = await EngineFactory.CreateAsync(_settings);
            TxtHardware.Text = $"✔ {_bundle.Engine.Name} · {_bundle.BackendSummary}";
            TxtHardware.ToolTip = _bundle.FfmpegPath + "\n" + _bundle.SdkVerdict;
            TxtSdk.Text = _bundle.SdkVerdict;
        }
        catch (Exception ex)
        {
            TxtHardware.Text = "✘ 引擎初始化失败：" + ex.Message;
        }
    }

    // ---------------- 文件增删 ----------------

    private void BtnAdd_Click(object sender, RoutedEventArgs e)
    {
        var dlg = new OpenFileDialog
        {
            Filter = "视频文件|*.mp4;*.mkv;*.avi;*.mov;*.ts;*.h264;*.264;*.flv;*.webm;*.m4v|所有文件|*.*",
            Multiselect = true
        };
        if (dlg.ShowDialog() != true) return;

        foreach (var file in dlg.FileNames)
        {
            if (_jobs.Any(j => string.Equals(j.InputPath, file, StringComparison.OrdinalIgnoreCase))) continue;
            string output = Path.ChangeExtension(file, null) + "_uvc.mp4";
            var job = new TranscodeJob(file, output, null)
            {
                State = JobState.Pending,
                // 先用检测到的后端占位（如 NVENC），真正选用的后端在转码时按"强制软压"再定。
                // 不能写死 Software，否则列表里每行的"后端"列都会误显示成软解。
                Backend = _bundle?.PreferredBackend ?? VideoBackend.Auto
            };
            _jobs.Add(job);
            _ = ProbeInfoAsync(job);
        }
        UpdateListCount();
    }

    private async Task ProbeInfoAsync(TranscodeJob job)
    {
        try
        {
            string ffprobe = FfmpegResolver.ResolveFfprobe(_bundle?.FfmpegPath ?? "", _settings.FfprobePath);
            var (info, err1) = await FfprobeParser.ProbeAsync(job.InputPath, ffprobe);
            // ffprobe 不可用（或解析失败）时退回 ffmpeg -i，至少拿到时长/编码，
            // 保证"进度"可计算、"直通"判定可用，列不再空白。
            string? err2 = null;
            if (info == null)
            {
                var fb = await FfprobeParser.ProbeViaFfmpegAsync(
                    _bundle?.FfmpegPath ?? System.AppContext.BaseDirectory + "ffmpeg.exe", job.InputPath);
                info = fb.Info;
                err2 = fb.Error;
            }

            if (info != null)
            {
                if (info.CanPassthrough)
                    info.GopFrames = await FfprobeParser.ProbeGopAsync(job.InputPath, ffprobe);
                await Dispatcher.InvokeAsync(() =>
                {
                    job.Info = info;
                // 不再自动跳过直通文件：改由列表前的"转码"勾选框显式决定。
                // 这里只把可直通文件的默认勾选改成不勾选（保留用户手动勾选强制转的能力）。
                if (info.CanPassthrough)
                    job.Selected = false;
                UpdateSummary();
                });
            }
            else
            {
                // 兜底也失败：填占位信息，避免"源信息/直通"列空白，并给出可读错误
                await Dispatcher.InvokeAsync(() =>
                {
                    job.Info = new MediaInfo { Codec = "?" };
                    job.Error = $"源信息解析失败。ffprobe={ffprobe}；ffprobe错误={err1}；ffmpeg错误={err2}";
                    UpdateSummary();
                });
            }
        }
        catch
        {
            // 解析失败不阻塞，列表仅无源信息
        }
    }

    private void BtnRemove_Click(object sender, RoutedEventArgs e)
    {
        var toRemove = Grid.SelectedItems.Cast<TranscodeJob>().ToList();
        foreach (var j in toRemove) _jobs.Remove(j);
        UpdateListCount();
    }

    private void BtnClear_Click(object sender, RoutedEventArgs e)
    {
        if (_busy) return;
        _jobs.Clear();
        UpdateListCount();
    }

    private void Grid_SelectionChanged(object sender, SelectionChangedEventArgs e)
        => BtnRemove.IsEnabled = Grid.SelectedItems.Count > 0;

    /// <summary>点击"转码"列头的勾选框：切换【全选 / 全部不选】。
    /// Checked 与 Unchecked 都走这里；事件触发时 IsChecked 已经是点击后的新值，
    /// 直接用它作为目标状态即可。</summary>
    private void CbSelAll_Changed(object sender, RoutedEventArgs e)
    {
        if (sender is not CheckBox cb) return;
        bool selectAll = cb.IsChecked == true;
        foreach (var j in _jobs) j.Selected = selectAll;
    }

    private void UpdateListCount()
        => TxtListCount.Text = $"{_jobs.Count} 个文件";

    // ---------------- 启动 / 停止 ----------------

    private async void BtnStart_Click(object sender, RoutedEventArgs e)
    {
        if (_bundle == null) return;

        // 重新排Pending（已完成的再点一次会重跑）
        var pending = _jobs.Where(j => j.State is JobState.Pending && j.Selected).ToList();
        if (pending.Count == 0)
        {
            _jobs.ToList().ForEach(j => { j.State = JobState.Pending; j.Progress = 0; j.Error = ""; j.Elapsed = ""; });
            pending = _jobs.Where(j => j.State is JobState.Pending && j.Selected).ToList();
        }
        if (pending.Count == 0)
        {
            UpdateSummary();
            TxtSummary.Text = "没有需要转换的文件（请在列表前勾选要转码的项）";
            return;
        }

        var options = new TranscodeOptions
        {
            Quality = (int)SldQ.Value,
            ForceSoftware = ChkForceSoft.IsChecked == true,
            AllowBFrames = ChkAllowB.IsChecked == true,
            KeepAudio = ChkKeepAudio.IsChecked == true,
            BitrateKbps = int.TryParse(TxtBitrate.Text, out var bk) && bk >= 0 ? bk : 0,
        };

        bool overwrite = ChkOverwrite.IsChecked != false;
        foreach (var j in pending)
        {
            if (!overwrite && File.Exists(j.OutputPath))
            {
                j.State = JobState.Failed;
                j.Error = "输出已存在且未勾选覆盖";
            }
            else { j.State = JobState.Pending; j.Progress = 0; j.Frames = 0; j.Error = ""; j.Elapsed = ""; }
        }

        _cts = new CancellationTokenSource();
        var ct = _cts.Token;
        SetBusy(true);
        UpdateSummary();

        try
        {
            var runner = new ConversionRunner(_bundle.Engine, (int)SldConc.Value);
            await runner.RunAllAsync(
                pending,
                options,
                onJobProgress: (job, p) =>
                {
                    job.Progress = Math.Max(job.Progress, p.Progress);
                    if (p.Frames > 0) job.Frames = p.Frames;
                    if (p.Backend != VideoBackend.Auto) job.Backend = p.Backend;
                },
                onTaskCompleted: () => Dispatcher.Invoke(UpdateSummary),
                ct);
        }
        catch (OperationCanceledException) { }
        finally
        {
            SetBusy(false);
            UpdateSummary();
        }
    }

    private void BtnStop_Click(object sender, RoutedEventArgs e)
    {
        _cts?.Cancel();
        BtnStop.IsEnabled = false;
        BtnStop.Content = "停止中…";
    }

    private void SetBusy(bool busy)
    {
        _busy = busy;
        BtnStart.IsEnabled = !busy;
        BtnStop.IsEnabled = busy;
        BtnAdd.IsEnabled = !busy;
        BtnClear.IsEnabled = !busy;
        // "停止中…" 只在点击停止到真正退出这段过渡期显示（见 BtnStop_Click），
        // 每次进入/退出忙碌态都把它复位成"停止"，否则会一直停在"停止中…"。
        BtnStop.Content = "停止";
    }

    private void UpdateSummary()
    {
        if (_jobs.Count == 0) { TxtSummary.Text = "等待添加文件"; TxtOverallPct.Text = "0%"; OverallBar.Value = 0; return; }

        int done = _jobs.Count(j => j.State == JobState.Done);
        int failed = _jobs.Count(j => j.State == JobState.Failed);
        int cancelled = _jobs.Count(j => j.State == JobState.Cancelled);
        int running = _jobs.Count(j => j.State == JobState.Running);
        int unselected = _jobs.Count(j => !j.Selected);

        double total = _jobs.Count;
        double overall = done / total;
        foreach (var j in _jobs.Where(j => j.State == JobState.Done)) overall = Math.Max(overall, j.Progress);
        overall = Math.Clamp(overall, 0, 1);

        OverallBar.SetValue(System.Windows.Controls.ProgressBar.ValueProperty, overall * 100);
        TxtOverallPct.Text = $"{overall * 100:0}%";
        TxtSummary.Text = _busy
            ? $"完成 {done}/{_jobs.Count} · 运行中 {running} · 失败 {failed}"
            : $"共 {_jobs.Count} · 成功 {done} · 失败 {failed}"
              + (cancelled > 0 ? $" · 取消 {cancelled}" : "")
              + (unselected > 0 ? $" · 未选 {unselected}" : "");
    }

    private async void BtnBrowseFfmpeg_Click(object sender, RoutedEventArgs e)
    {
        var dlg = new OpenFileDialog
        {
            Filter = "ffmpeg.exe|ffmpeg.exe|所有文件|*.*",
            FileName = "ffmpeg.exe"
        };
        if (dlg.ShowDialog() != true) return;

        TxtFfmpeg.Text = dlg.FileName;
        SaveSettings();
        await ReloadEngineAsync();
    }

    private void SaveSettings()
    {
        _settings.Concurrency = (int)SldConc.Value;
        _settings.FfmpegPath = string.IsNullOrWhiteSpace(TxtFfmpeg.Text) ? "ffmpeg.exe" : TxtFfmpeg.Text.Trim();
        _settings.Save();
    }
}