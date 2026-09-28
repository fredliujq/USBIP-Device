/*
 * H264Encoder.h
 *
 * Encodes YUY2 frames into H.264 access units (Annex B byte stream) using the
 * FFmpeg SDK (libavcodec/libx264 + libswscale). Produced for the UVC 1.5
 * frame-based format (VS_FORMAT_FRAME_BASED + guidFormat=H264) which requires
 * Annex B payloads with SPS/PPS inlined before every IDR, so that a host can
 * start decoding at any moment (a virtual camera is opened/closed repeatedly).
 *
 * Links avcodec/avutil/swscale — same as MjpegEncoder (see vcxproj FFmpegRoot).
 */
#pragma once

#include <cstdint>
#include <cstddef>

#include "vcam_export.h"

// Colour metadata constants — mirror libavutil/pixfmt.h AVColor* enums so this
// header stays free of FFmpeg includes. Values MUST match avutil exactly.
enum VCamAvRange   { kRangeUnspec = 0, kRangeMpeg = 1, kRangeJpeg = 2 };
enum VCamAvMatrix  { kMatrixUnspec = 2, kMatrixBt709 = 1, kMatrixBt470bg = 5,
                     kMatrixSmpte170m = 6 };
enum VCamAvPrim    { kPrimUnspec = 2, kPrimBt709 = 1, kPrimBt470bg = 5,
                     kPrimSmpte170m = 6 };
enum VCamAvTrc     { kTrcUnspec = 2, kTrcBt709 = 1, kTrcBt470bg = 5,
                     kTrcSmpte170m = 6 };

class VCAM_API H264Encoder {
public:
    H264Encoder();
    ~H264Encoder();

    H264Encoder(const H264Encoder&) = delete;
    H264Encoder& operator=(const H264Encoder&) = delete;

    // Initialise the encoder for WxH@fps.
    //   bitrateBps  : target bitrate; 0 = auto (~0.125 bit/px, clamped to
    //                 [512 kbps, 50 Mbps], matching the UVC frame descriptor
    //                 dwMin/dwMaxBitRate estimate).
    //   keyInterval : IDR interval in frames; 0 = fps*2.
    //   crf         : 恒定质量 1..51（越小越清晰）。<=0 = 取默认值
    //                 （长 GOP 28 / 每帧 IDR 19），与 VCAM_SOURCE_DESC.Crf 同契约。
    //   vbvKbps     : 单帧预算 kbps。<0 = 按分辨率自动；0 = 不限制；>0 = 固定值。
    //   colourRange / colourMatrix / colourPrim / colourTrc : SPS VUI colour
    //     metadata written into the bitstream. Pass 0 / UNSPEC to auto-infer
    //     from the coded size (>=1280 wide or >=720 tall -> BT.709 + MPEG tv
    //     range, otherwise BT.601 SMPTE170M + tv). Signalling this explicitly
    //     stops host decoders from guessing a wrong matrix on an unlabelled
    //     stream (classic "yellow/green tint": 601-vs-709 mismatch when a
    //     transcoded source gets decoded with the wrong matrix).
    // Returns false on failure (no H.264 encoder available, invalid size...).
    // crf / vbvKbps 由调用方显式传入（编码器内部不读环境变量）。
    bool open(int width, int height, int fps, int bitrateBps = 0,
              int keyInterval = 0, int colourRange = 0, int colourMatrix = 0,
              int colourPrim = 0, int colourTrc = 0,
              int crf = -1, int vbvKbps = -1);

    // Release all encoder state.
    void close();

    bool isOpen() const { return m_pimpl != nullptr; }

    // Name of the encoder actually in use ("libx264", "h264_mf", ...), or ""
    // when not open. Diagnostic aid: h264_mf silently ignores every
    // low-latency option below and adds a large fixed per-frame latency, so
    // callers should log this to confirm libx264 was really selected.
    const char* codecName() const;

    // Encode one YUY2 (4:2:2) frame into a complete H.264 access unit.
    // forceKey = true emits an IDR with inlined SPS/PPS (required right after
    // the host switches to the H.264 format, otherwise it cannot decode until
    // the next GOP boundary).
    // Returns the encoded byte count (>0) on success, or 0 on failure.
    // out must hold outCap bytes; W*H is a safe upper bound.
    size_t encode(const uint8_t* yuy2, uint8_t* out, size_t outCap, bool forceKey = false);

private:
    struct Impl;
    Impl* m_pimpl = nullptr;
};
