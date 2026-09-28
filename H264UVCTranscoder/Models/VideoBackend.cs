namespace H264UVCTranscoder.Models;

/// <summary>实际使用的转码后端（硬解/硬压类型或软压）。</summary>
public enum VideoBackend
{
    Auto,
    Software,   // libx264
    NVENC,      // NVIDIA 硬压
    QSV,        // Intel 硬压
    AMF         // AMD 硬压
}

public static class VideoBackendExtensions
{
    public static string DisplayName(this VideoBackend b) => b switch
    {
        VideoBackend.Software => "Software (x264)",
        VideoBackend.NVENC    => "NVENC",
        VideoBackend.QSV      => "QSV",
        VideoBackend.AMF      => "AMF",
        _                     => "Auto"
    };
}