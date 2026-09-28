using System.Diagnostics;
using System.IO;
using System.Text;
using H264UVCTranscoder.Models;

namespace H264UVCTranscoder.Core;

/// <summary>基于 ffmpeg.exe 的转码引擎（主交付）。自动选用硬件编码器，失败自动回退软压。</summary>
public sealed class FfmpegCliEngine
{
    private readonly string _ffmpeg;
    private readonly HardwareProbe _probe;

    public string Name => "ffmpeg.exe";

    public FfmpegCliEngine(string ffmpeg, HardwareProbe probe)
    {
        _ffmpeg = ffmpeg;
        _probe = probe;
    }

    public async Task<bool> TranscodeAsync(TranscodeJob job, TranscodeOptions opt,
        IProgress<TranscodeProgress> progress, CancellationToken ct)
    {
        VideoBackend chosen = (!opt.ForceSoftware && _probe.AnyHardware) ? _probe.Backend : VideoBackend.Software;
        job.Backend = chosen;

        bool ok = false;
        string hwErr = "";

        if (chosen != VideoBackend.Software)
        {
            // 硬件编码器已实测可用，就绝不因"解码加速"环节失败而退软压。
            // 逐级降级解码方式：2=硬解+零拷贝(最快) → 1=仅硬解解码 → 0=不硬解(仅硬压)，
            // 编码器全程保持所选硬件（NVENC/QSV/AMF），任一成功即完成，后端列显示硬件。
            for (int hwMode = 2; hwMode >= 0 && !ok; hwMode--)
            {
                if (ct.IsCancellationRequested) break;
                job.Error = "";
                ok = await RunAsync(job, opt, chosen, hwMode, encodeAudio: false, progress, ct);
                if (!ok) hwErr = job.FullLog;
            }
        }

        // 软压兜底（仅在硬件编码器本身也失败时才走到，此时后端列显示软解是符合实际的）
        if (!ok && !ct.IsCancellationRequested)
        {
            job.Backend = VideoBackend.Software;
            job.Error = "";
            ok = await RunAsync(job, opt, VideoBackend.Software, hwMode: 0, encodeAudio: false, progress, ct);
        }

        // 音轨直拷失败（源音频编码不能直接进 MP4，如 AVI 的 PCM、MKV 的 Vorbis/Opus）
        // → 重编成 AAC 再试一次。
        if (!ok && opt.KeepAudio && !ct.IsCancellationRequested)
            ok = await RunAsync(job, opt, job.Backend, hwMode: 0, encodeAudio: true, progress, ct);

        if (!ok && chosen != VideoBackend.Software && job.Error.Length == 0)
            job.Error = $"硬件编码 {chosen.DisplayName()} 失败，已回退软压。原因：{(hwErr.Length > 0 ? hwErr : "（无 ffmpeg 错误输出）")}";

        return ok;
    }

    private Task<bool> RunAsync(TranscodeJob job, TranscodeOptions opt,
        VideoBackend backend, int hwMode, bool encodeAudio, IProgress<TranscodeProgress> progress, CancellationToken ct)
        => RunFfmpegAsync(job, BuildArgs(job, opt, backend, encodeAudio, hwMode), progress, ct);

    private string BuildArgs(TranscodeJob job, TranscodeOptions opt,
        VideoBackend backend, bool encodeAudio, int hwMode)
    {
        var info = job.Info;

        // 像素格式：只在这一项"不符合"时才改。UVC H.264 设备通用 8bit 4:2:0，
        // 源已是 yuv420p / yuvj420p 时保持原样（不加 -pix_fmt）。
        bool srcIs420 = info != null &&
                        (info.PixelFormat.Equals("yuv420p", StringComparison.OrdinalIgnoreCase) ||
                         info.PixelFormat.Equals("yuvj420p", StringComparison.OrdinalIgnoreCase));

        // 规范 Table 3-1：设备必须支持 D16(IPPP，无 B 帧)，D17(IB…BP) 是可选能力。
        bool allowB = opt.AllowBFrames;

        var sb = new StringBuilder();
        sb.Append("-hide_banner -nostdin -y ");

        // 硬件后端解码方式分三级（hwMode）：
        //   2 = 硬解 + 零拷贝（-hwaccel_output_format，最快，解码帧常驻 GPU 显存）；
        //   1 = 仅硬解解码（不带 -hwaccel_output_format，原始快路径；帧会下载回系统内存再交给编码器，
        //        仍走硬件编码，比纯软解快很多）；
        //   0 = 不硬解（解码回系统内存，只用硬件编码器）—— 部分机器 -hwaccel cuda
        //        解码初始化失败时的保底，至少编码仍用硬件。
        // 软压（backend=Software）一律不添加 -hwaccel。
        if (hwMode >= 1)
        {
            if (backend == VideoBackend.NVENC) sb.Append("-hwaccel cuda ");
            else if (backend == VideoBackend.QSV) sb.Append("-hwaccel qsv ");
            else if (backend == VideoBackend.AMF) sb.Append("-hwaccel d3d11va ");

            if (hwMode >= 2)
            {
                if (backend == VideoBackend.NVENC) sb.Append("-hwaccel_output_format cuda ");
                else if (backend == VideoBackend.QSV) sb.Append("-hwaccel_output_format qsv ");
                else if (backend == VideoBackend.AMF) sb.Append("-hwaccel_output_format d3d11 ");
            }
        }

        sb.Append("-i \"");
        sb.Append(job.InputPath);
        sb.Append('"');

        // 目标码率：用户显式填 > 0 用用户的；否则默认跟随源平均码率，
        // 这样默认输出体积自动贴近源文件。源码率也取不到时，硬件编码器给一个上限，
        // 否则 -rc vbr 无码率约束会把 4K 视频压出数 GB；软压则退回 CRF（质量档）。
        int targetKbps = opt.BitrateKbps;
        if (targetKbps <= 0 && info != null && info.BitrateKbps > 0)
            targetKbps = info.BitrateKbps;
        if (targetKbps <= 0 && backend != VideoBackend.Software)
            targetKbps = 15000;
        int maxKbps = targetKbps * 2;
        int bufKbps = targetKbps * 4;

        switch (backend)
        {
            // 不指定 profile / level / GOP：设备能力声明项，规范无硬性要求，交编码器自定。
            case VideoBackend.NVENC:
                // 硬编必须给码率目标+缓冲：否则 -rc vbr 无约束，4K 输出动辄数 GB。
                // 解码帧已在 GPU，NVENC 直接吃 CUDA 帧，零拷贝。
                sb.Append(" -c:v h264_nvenc -preset p4 -rc vbr -b:v ").Append(targetKbps).Append("k")
                  .Append(" -maxrate ").Append(maxKbps).Append("k -bufsize ").Append(bufKbps).Append("k");
                sb.Append(allowB ? " -bf 2" : " -bf 0");
                break;
            case VideoBackend.QSV:
                sb.Append(" -c:v h264_qsv -b:v ").Append(targetKbps).Append("k")
                  .Append(" -maxrate ").Append(maxKbps).Append("k -bufsize ").Append(bufKbps).Append("k");
                sb.Append(allowB ? " -bf 2" : " -bf 0");
                break;
            case VideoBackend.AMF:
                sb.Append(" -c:v h264_amf -rc vbr -b:v ").Append(targetKbps).Append("k")
                  .Append(" -maxrate ").Append(maxKbps).Append("k -bufsize ").Append(bufKbps).Append("k");
                sb.Append(allowB ? " -bf 2" : " -bf 0");
                break;
            default:
                // repeat_headers=1 → 每个 IDR 前带 SPS/PPS（规范 §3.1.3.6）。
                // preset=veryfast：4K 软压 medium 太慢(20min+)，veryfast 同码率画质损失可忽略。
                // 有码率目标 → ABR 封顶；无 → 质量档(CRF)。
                sb.Append(" -c:v libx264 -preset veryfast -x264-params \"repeat_headers=1");
                sb.Append(allowB ? "" : ":bframes=0").Append('"');
                if (targetKbps > 0) sb.Append(" -b:v ").Append(targetKbps).Append("k")
                                         .Append(" -maxrate ").Append(maxKbps).Append("k -bufsize ").Append(bufKbps).Append("k");
                else sb.Append(" -crf ").Append(opt.Quality);
                if (!allowB) sb.Append(" -bf 0");
                break;
        }

        // 分辨率保持源值（不加 -s）；帧率保持源时间戳（不加 -r，避免把 29.97 之类取整成 30）；
        // 像素格式仅在源不是 8bit 4:2:0 时才转成 yuv420p。
        sb.Append(" -map 0:v:0");
        if (!srcIs420) sb.Append(" -pix_fmt yuv420p");

        // 音频：直通只取视频包，保留音轨只是方便本地播放（UVC 设备无音频通道）。
        AppendAudio(sb, opt, encodeAudio);

        // 进度输出到 stdout(pipe:1)
        sb.Append(" -progress pipe:1 -nostats -hide_banner \"");
        sb.Append(job.OutputPath).Append('"');
        return sb.ToString();
    }

    /// <summary>
    /// 音频：直通只取视频包，保留音轨只是方便本地播放（UVC 设备无音频通道）。
    /// "-map 0:a:0?" 的 ? 表示源无音轨时不报错。
    /// </summary>
    private static void AppendAudio(StringBuilder sb, TranscodeOptions opt, bool encodeAudio)
    {
        if (opt.KeepAudio)
            sb.Append(" -map 0:a:0? ").Append(encodeAudio ? "-c:a aac -b:a 128k" : "-c:a copy");
        else
            sb.Append(" -an");
    }

    private async Task<bool> RunFfmpegAsync(TranscodeJob job, string args,
        IProgress<TranscodeProgress> progress, CancellationToken ct)
    {
        var psi = new ProcessStartInfo
        {
            FileName = _ffmpeg,
            Arguments = args,
            UseShellExecute = false,
            CreateNoWindow = true,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            StandardOutputEncoding = Encoding.UTF8,
            StandardErrorEncoding = Encoding.UTF8
        };

        try { File.Delete(job.OutputPath); } catch { }

        using var proc = new Process { StartInfo = psi };
        try { proc.Start(); }
        catch (Exception ex) { job.Error = ex.Message; return false; }

        // 进度解析：-progress 写到 stdout(pipe:1)
        var progressTask = Task.Run(async () =>
        {
            try
            {
                string? line;
                double durMs = (job.Info?.DurationSec ?? 0) * 1000.0;
                StreamReader sr = new(proc.StandardOutput.BaseStream, Encoding.UTF8);
                while ((line = await sr.ReadLineAsync(ct).ConfigureAwait(false)) != null)
                {
                    var idx = line.IndexOf('=');
                    if (idx < 0) continue;
                    string key = line[..idx], val = line[(idx + 1)..];
                    var p = new TranscodeProgress { Backend = job.Backend };
                    switch (key)
                    {
                        case "out_time_us" when long.TryParse(val, out var us):
                            p.Progress = durMs > 0 ? Math.Clamp(us / (durMs * 1000.0), 0, 1) : 0;
                            break;
                        case "frame" when long.TryParse(val, out var fr):
                            p.Frames = fr;
                            break;
                    }
                    progress.Report(p);
                }
            }
            catch (OperationCanceledException) { }
            catch { }
        }, ct);

        // 捕获 stderr 中的错误/关键信息（保留尾部完整内容，便于排查硬件回退原因）
        var errTask = Task.Run(async () =>
        {
            try
            {
                StringBuilder tail = new();
                StreamReader er = new(proc.StandardError.BaseStream, Encoding.UTF8);
                string? l;
                while ((l = await er.ReadLineAsync(ct).ConfigureAwait(false)) != null)
                {
                    if (l.Contains("Error") || l.Contains("error") || l.Contains("Invalid") || l.Contains("failed"))
                        job.AddLog(l.Trim());
                    tail.AppendLine(l.Trim());
                    if (tail.Length > 4000) tail.Remove(0, tail.Length - 4000);
                }
                if (tail.Length > 0) job.SetFullLog(tail.ToString());
            }
            catch { }
        }, ct);

        // 挂起 Cancel
        using var reg = ct.Register(proc.Kill);

        await Task.WhenAll(progressTask, errTask);
        try { await proc.WaitForExitAsync(CancellationToken.None); } catch { }
        int exit = proc.HasExited ? proc.ExitCode : -1;

        if (exit != 0)
        {
            job.Error = $"ffmpeg 退出码 {exit}" + (job.HasLog ? $"\n{job.LastLog}" : "");
            return false;
        }
        if (!File.Exists(job.OutputPath))
        {
            job.Error = "未生成输出文件";
            return false;
        }
        return true;
    }
}