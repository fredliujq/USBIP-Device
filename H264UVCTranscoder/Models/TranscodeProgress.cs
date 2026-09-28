namespace H264UVCTranscoder.Models;

/// <summary>转码过程中上报给 UI 的进度快照。</summary>
public sealed class TranscodeProgress
{
    public double Progress { get; set; }        // 0..1
    public long Frames { get; set; }
    public VideoBackend Backend { get; set; }
}
