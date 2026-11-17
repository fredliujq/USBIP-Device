/* CompositeEncoder.cpp —— 实现见头文件说明。
 * 只剩两路输出：YUY2（原样）与 MJPEG（共用库编码器）。 */
#include "CompositeEncoder.h"

#include <cstring>

/* ==================== 输出参数 / 生命周期 ==================== */

void CCompositeEncoder::SetOutput(int w, int h, int fps, int eFormat, int mjpegQuality)
{
    if (w != m_w || h != m_h || eFormat != m_fmt) {
        /* 尺寸或格式变了：编码器必须重开（分辨率写死在上下文里） */
        m_mjpeg.close();
    }
    m_w = w; m_h = h;
    if (fps > 0) m_fps = fps;
    m_fmt = eFormat;
    /* 质量变了也要重开 MJPEG：qmin/qmax 是 open 时定下的，运行中不会变 */
    if (mjpegQuality > 0 && mjpegQuality <= 100 && mjpegQuality != m_quality) {
        m_quality = mjpegQuality;
        m_mjpeg.close();
    }
}

void CCompositeEncoder::Reset()
{
    m_mjpeg.close();
}

/* ==================== 编一帧 ==================== */

/* 编一帧【直接写进调用方缓冲】。出口（FillVideo）与彩条源（CompositeColorbar）
 * 都用它：少一次整帧拷贝，也不会有"按上界 resize 把缓冲清零"的浪费。
 * out 会被完整覆盖，outLen 收实际长度；容量不够返回 false（不截断，也不半帧）。 */
bool CCompositeEncoder::EncodeTo(const uint8_t *yuy2, size_t n, bool /*wantKey*/,
                                 uint8_t *out, size_t outCap, size_t &outLen,
                                 int &outFmt, bool &isKey)
{
    outLen = 0;
    if (yuy2 == nullptr || n == 0 || out == nullptr || outCap == 0) return false;
    if (m_w <= 0 || m_h <= 0) return false;

    if (m_fmt == FgVF_YUY2) {
        if (n > outCap) return false;
        memcpy(out, yuy2, n);                /* 原样：一次拷贝 */
        outLen = n;
        outFmt = FgVF_YUY2;
        isKey  = true;                       /* 未压缩：每帧独立 */
        return true;
    }

    if (m_fmt == FgVF_MJPEG) {
        /* MJPEG 走【共用库】的 MjpegEncoder（MediaCommon）：与 camera / Usbip /
         * frame_source / 彩条回退同一份实现、同一套参数（见 MjpegEncoder.h）。
         * 【直接编进 out】：encode() 内部自己从调用方的 YUY2 做 sws 转换，出来就是
         * 最终 JPEG —— 全程零次全帧拷贝。 */
        const size_t need = (size_t)m_w * (size_t)m_h * 2;
        if (n < need) return false;
        if (!m_mjpeg.isOpen() && !m_mjpeg.open(m_w, m_h, m_quality)) return false;
        const size_t len = m_mjpeg.encode(yuy2, out, outCap);
        if (len == 0) return false;          /* 装不下 / 编码器不给数据：维持上一画面 */
        outLen = len;
        outFmt = FgVF_MJPEG;
        isKey  = true;                       /* JPEG 每帧独立 */
        return true;
    }

    return false;                            /* 其它格式没有编码器 */
}
