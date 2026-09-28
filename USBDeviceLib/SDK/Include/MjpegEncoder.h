/*
 * MjpegEncoder.h
 *
 * Encodes YUY2 frames into baseline JPEG (MJPEG) frames using the FFmpeg SDK
 * (libavcodec + libswscale). This replaces the old hand-rolled JPEG encoder
 * with the production FFmpeg encoder so MJPEG output is fully standards
 * compliant and bit-exact with any other FFmpeg-based tool.
 *
 * Cross-platform: links avcodec/avutil/swscale. The FFmpeg include/lib paths
 * are supplied by CMake.
 */
#pragma once

#include <cstdint>
#include <cstddef>

#include "vcam_export.h"

class VCAM_API MjpegEncoder {
public:
    MjpegEncoder();
    ~MjpegEncoder();

    MjpegEncoder(const MjpegEncoder&) = delete;
    MjpegEncoder& operator=(const MjpegEncoder&) = delete;

    // Initialise the encoder for WxH at the given JPEG quality (0..100,
    // higher = better). Returns false on failure.
    bool open(int width, int height, int quality = 95);

    // Release all encoder state.
    void close();

    bool isOpen() const { return m_ready; }

    // Encode one YUY2 (4:2:2) frame into a JPEG. Returns the encoded byte
    // count (>0) on success, or 0 on failure. out must hold outCap bytes.
    size_t encode(const uint8_t* yuy2, uint8_t* out, size_t outCap);

private:
    struct Impl;
    Impl* m_pimpl = nullptr;
    bool  m_ready = false;   // open() 成功才算打开（H264Encoder 同语义）
};
