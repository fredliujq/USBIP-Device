/* CompositeColorbar.h —— 彩条源：未配视频文件时的回退画面
 *
 * 【照搬 Camera 库 vcam_source.cpp 的 TakeColorbar（含 H.264/H.265 的访问单元
 * 组装）】只去掉与推流/背压无关的编排部分。
 *
 * 用【动态】彩条（横向白游标 + 底部帧计数带）：静态彩条看起来像卡死，动的一眼
 * 能看出画面在推进；这两份实现是同一份（MediaCommon\colorbar.c）。
 *
 * 按输出格式现场编码（与 Camera 库同一策略）：
 *   YUY2          → 直接出原始帧
 *   MJPEG         → 库内的 MJPEG 编码模块（YUY2 → JPEG）
 *   H.264 / H.265 → MediaCommon 的 H264Encoder / H265Encoder，并按
 *                   "AUD + 仅关键帧内联参数集"组装访问单元（与直通路径同策略：
 *                   每个 AU 前注 AUD；参数集只在 IDR/IRAP 前内联，避免主机
 *                   每帧重解析。每帧都内联会让 VLC 的 packetizer 周期性重配置
 *                   = 画面跳一下）
 * 关键帧 = 每秒第一个（(帧号-1) % fps == 0）：客户端任意时刻接入都能立刻出图。
 */
#pragma once
#include "CompositeInternal.h"
#include "CompositeMjpeg.h"
#include "H264Encoder.h"
#include "H265Encoder.h"

class CCompositeColorbar
{
public:
    /* 输出参数（宽/高/帧率/输出格式 FgVF_*）。尺寸或格式变了要重开编码器。 */
    void SetOutput(int w, int h, int fps, int eFormat);
    void SetMjpegQuality(int q);
    void Reset();                                     /* 释放编码器（关源 / 关流） */

    /* 产出"当前这一帧"：out 收数据（YUY2 原始帧或压缩码流），key 收关键帧标志，
     * fmt 收本帧的输出格式（FgVF_*）。返回 false = 本帧没出来（编码器不给数据）。 */
    bool Take(std::vector<uint8_t> &out, bool &key, int &fmt);

private:
    /* ---- H.264 / H.265 访问单元组装（照搬 vcam_source.cpp）---- */
    void BuildH264Au(const uint8_t *auIn, size_t n, bool key);
    void BuildH265Au(const uint8_t *auIn, size_t n, bool key);

    int      m_w = 0, m_h = 0, m_fps = 30;
    int      m_fmt = FgVF_YUY2;
    int      m_quality = FG_JPEG_DEFAULT_QUALITY;
    uint64_t m_idx = 0;                               /* 帧号（从 0 开始，每帧 +1） */
    bool     m_firstFrame = true;                     /* 本轮首帧：参数集必内联 */

    std::vector<uint8_t> m_yuy2;                      /* 当前帧 YUY2（也作 MJPEG 原地编码缓冲） */
    std::vector<uint8_t> m_enc;                       /* 编码输出缓冲（复用） */
    std::vector<uint8_t> m_au;                        /* 组装好的访问单元 */
    std::vector<uint8_t> m_paramSets;                 /* H.264 SPS/PPS（Annex-B，含起始码） */
    std::vector<uint8_t> m_paramSets265;              /* H.265 VPS/SPS/PPS */

    CCompositeMjpeg m_mjpeg;
    H264Encoder     m_h264;
    H265Encoder     m_h265;
};
