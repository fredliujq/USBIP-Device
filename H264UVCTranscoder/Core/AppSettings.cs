using System.IO;
using System.Text.Json;

namespace H264UVCTranscoder.Core;

/// <summary>全局设置，持久化到本地。</summary>
public sealed class AppSettings
{
    public int Concurrency { get; set; } = Math.Min(4, Environment.ProcessorCount);

    /// <summary>ffmpeg.exe 路径（构建时自动拷贝到输出目录）。</summary>
    public string FfmpegPath { get; set; } = "ffmpeg.exe";

    /// <summary>ffprobe.exe 路径（构建时自动拷贝到输出目录）。</summary>
    public string FfprobePath { get; set; } = "ffprobe.exe";

    public string JsonPath { get; } =
        Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
                     "H264UVCTranscoder", "settings.json");

    public static AppSettings Load()
    {
        var s = new AppSettings();
        try
        {
            if (File.Exists(s.JsonPath))
            {
                var saved = JsonSerializer.Deserialize<AppSettings>(File.ReadAllText(s.JsonPath));
                if (saved != null)
                {
                    if (saved.Concurrency > 0) s.Concurrency = saved.Concurrency;
                    if (!string.IsNullOrEmpty(saved.FfmpegPath)) s.FfmpegPath = saved.FfmpegPath;
                    if (!string.IsNullOrEmpty(saved.FfprobePath)) s.FfprobePath = saved.FfprobePath;
                }
            }
        }
        catch { }
        return s;
    }

    public void Save()
    {
        try
        {
            Directory.CreateDirectory(Path.GetDirectoryName(JsonPath)!);
            File.WriteAllText(JsonPath, JsonSerializer.Serialize(this,
                new JsonSerializerOptions { WriteIndented = true }));
        }
        catch { }
    }
}
