using System.Collections.Generic;

namespace H264UVCTranscoder.Models;

/// <summary>源文件媒体信息（由 ffprobe 解析得出，用于展示与判定）。</summary>
public sealed class MediaInfo
{
    public string Codec { get; set; } = "";
    public string Profile { get; set; } = "";
    public int Width { get; set; }
    public int Height { get; set; }
    public int FpsInt { get; set; }
    public double DurationSec { get; set; }
    public bool HasBframes { get; set; }
    public string PixelFormat { get; set; } = "";

    public string Resolution => $"{Width}x{Height}";
    public string FpsText => $"{FpsInt} fps";
    public string DurationText => DurationSec > 0
        ? TimeSpan.FromSeconds(DurationSec).ToString(@"hh\:mm\:ss")
        : "--:--:--";
    public string Summary
    {
        get
        {
            var parts = new List<string> { Codec };
            if (!string.IsNullOrEmpty(Profile)) parts.Add(Profile);
            parts.Add(Resolution);
            parts.Add(FpsText);
            parts.Add(DurationText);
            if (HasBframes) parts.Add("含B帧");
            return string.Join(" · ", parts);
        }
    }

    /// <summary>H.264 level_idc（ffprobe 的 level 字段，如 50 表示 Level 5.0）。</summary>
    public int Level { get; set; }

    /// <summary>源视频平均码率(kbps)。优先取 stream/format 的 bit_rate，都取不到时用 大小*8/时长 估算。</summary>
    public int BitrateKbps { get; set; }

    public string LevelText => Level > 0 ? (Level / 10.0).ToString("0.0") : "-";

    /// <summary>源文件 IDR 间隔（帧），由 ffprobe 采样统计得出；0 = 未测到。</summary>
    public int GopFrames { get; set; }

    public string GopText => GopFrames > 0
        ? $"{GopFrames} 帧 / {(FpsInt > 0 ? (GopFrames / (double)FpsInt).ToString("0.0") : "?")} 秒"
        : "未知";

    /// <summary>规范 Table 3-5 的 bUsage：17=IPPP、18=IB…BP、19=全 I 帧。</summary>
    public string UsageText => HasBframes ? "18 (IB…BP)" : "17 (IPPP)";

    /// <summary>
    /// UVC 1.5 H.264 Payload 规范下，文件层面唯一必须满足的是"码流是 H.264(AVC)"：
    ///  §2.3 负载必须是 H.264 Annex B 字节流、一帧一个 AU——这两点由设备侧封装保证
    ///      （本项目的后端读取时用 avccToAnnexB 完成 AVCC→Annex B 转换）。
    /// B 帧、profile、level、色度采样、GOP 都属于"设备能力是否匹配"的问题，
    /// 设备用 bmSupportedUsages / wProfile(profile_idc) / bLevelIDC 声明，
    /// 不是文件合不合法的问题，故只在详情里提示，不作硬性判定。
    /// 规范只强制设备必须支持 D16(IPPP，无 B 帧)，D17(IB…BP) 是可选项。
    /// </summary>
    public bool CanPassthrough => Codec.Equals("h264", StringComparison.OrdinalIgnoreCase);

    public string PassthroughText => CanPassthrough ? "可直通" : "需转码";

    public string PassthroughDetail
    {
        get
        {
            if (!CanPassthrough)
                return $"非 H.264 码流（{(Codec.Length > 0 ? Codec : "未知")}），必须转码后才能直通。";

            var s = $"符合 UVC H.264 直通：bUsage {UsageText} · {Profile} / Level {LevelText} " +
                    $"· {Resolution} · {FpsText} · {PixelFormat} · IDR 间隔 {GopText}";

            // 规范 Table 3-1：D16 必须支持，D17 可选
            if (HasBframes)
                s += "\n含 B 帧：设备须支持 bmSupportedUsages D17（可选能力）；只支持 D16(IPPP) 的设备需转码去 B 帧。";
            if (PixelFormat.Length > 0 && !PixelFormat.Equals("yuv420p", StringComparison.OrdinalIgnoreCase))
                s += $"\n像素格式 {PixelFormat}：需设备在 wProfile / 色度格式上支持。";
            return s;
        }
    }
}