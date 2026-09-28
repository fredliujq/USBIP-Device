using System.Diagnostics;
using System.IO;
using System.Text;
using System.Text.Json;
using System.Text.RegularExpressions;
using H264UVCTranscoder.Models;

namespace H264UVCTranscoder.Core;

/// <summary>用 ffprobe 解析源文件媒体信息。</summary>
public static class FfprobeParser
{
    /// <summary>返回源视频流信息；无法解析时 info 为 null，error 含原因（退出码/异常/路径）。</summary>
    public static async Task<(MediaInfo? Info, string? Error)> ProbeAsync(string path, string ffprobe, CancellationToken ct = default)
    {
        try
        {
            var psi = new ProcessStartInfo
            {
                FileName = ffprobe,
                Arguments = $"-v error -select_streams v:0 -show_streams -show_format -print_format json \"{path}\"",
                UseShellExecute = false,
                CreateNoWindow = true,
                RedirectStandardOutput = true,
                // 注意：不要重定向 stderr 却又不读——ffprobe 若向 stderr 输出超 4KB 会阻塞进程，
                // 导致 WaitForExit 永久挂起（经典死锁）。我们只取 stdout 的 JSON，stderr 直接丢弃。
                StandardOutputEncoding = System.Text.Encoding.UTF8
            };
            using var p = Process.Start(psi);
            if (p == null) return (null, $"无法启动 ffprobe 进程：{ffprobe}");
            string json = await p.StandardOutput.ReadToEndAsync(ct);
            await p.WaitForExitAsync(ct);
            if (p.ExitCode != 0 || string.IsNullOrWhiteSpace(json))
                return (null, $"ffprobe 退出码 {p.ExitCode}，无有效输出（{ffprobe}）");
            try
            {

            using var doc = JsonDocument.Parse(json);
            var streams = doc.RootElement.GetProperty("streams");
            if (streams.GetArrayLength() == 0) return (null, "ffprobe 未找到视频流");
            var vs = streams[0];

            var info = new MediaInfo
            {
                Codec = Get(vs, "codec_name") ?? Get(vs, "codec_long_name") ?? "",
                Profile = Get(vs, "profile") ?? "",
                Width = GetInt(vs, "width"),
                Height = GetInt(vs, "height"),
                PixelFormat = Get(vs, "pix_fmt") ?? "",
                Level = GetInt(vs, "level")
            };

            // 帧率：ffprobe 的 avg_frame_rate / r_frame_rate 是 "num/den" 分数串
            // （如 "30/1"、"30000/1001"），直接 TryParse 会失败（含 '/'），须按分数解析。
            double fps = ParseRate(Get(vs, "avg_frame_rate"));
            if (fps <= 0) fps = ParseRate(Get(vs, "r_frame_rate"));
            if (fps <= 0) fps = 30;   // 两者都拿不到才兜底
            info.FpsInt = Math.Max(1, (int)Math.Round(fps));

            // has_b_frames 可能为假（容器元数据），解码验证更好，但这里先用 side_data/元数据 + 选项
            info.HasBframes = GetInt(vs, "has_b_frames") > 0;

            // 时长
            if (doc.RootElement.TryGetProperty("format", out var fmt) &&
                double.TryParse(Get(fmt, "duration") ?? "", System.Globalization.CultureInfo.InvariantCulture, out var dur))
                info.DurationSec = dur;
            else if (double.TryParse(Get(vs, "duration") ?? "", System.Globalization.CultureInfo.InvariantCulture, out var vdur))
                info.DurationSec = vdur;

            // 平均码率：优先 stream.bit_rate，其次 format.bit_rate，都取不到用 大小*8/时长 估算。
            int streamBr = GetInt(vs, "bit_rate");
            int fmtBr = doc.RootElement.TryGetProperty("format", out var fmtEl) ? GetInt(fmtEl, "bit_rate") : 0;
            int br = streamBr > 0 ? streamBr : fmtBr;
            if (br <= 0 && info.DurationSec > 0)
                br = (int)(new FileInfo(path).Length * 8 / info.DurationSec);
            info.BitrateKbps = br > 0 ? Math.Max(1, br / 1000) : 0;

            return (info, null);
            }
            catch (Exception ex)
            {
                return (null, $"ffprobe 解析异常：{ex.Message}");
            }
        }
        catch (Exception ex)
        {
            return (null, $"ffprobe 异常：{ex.Message}（{ffprobe}）");
        }
    }

    /// <summary>
    /// 采样前 600 帧统计平均 IDR 间隔（帧）。规范对 IDR 频率没有硬性要求，
    /// 但"保持与源文件一致"需要知道源自己的 GOP。取中位数，抗场景切换 IDR。
    /// </summary>
    public static async Task<int> ProbeGopAsync(string path, string ffprobe, CancellationToken ct = default)
    {
        try
        {
            var psi = new ProcessStartInfo
            {
                FileName = ffprobe,
                Arguments = $"-v error -select_streams v:0 -read_intervals \"%+#600\" " +
                            $"-show_entries frame=key_frame -of csv=p=0 \"{path}\"",
                UseShellExecute = false,
                CreateNoWindow = true,
                RedirectStandardOutput = true,
                StandardOutputEncoding = System.Text.Encoding.UTF8
            };
            using var p = Process.Start(psi);
            if (p == null) return 0;

            string text = await p.StandardOutput.ReadToEndAsync(ct);
            await p.WaitForExitAsync(ct);

            var gaps = new List<int>();
            int last = -1, idx = 0;
            foreach (var line in text.Split('\n'))
            {
                string v = line.Trim();
                if (v != "0" && v != "1") continue;
                if (v == "1")
                {
                    if (last >= 0) gaps.Add(idx - last);
                    last = idx;
                }
                idx++;
            }
            if (gaps.Count == 0) return 0;
            gaps.Sort();
            return gaps[gaps.Count / 2];
        }
        catch { return 0; }
    }

    /// <summary>
    /// ffprobe 不可用时的兜底：用 ffmpeg -i 的 stderr 输出解析出时长/编码/分辨率/帧率。
    /// 至少能拿到时长，保证进度条可计算；拿不到的部分留默认（不影响转码）。
    /// info 为 null 时 error 含原因。
    /// </summary>
    public static async Task<(MediaInfo? Info, string? Error)> ProbeViaFfmpegAsync(string ffmpeg, string path, CancellationToken ct = default)
    {
        try
        {
            var psi = new ProcessStartInfo
            {
                FileName = ffmpeg,
                Arguments = $"-hide_banner -i \"{path}\"",
                UseShellExecute = false,
                CreateNoWindow = true,
                RedirectStandardError = true,
                StandardErrorEncoding = Encoding.UTF8
            };
            using var p = Process.Start(psi);
            if (p == null) return (null, $"无法启动 ffmpeg 进程：{ffmpeg}");
            string err = await p.StandardError.ReadToEndAsync(ct);
            await p.WaitForExitAsync(ct);

            var info = new MediaInfo();

            var mDur = Regex.Match(err, @"Duration:\s*(\d+):(\d+):(\d+(?:\.\d+)?)");
            if (mDur.Success)
            {
                double sec = int.Parse(mDur.Groups[1].Value) * 3600
                           + int.Parse(mDur.Groups[2].Value) * 60
                           + double.Parse(mDur.Groups[3].Value, System.Globalization.CultureInfo.InvariantCulture);
                info.DurationSec = sec;
            }

            // 流标签可能带 [0x1](und) 这类元数据，需分别匹配方括号与括号段。
            // 分辨率必须跟在逗号之后（如 ", 3840x2160"），避免误匹配编码标签里的 0x31637668。
            var mStream = Regex.Match(err, @"Stream #\d+:\d+(?:\[[^\]]*\])?(?:\([^)]*\))?:\s*Video:\s*([a-zA-Z0-9_]+)(?:\s*\(([^)]*)\))?.*?,\s*(\d+)x(\d+)");
            if (mStream.Success)
            {
                info.Codec = mStream.Groups[1].Value.Trim();
                info.Profile = mStream.Groups[2].Value.Trim();
                info.Width = int.Parse(mStream.Groups[3].Value);
                info.Height = int.Parse(mStream.Groups[4].Value);
            }

            var mFps = Regex.Match(err, @"(\d+(?:\.\d+)?)\s*fps");
            if (mFps.Success && double.TryParse(mFps.Groups[1].Value, System.Globalization.CultureInfo.InvariantCulture, out var fps) && fps > 0)
                info.FpsInt = Math.Max(1, (int)Math.Round(fps));

            // 拿不到时长等于拿不到任何可用信息 → 视为失败
            if (info.DurationSec <= 0 && info.Width <= 0)
                return (null, $"ffmpeg -i 未解析到时长/分辨率（{ffmpeg}）");
            return (info, null);
        }
        catch (Exception ex)
        {
            return (null, $"ffmpeg -i 异常：{ex.Message}（{ffmpeg}）");
        }
    }

    /// <summary>解析 ffprobe 的帧率字段：形如 "30/1"、"30000/1001" 的分数串，或普通小数。
    /// ffprobe 的 avg_frame_rate / r_frame_rate 恒为 "num/den" 形式，含 '/'，
    /// 直接 double.TryParse 必然失败（旧代码因此恒落到兜底 30fps）。</summary>
    private static double ParseRate(string? s)
    {
        if (string.IsNullOrWhiteSpace(s)) return 0;
        int slash = s.IndexOf('/');
        if (slash >= 0)
        {
            if (double.TryParse(s[..slash], System.Globalization.NumberStyles.Float,
                                System.Globalization.CultureInfo.InvariantCulture, out var num) &&
                double.TryParse(s[(slash + 1)..], System.Globalization.NumberStyles.Float,
                                System.Globalization.CultureInfo.InvariantCulture, out var den) &&
                num > 0 && den > 0)
                return num / den;
            return 0;
        }
        return double.TryParse(s, System.Globalization.NumberStyles.Float,
                               System.Globalization.CultureInfo.InvariantCulture, out var v) && v > 0 ? v : 0;
    }

    private static string? Get(JsonElement e, string name)
        => e.TryGetProperty(name, out var v) ? v.GetString() : null;

    private static int GetInt(JsonElement e, string name)
        => e.TryGetProperty(name, out var v) && v.TryGetInt32(out var i) ? i : 0;
}