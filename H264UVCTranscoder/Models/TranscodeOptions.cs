namespace H264UVCTranscoder.Models;

/// <summary>
/// 转码参数。
/// 本工具只做一件事：把「不能直通」的视频文件转成可直通的 H.264。
/// 因此只有不符合直通标准的参数才会被改写，其余一律保持与源文件一致：
///   改写：编码（→ H.264）、像素格式（非 8bit 4:2:0 → yuv420p）
///   不改：分辨率、帧率、profile、level、IDR 间隔、有无 B 帧
///         —— 规范对这些都没有硬性要求，属设备能力（wProfile / bLevelIDC /
///            bmSupportedUsages），且源文件能直通即说明设备在能力范围内。
/// 唯一由本工具引入的是编码质量档（必须给重编码器一个目标）。
/// </summary>
public sealed class TranscodeOptions
{
    /// <summary>编码质量：软压为 x264 CRF(0-51 越小越好,默认23)；硬压为 CQ/QP。</summary>
    public int Quality { get; set; } = 23;

    /// <summary>目标码率(kbps)。0(默认)=跟随源平均码率，使输出体积贴近源文件；填具体值则强制该码率。</summary>
    public int BitrateKbps { get; set; }

    /// <summary>是否强制软压（无视硬件）。false=自动硬压。</summary>
    public bool ForceSoftware { get; set; }

    /// <summary>
    /// 允许输出 B 帧（UVC 1.5 H.264 Payload 的 bUsage 18 / IB…BP）。
    /// 规范只强制设备必须支持 D16(IPPP，无 B 帧)，D17(IB…BP) 是可选能力。
    /// 默认 true（体积接近源文件）；若目标设备只支持 D16 则取消勾选。
    /// </summary>
    public bool AllowBFrames { get; set; } = true;

    /// <summary>
    /// 输出保留音轨（直拷；源编码不兼容 MP4 时自动改 AAC）。
    /// 不影响 UVC 直通——推流端只取视频包，音频包会被丢弃；该开关仅为本地播放方便。
    /// </summary>
    public bool KeepAudio { get; set; }
}
