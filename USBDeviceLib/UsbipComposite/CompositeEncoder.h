/* CompositeEncoder.h —— YUY2 → 目标输出格式的编码器（库内共用）
 *
 * 谁在用：
 *   · 彩条源（CompositeColorbar）—— 没配视频文件时的回退画面，按输出格式现编；
 *   · 出口（CCompositeSource::FillVideo）—— 由库把解码出的 YUY2 编成目标格式
 *     （MJPEG / 原样 YUY2）。
 * 两处都是"拿一帧 YUY2，编成目标格式"，所以做成一份。
 *
 * 输出格式只有两种（UVC 描述符也只声明这两种）：
 *   YUY2  → 原样（不编，直接拷贝）
 *   MJPEG → 共用库 MjpegEncoder（与 camera / Usbip / frame_source 同一份实现、同一套参数）
 *
 * 尺寸 / 目标格式 / MJPEG 质量变化时会重开编码器（分辨率与 qmin/qmax 都写死在
 * 编码器上下文里）；Reset() 释放编码器（关源 / 关流时调用）。
 */
#pragma once
#include "CompositeInternal.h"
#include "MjpegEncoder.h"

class CCompositeEncoder
{
public:
    /* 设定输出参数（宽/高/帧率/目标格式 FgVF_*）与 MJPEG 质量。 */
    void SetOutput(int w, int h, int fps, int eFormat, int mjpegQuality);

    /* 释放编码器。 */
    void Reset();

    int  Format() const { return m_fmt; }

    /* 把一帧 YUY2（n 字节）编成目标格式，【直接写进调用方缓冲】。
     *   wantKey 保留给调用方表达"本帧希望是关键帧"，YUY2 与 MJPEG 每帧独立、
     *   恒为关键帧，这里不参与判断。
     * outCap = 缓冲容量（不够则返回 false，不截断），outLen 收实际长度（读数据用它，
     * 不要用调用方缓冲的 size()），outFmt 收本帧实际格式，isKey 收关键帧标志。
     * 返回 false = 本帧没出来（编码器不给数据 / 尺寸非法 / 装不下），调用方应维持
     * 上一画面，【绝不能】把未编码的 YUY2 当压缩帧送出去。 */
    bool EncodeTo(const uint8_t *yuy2, size_t n, bool wantKey,
                  uint8_t *out, size_t outCap, size_t &outLen, int &outFmt, bool &isKey);

private:
    int  m_w = 0, m_h = 0, m_fps = 30;
    int  m_fmt = FgVF_YUY2;
    int  m_quality = MJPEG_DEFAULT_QUALITY;      /* 默认档见 MjpegEncoder.h（全工程一份） */

    MjpegEncoder    m_mjpeg;                     /* 共用库（MediaCommon） */
};
