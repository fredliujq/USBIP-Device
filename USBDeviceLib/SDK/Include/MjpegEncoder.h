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

/* ---- MJPEG 编码参数：全工程唯一一份（不要再各写一套）----
 * 所有会编 MJPEG 的路径（Usbip / frame_source / UsbipComposite 的 CompositeEncoder、
 * 彩条回退）都走本编码器，参数由这里定死，调用方只传质量：
 *   · 输入        YUY2（4:2:2）
 *   · 编码像素格式 YUV420P + AVCOL_RANGE_JPEG（JPEG 全范围；AV_PIX_FMT_YUVJ420P
 *                 在 FFmpeg 7.x 已废弃，范围改由 color_range 带）
 *   · 缩放        SWS_BILINEAR（YUYV422 → YUV420P 的色度抽样）
 *   · 质量        qmin = qmax = 1 + (100-Q)*30/100，clamp [1,31]（见 .cpp 说明）
 *   · time_base   1/30（pts 逐帧自增）
 * 【为什么统一】同一份质量配置在两条路径上必须落成同一个量化值、同一种色度抽样，
 * 否则同一路 MJPEG 换个后端画质就变。 */
static const int MJPEG_DEFAULT_QUALITY = 95;   /* 质量 0..100 的默认档 */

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
