/*
 * VideoDecoder.h
 *
 * Decodes a local video file (mp4/avi/mkv/...) into YUY2 frames using the
 * FFmpeg SDK (libavformat + libavcodec + libswscale). This lets a virtual
 * camera "play" a real video file instead of generating test patterns.
 *
 * Cross-platform: links avformat/avcodec/avutil/swscale via CMake.
 */
#pragma once

#include <cstdint>
#include <cstddef>
#include <string>

#include "vcam_export.h"

class VCAM_API VideoDecoder {
public:
    VideoDecoder();
    ~VideoDecoder();

    VideoDecoder(const VideoDecoder&) = delete;
    VideoDecoder& operator=(const VideoDecoder&) = delete;

    // Open a video file. Returns false if it can't be opened/decoded.
    bool open(const std::string& path);

    // ---- 音频（可选，2026-10-01）----
    // 让同一个 VideoDecoder 在【同一个容器、同一个 av_read_frame 循环】里顺带把
    // 音频流也解出来（S16 交错，重采样到 rate/channels）—— 这就是"一次打开、一个
    // 解码"：视频给摄像头、音频给麦克风，二者天然同源同步。
    // 【必须在 open() 之前调用】。rate/channels <= 0 表示用默认（48000 / 2）。
    void enableAudio(int rate, int channels);
    // 文件是否含音频流（open() 之后有效）。
    bool hasAudio() const;
    // 取音频 PCM（S16 交错）。返回【真实内容字节数】（欠载返回不足，不补静音；
    // 调用方据此暂停播放头）。音频数据是在视频读取循环里顺带产出的。
    size_t readAudio(uint8_t* dst, size_t bytes);
    // 音频诊断快照（无音频返回 false）：buffered = 环内未消费字节；
    // starved = 自上次快照以来欠载次数；eof = 音频喂料已到 EOF；
    // startOffsetUs = 音视频流起始 PTS 偏移（µs）。
    bool audioDiag(size_t* buffered, size_t* starved, bool* eof, long long* startOffsetUs);
    // 补音频缓冲（水位低于 400ms 才实际读包）。【由视频线程每产一帧调一次】：
    // 喂料要拿解码锁，转码下视频每帧持锁几十毫秒——若由音频推流线程喂料，
    // 它的 1ms 节拍会被顶掉，ISO 窗口错位导致声音持续落后。
    void audioFeedIfLow();

    void close();
    bool isOpen() const { return m_pimpl != nullptr; }

    int width() const;
    int height() const;
    double fps() const;         // 0 if unknown
    std::string codecName() const;  // e.g. "mpeg4", "h264", "mjpeg"

    // Source colour metadata as libavutil AVColor* enum values, or -1 when the
    // source carries none (unlabelled). Used by the transcode path so the
    // H.264 re-encode can write matching SPS VUI tags — otherwise host
    // decoders guess a wrong matrix (601-vs-709) and the picture turns
    // yellow/green. Values mirror libavutil/pixfmt.h:
    //   range: 1=MPEG(tv/limited) 2=JPEG(pc/full)
    //   matrix/primaries/trc: 1=BT.709 5=BT.470BG 6=SMPTE170M (=BT.601)
    int colorRange() const;
    int colorSpace() const;
    int colorPrimaries() const;
    int colorTrc() const;

    // Estimate the average keyframe interval (seconds) by sampling up to
    // `maxPackets` packets from the start of the file, then seeking back.
    // Needed to decide whether a stream is suitable for UVC passthrough:
    // passthrough preserves the source's keyframe distribution, so a source
    // with a very long GOP (e.g. 6.5 s) leaves a hardware decoder unable to
    // recover until the next IDR whenever a single frame is lost.
    // Returns 0 if it cannot be determined (then callers should be conservative).
    double keyframeIntervalSec(int maxPackets = 600);

    // Decode the next frame into a YUY2 (4:2:2) buffer of width()*height()*2
    // bytes. Returns bytes written (>0), or 0 on EOF/failure. Rewinds to the
    // start automatically after EOF so the video loops.
    size_t readFrame(uint8_t* yuy2, size_t cap);

    // Same as readFrame() but outputs NV12 (semi-planar 4:2:0) into a buffer of
    // width()*height()*3/2 bytes —— Y 平面 W*H，随后是交织的 UV 平面 W*H/2。
    // 供 UVC NV12 格式使用。Returns bytes written (>0), or 0 on EOF/failure.
    size_t readFrameNV12(uint8_t* nv12, size_t cap);

    // Seek the video back to the start and reset the decoder buffers so a
    // fresh readFrame() can retry from the beginning. Returns false only if
    // the seek itself fails.
    bool rewind();

    // ---- 播放列表（多文件顺序播放）支持 ----
    // 默认 true：单个文件自己循环（读到 EOF 内部 seek 回 0），行为与以前完全一致。
    // 置 false：读到文件末尾就返回 0 并把 EOF 标记置起，由上层（MediaPipeline）
    // 决定换下一个文件还是重开同一个 —— 库内不再自己回绕。
    void setFileLoop(bool on);

    // 取走并清除"上次读到文件末尾"的标记（一次性，读完即清）。
    // 只有 setFileLoop(false) 时才会被置起；用于区分"文件播完了"和"解码出错"。
    bool takeEof();

    // Read the next compressed frame (H.264/HEVC access unit) directly from
    // the container, converted to Annex-B (start-code) format with the VPS/SPS/
    // PPS parameter sets injected before every keyframe. This is used for UVC
    // H.264/H.265 passthrough (no decode/re-encode). Returns bytes written (>0),
    // or 0 on EOF/failure. Rewinds automatically so the video loops.
    //
    // Returns true via `outIsKey` if the frame is a keyframe (IDR / CRA).
    size_t readCompressedFrame(uint8_t* out, size_t cap, bool* outIsKey);

private:
    struct Impl;
    Impl* m_pimpl = nullptr;

    // 音频请求（enableAudio 在 open() 之前设置，open() 时传给 Impl）
    int m_audioRate = 0;    // 0 = 未启用
    int m_audioCh   = 0;

    // readFrame / readFrameNV12 的共用实现（见 VideoDecoder.cpp）
    size_t readFrameTo(uint8_t* out, size_t cap, bool nv12);
};
