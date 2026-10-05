/* CompositeEncoder.h —— YUY2 → 目标输出格式的编码器（库内共用）
 *
 * 谁在用：
 *   · 彩条源（CompositeColorbar）—— 没配视频文件时的回退画面，按输出格式现编；
 *   · 双格式出口（CCompositeSource::FillVideo）—— 主机 COMMIT 选中的那一路，
 *     由库把解码出的 YUY2 编成选定格式（H.264 / H.265 / MJPEG / 原样 YUY2）。
 * 两处都是"拿一帧 YUY2，编成目标格式"，所以做成一份，避免两套编码与 AU 组装。
 *
 * 编码实现【全部走 MediaCommon（共用库）】：
 *   YUY2          → 原样（不编，直接拷贝）
 *   MJPEG         → 共用库 MjpegEncoder（与 camera / Usbip / frame_source 同一份实现、
 *                   同一套参数；原先库内自备的 CompositeMjpeg 已删除）
 *   H.264 / H.265 → 共用库编码器 + "AUD + 仅关键帧内联参数集"的访问单元组装
 *
 * 尺寸 / 目标格式 / MJPEG 质量变化时会重开编码器（分辨率与 qmin/qmax 都写死在
 * 编码器上下文里）；Reset() 释放全部编码器（关源 / 关流时调用）。
 */
#pragma once
#include "CompositeInternal.h"
#include "MjpegEncoder.h"
#include "H264Encoder.h"
#include "H265Encoder.h"

class CCompositeEncoder
{
public:
    /* 设定输出参数（宽/高/帧率/目标格式 FgVF_*）与 MJPEG 质量。 */
    void SetOutput(int w, int h, int fps, int eFormat, int mjpegQuality);

    /* 释放编码器。 */
    void Reset();

    int  Format() const { return m_fmt; }

    /* 把一帧 YUY2（n 字节）编成目标格式。
     *   wantKey 只在 H.264 / H.265 有意义（强制 IDR / IRAP）；YUY2 与 MJPEG
     *   每帧独立，恒为关键帧，调用方不必关心。
     * 返回 true 时 out 收数据（outFmt 收本帧实际格式 = 目标格式），
     * isKey 收关键帧标志；返回 false = 本帧没出来（编码器不给数据 / 尺寸非法），
     * 调用方应维持上一画面，【绝不能】把未编码的 YUY2 当压缩帧送出去。 */
    bool Encode(const uint8_t *yuy2, size_t n, bool wantKey,
                std::vector<uint8_t> &out, int &outFmt, bool &isKey);

    /* 同上，但【直接写进调用方缓冲】：outCap = 容量（不够则返回 false，不截断），
     * outLen 收实际长度。推流出口用它（省掉"编进 vector 再整帧拷走"那次拷贝）。
     * out 会被完整覆盖。 */
    bool EncodeTo(const uint8_t *yuy2, size_t n, bool wantKey,
                  uint8_t *out, size_t outCap, size_t &outLen, int &outFmt, bool &isKey);

private:
    /* ---- H.264 / H.265 访问单元组装（AUD + 参数集策略，照 Camera 库原实现）---- */
    void BuildH264Au(const uint8_t *auIn, size_t n, bool key);
    void BuildH265Au(const uint8_t *auIn, size_t n, bool key);

    int  m_w = 0, m_h = 0, m_fps = 30;
    int  m_fmt = FgVF_YUY2;
    int  m_quality = MJPEG_DEFAULT_QUALITY;      /* 默认档见 MjpegEncoder.h（全工程一份） */
    bool m_firstFrame = true;                    /* 本轮首帧：参数集必须内联 */

    std::vector<uint8_t> m_enc;                  /* H.264/H.265 编码输出缓冲（复用） */
    std::vector<uint8_t> m_au;                   /* 组装好的访问单元 */
    std::vector<uint8_t> m_paramSets;            /* H.264 SPS/PPS（Annex-B，含起始码） */
    std::vector<uint8_t> m_paramSets265;         /* H.265 VPS/SPS/PPS */

    MjpegEncoder    m_mjpeg;                     /* 共用库（MediaCommon） */
    H264Encoder     m_h264;
    H265Encoder     m_h265;
};
