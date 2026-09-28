using System.IO;

namespace H264UVCTranscoder.Core;

/// <summary>
/// 定位可用的 ffmpeg.exe。按优先级返回候选：用户指定 → 程序目录 → PATH。
/// 多个 ffmpeg 版本共存时（如新版要求 NVENC 13.0、旧版只要 12.x），
/// 由 HardwareProbe 逐个实跑，挑出能硬压的那个。
/// </summary>
public static class FfmpegResolver
{
    public static IReadOnlyList<string> Candidates(string configured)
    {
        var list = new List<string>();

        Add(list, configured);
        Add(list, Path.Combine(AppContext.BaseDirectory, "ffmpeg.exe"));

        string pathEnv = Environment.GetEnvironmentVariable("PATH") ?? "";
        foreach (var dir in pathEnv.Split(Path.PathSeparator, StringSplitOptions.RemoveEmptyEntries))
            Add(list, Path.Combine(dir.Trim().Trim('"'), "ffmpeg.exe"));

        return list.Count > 0 ? list : new[] { configured };
    }

    /// <summary>ffprobe 定位：所选 ffmpeg 同目录优先，其次程序目录、配置值、PATH；返回第一个存在的。</summary>
    public static string ResolveFfprobe(string ffmpegPath, string configured)
    {
        var candidates = new List<string>();

        string? dir = Path.GetDirectoryName(ffmpegPath);
        if (!string.IsNullOrEmpty(dir)) candidates.Add(Path.Combine(dir, "ffprobe.exe"));

        candidates.Add(Path.Combine(AppContext.BaseDirectory, "ffprobe.exe"));
        if (!string.IsNullOrWhiteSpace(configured)) candidates.Add(configured);

        string pathEnv = Environment.GetEnvironmentVariable("PATH") ?? "";
        foreach (var d in pathEnv.Split(Path.PathSeparator, StringSplitOptions.RemoveEmptyEntries))
            candidates.Add(Path.Combine(d.Trim().Trim('"'), "ffprobe.exe"));

        foreach (var c in candidates)
            if (!string.IsNullOrWhiteSpace(c) && File.Exists(c)) return c;

        return configured;
    }

    private static void Add(List<string> list, string? path)
    {
        if (string.IsNullOrWhiteSpace(path)) return;

        string full;
        try { full = Path.GetFullPath(path); } catch { return; }
        if (!File.Exists(full)) return;

        if (!list.Any(x => string.Equals(x, full, StringComparison.OrdinalIgnoreCase)))
            list.Add(full);
    }
}
