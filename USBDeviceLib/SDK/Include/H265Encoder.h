/*
 * H265Encoder.h
 *
 * Encodes YUY2 frames into H.265/HEVC access units (Annex B byte stream) using
 * the FFmpeg SDK (libavcodec/libx265 + libswscale). 主要用于 UVC 1.5 帧基格式
 * VS_FORMAT_FRAME_BASED + guidFormat=H265 下的**彩条**：源文件本身是 HEVC 时
 * 走直通（不经过本编码器），没配视频文件（彩条源）时才需要它现场编码。
 *
 * 产出与直通码流同域：Annex B，VPS/SPS/PPS 内联在每个 IRAP 前
 * （x265 的 repeat-headers=1），主机任何时候起播都能立刻解码。
 *
 * Links avcodec/avutil/swscale —— 与 MjpegEncoder / H264Encoder 同一组
 * （见 MediaCommon.vcxproj 的 FFmpegRoot）。
 */
#pragma once

#include <cstdint>
#include <cstddef>

#include "vcam_export.h"

class VCAM_API H265Encoder {
public:
    H265Encoder();
    ~H265Encoder();

    H265Encoder(const H265Encoder&) = delete;
    H265Encoder& operator=(const H265Encoder&) = delete;

    // 初始化 WxH@fps 的 HEVC 编码器。
    //   bitrateBps  : >0 走 ABR 定码率；0 = 质量模式（CRF，见 crf）。
    //   keyInterval : IRAP 间隔（帧）；0 = fps*2。
    //   crf         : 恒定质量 1..51（越小越清晰）。<=0 = 默认 28。
    //   vbvKbps     : 单帧预算 kbps；>0 生效，<=0 = 不设上限。
    //   colourRange / colourMatrix / colourPrim / colourTrc : VUI 色彩元数据，
    //     语义与 H264Encoder::open 完全一致（0 = 按分辨率自动推断）。
    // 返回 false = 没有可用的 HEVC 编码器 / 尺寸非法等。
    bool open(int width, int height, int fps, int bitrateBps = 0,
              int keyInterval = 0, int colourRange = 0, int colourMatrix = 0,
              int colourPrim = 0, int colourTrc = 0,
              int crf = -1, int vbvKbps = -1);

    void close();

    bool isOpen() const { return m_pimpl != nullptr; }

    // 实际选中的编码器名（"libx265" 等），未打开时为空串。诊断用：
    // 若拿到的是 hevc_mf（MediaFoundation），它不认下面那些低延迟参数、
    // 且会缓冲多帧才出第一个包，等时推流会错位。
    const char* codecName() const;

    // 把一帧 YUY2 编成一个完整的 HEVC 访问单元（Annex B）。
    // forceKey = true 时强制 IRAP（内联 VPS/SPS/PPS）—— 主机刚切到本格式、
    // 或彩条每秒的第一个关键帧时使用。
    // 返回编码字节数（>0）；0 = 失败。out 需有 outCap 字节，W*H*3/2 足够。
    size_t encode(const uint8_t* yuy2, uint8_t* out, size_t outCap,
                  bool forceKey = false);

private:
    struct Impl;
    Impl* m_pimpl = nullptr;
};
