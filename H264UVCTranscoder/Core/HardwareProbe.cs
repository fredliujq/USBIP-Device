using System.Diagnostics;
using System.IO;
using System.Text;
using System.Text.RegularExpressions;
using H264UVCTranscoder.Models;

namespace H264UVCTranscoder.Core;

/// <summary>
/// 实跑一帧编码来检测本机真正可用的 H.264 硬件编码器（不看 -encoders 列表，full build 里全都列着）。
/// 依次试 NVENC → QSV → AMF；对每个候选 ffmpeg 都试一遍，第一个成功的 (ffmpeg, 编码器) 组合生效。
/// </summary>
public sealed class HardwareProbe
{
    private static readonly (VideoBackend Backend, string Encoder)[] Encoders =
    {
        (VideoBackend.NVENC, "h264_nvenc"),
        (VideoBackend.QSV,   "h264_qsv"),
        (VideoBackend.AMF,   "h264_amf"),
    };

    /// <summary>ffmpeg 报错 "Driver does not support the required nvenc API version. Required: 13.0 Found: 12.2"。</summary>
    private static readonly Regex NvencApiVer =
        new(@"Required:\s*(\d+\.\d+).*?Found:\s*(\d+\.\d+)", RegexOptions.IgnoreCase);

    private readonly IReadOnlyList<string> _candidates;

    public HardwareProbe(IReadOnlyList<string> ffmpegCandidates)
    {
        _candidates = ffmpegCandidates.Count > 0 ? ffmpegCandidates : new[] { "ffmpeg.exe" };
        FfmpegPath = _candidates[0];
    }

    /// <summary>探测选中的后端；Software 表示只能软压。</summary>
    public VideoBackend Backend { get; private set; } = VideoBackend.Software;

    /// <summary>实际要使用的 ffmpeg.exe（可能与配置值不同）。</summary>
    public string FfmpegPath { get; private set; }

    public bool AnyHardware => Backend != VideoBackend.Software;

    /// <summary>失败原因（精简去重），供 UI 展示。</summary>
    public string LastErrorLog { get; private set; } = "";

    /// <summary>可操作建议（如 NVIDIA 驱动版本过低）。</summary>
    public string Hint { get; private set; } = "";

    public async Task DetectAsync(CancellationToken ct = default)
    {
        var logged = new HashSet<string>(StringComparer.Ordinal);
        var logs = new StringBuilder();

        foreach (string ff in _candidates)
        {
            ct.ThrowIfCancellationRequested();

            foreach (var (backend, encoder) in Encoders)
            {
                if (ct.IsCancellationRequested) return;

                string err = await TestEncoderAsync(ff, encoder, ct);
                if (err.Length == 0)
                {
                    FfmpegPath = ff;
                    Backend = backend;
                    LastErrorLog = "";
                    return;
                }

                if (backend == VideoBackend.NVENC)
                    CheckNvencApi(err);

                if (logged.Add(encoder + err))
                    logs.Append('[').Append(encoder).Append("] ").Append(err).Append('\n');
            }
        }

        FfmpegPath = _candidates[0];
        Backend = VideoBackend.Software;
        LastErrorLog = logs.ToString();
    }

    /// <summary>NVIDIA 驱动 NVENC 版本低于 ffmpeg 编译时版本时，给出可操作提示。</summary>
    private void CheckNvencApi(string err)
    {
        var m = NvencApiVer.Match(err);
        if (!m.Success) return;

        Hint = $"NVIDIA 驱动只支持 NVENC {m.Groups[2].Value}，当前 ffmpeg 需要 {m.Groups[1].Value}。" +
               "随包 ffmpeg 7.0.2（2024 年构建）要求 NVENC ≥ 12.2，请升级 NVIDIA 驱动，" +
               "或在“高级选项”指定 2023 年的 6.1.x 构建（只要 12.0）。";
    }

    /// <summary>编码 1 帧测试视频；成功返回空串，失败返回精简错误。</summary>
    private static async Task<string> TestEncoderAsync(string ffmpeg, string encoder, CancellationToken ct)
    {
        string tmp = Path.Combine(Path.GetTempPath(), $"hwtest_{encoder}_{Guid.NewGuid():N}.mp4");
        try
        {
            var psi = new ProcessStartInfo
            {
                FileName = ffmpeg,
                Arguments = $"-hide_banner -nostdin -y -f lavfi -i color=black:s=320x240:d=0.1 " +
                            $"-c:v {encoder} -frames:v 1 -pix_fmt yuv420p \"{tmp}\"",
                UseShellExecute = false,
                CreateNoWindow = true,
                RedirectStandardError = true,
                StandardErrorEncoding = Encoding.UTF8
            };

            using var p = Process.Start(psi);
            if (p == null) return "无法启动 ffmpeg";

            string stderr = await p.StandardError.ReadToEndAsync(ct);

            using var timeout = CancellationTokenSource.CreateLinkedTokenSource(ct);
            timeout.CancelAfter(20000);
            try
            {
                await p.WaitForExitAsync(timeout.Token);
            }
            catch (OperationCanceledException)
            {
                try { p.Kill(true); } catch { }
                return ct.IsCancellationRequested ? "已取消" : "编码超时";
            }

            bool ok = p.ExitCode == 0 && File.Exists(tmp) && new FileInfo(tmp).Length > 0;
            return ok ? "" : Summarize(stderr);
        }
        catch (OperationCanceledException) { return "已取消"; }
        catch (Exception ex) { return ex.Message; }
        finally { try { File.Delete(tmp); } catch { } }
    }

    private static string Summarize(string stderr)
    {
        var lines = stderr.Split('\n')
            .Select(l => l.Trim())
            .Where(l => l.Length > 0 &&
                        (l.Contains("Error", StringComparison.OrdinalIgnoreCase) ||
                         l.Contains("failed", StringComparison.OrdinalIgnoreCase) ||
                         l.Contains("not supported", StringComparison.OrdinalIgnoreCase) ||
                         l.Contains("Cannot", StringComparison.OrdinalIgnoreCase) ||
                         l.Contains("No NVENC", StringComparison.OrdinalIgnoreCase) ||
                         l.Contains("No device", StringComparison.OrdinalIgnoreCase)))
            .Select(StripPrefix)
            .Distinct()
            .Take(2);

        string s = string.Join("; ", lines);
        return s.Length > 0 ? s : "编码器初始化失败";
    }

    /// <summary>去掉 "[h264_nvenc @ 000001cc0781b480] " 这类前缀。</summary>
    private static string StripPrefix(string line)
    {
        int i = line.IndexOf("] ", StringComparison.Ordinal);
        return i >= 0 && i < 60 ? line[(i + 2)..] : line;
    }
}
