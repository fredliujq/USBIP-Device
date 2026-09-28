using H264UVCTranscoder.Core;

namespace H264UVCTranscoder.Models;

/// <summary>一个待转码文件任务（含进度/状态，供 UI 绑定）。</summary>
public sealed class TranscodeJob : BindableBase
{
    public string InputPath { get; }
    public string OutputPath { get; }

    private MediaInfo? _info;
    public MediaInfo? Info { get => _info; set { if (Set(ref _info, value)) OnPropertyChanged(nameof(Info)); } }

    public string FileName => System.IO.Path.GetFileName(InputPath);
    public string OutFileName => System.IO.Path.GetFileName(OutputPath);

    private JobState _state = JobState.Pending;
    public JobState State { get => _state; set { if (Set(ref _state, value)) OnPropertyChanged(nameof(StateText)); } }

    public string StateText => State.DisplayName();

    private bool _selected = true;
    /// <summary>是否参与转码。由列表前的"转码"勾选框控制：勾选=要转，不勾=不转。
    /// 新增时默认 true；探测完成后若是可直通文件，则默认改为 false（原工具是
    /// 自动跳过直通，现在改为把它交给用户显式决定）。</summary>
    public bool Selected { get => _selected; set => Set(ref _selected, value); }

    private VideoBackend _backend = VideoBackend.Auto;
    public VideoBackend Backend { get => _backend; set { if (Set(ref _backend, value)) OnPropertyChanged(nameof(BackendText)); } }

    public string BackendText => Backend.DisplayName();

    private double _progress;
    public double Progress { get => _progress; set { if (Set(ref _progress, value)) OnPropertyChanged(nameof(ProgressText)); } }

    public string ProgressText => $"{_progress * 100:0}%";

    private long _frames;
    public long Frames { get => _frames; set { if (Set(ref _frames, value)) OnPropertyChanged(nameof(FpsText)); } }

    public string FpsText => $"{_frames} 帧";

    private string _elapsed = "";
    public string Elapsed { get => _elapsed; set => Set(ref _elapsed, value); }

    private string _error = "";
    public string Error { get => _error; set { if (Set(ref _error, value)) OnPropertyChanged(nameof(Error)); } }

    // 引擎诊断日志（如 ffmpeg stderr 尾部）
    private string _log = "";
    private string _lastLog = "";
    public string LastLog => _lastLog;
    public bool HasLog => _log.Length > 0;

    private string _fullLog = "";
    public string FullLog => _fullLog;
    public void SetFullLog(string text) => _fullLog = text;

    public void AddLog(string text)
    {
        _log += text;
        _lastLog = text;
    }

    public TranscodeJob(string input, string output, MediaInfo? info)
    {
        InputPath = input;
        OutputPath = output;
        Info = info;
    }
}