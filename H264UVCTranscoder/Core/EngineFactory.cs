using H264UVCTranscoder.Models;

namespace H264UVCTranscoder.Core;

/// <summary>构建并绑定转码引擎集合，供 UI 一次性获取。</summary>
public sealed class EngineBundle
{
    public required FfmpegCliEngine Engine { get; init; }
    public required VideoBackend PreferredBackend { get; init; }
    public required string FfmpegPath { get; init; }

    public string BackendSummary => PreferredBackend == VideoBackend.Software
        ? "无可用硬件加速，将使用 Software (x264)"
        : $"检测到硬件加速: {PreferredBackend.DisplayName()}";

    public string SdkVerdict { get; init; } = "";
}

public static class EngineFactory
{
    public static async Task<EngineBundle> CreateAsync(AppSettings settings, CancellationToken ct = default)
    {
        var probe = new HardwareProbe(FfmpegResolver.Candidates(settings.FfmpegPath));
        await probe.DetectAsync(ct);

        var engine = new FfmpegCliEngine(probe.FfmpegPath, probe);

        var verdict = new System.Text.StringBuilder();
        verdict.Append(probe.AnyHardware
            ? $"ffmpeg.exe · {probe.Backend.DisplayName()} 可用"
            : "ffmpeg.exe · 仅软压可用");

        if (probe.Hint.Length > 0) verdict.Append('\n').Append(probe.Hint);
        if (probe.LastErrorLog.Length > 0) verdict.Append('\n').Append(probe.LastErrorLog.Trim());
        if (probe.AnyHardware) verdict.Append('\n').Append(probe.FfmpegPath);

        return new EngineBundle
        {
            Engine = engine,
            PreferredBackend = probe.Backend,
            FfmpegPath = probe.FfmpegPath,
            SdkVerdict = verdict.ToString()
        };
    }
}
