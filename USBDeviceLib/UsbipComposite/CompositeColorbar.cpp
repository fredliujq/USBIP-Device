/* CompositeColorbar.cpp —— 彩条源实现
 * 帧生成照 vcam_source.cpp 的 TakeColorbar；按格式编码交给 CCompositeEncoder。 */
#include "CompositeColorbar.h"

#include <cstring>

extern "C" {
#include "colorbar.h"      /* 彩条生成（MediaCommon，符号由 media_common 提供） */
}

void CCompositeColorbar::SetOutput(int w, int h, int fps, int eFormat)
{
    m_w = w; m_h = h;
    if (fps > 0) m_fps = fps;
    m_fmt = eFormat;
    /* 真正的"重开编码器"由 CCompositeEncoder 在参数变化时自己判断 */
    m_enc.SetOutput(w, h, m_fps, eFormat, m_quality);
}

void CCompositeColorbar::SetMjpegQuality(int q)
{
    if (q > 0 && q <= 100) m_quality.store(q, std::memory_order_relaxed);
}

void CCompositeColorbar::Reset()
{
    m_idx = 0;
    m_enc.Reset();
}

bool CCompositeColorbar::Take(std::vector<uint8_t> &out, size_t &outLen, bool &key, int &fmt)
{
    outLen = 0;
    if (m_w <= 0 || m_h <= 0) return false;

    /* 生成"当前这一帧"动态彩条（YUY2），再交编码器按输出格式处理。
     * colorbar_t 只存"宽/高/帧大小"，无内部状态 —— 存成成员，尺寸变了才重init
     * （原来每帧新建 + init，纯属白做）。 */
    const size_t need = (size_t)m_w * (size_t)m_h * 2;
    if (m_yuy2.size() < need) m_yuy2.assign(need, 0);
    if (!m_cbReady || m_cbW != m_w || m_cbH != m_h) {
        colorbar_init(&m_cb, (uint16_t)m_w, (uint16_t)m_h);
        m_cbW = m_w; m_cbH = m_h; m_cbReady = true;
    }
    colorbar_fill_dynamic(&m_cb, m_yuy2.data(), m_idx);
    ++m_idx;

    /* 每秒第一个关键帧：主机任何时候接入都能立刻出图（中间帧用 P 帧，全 IDR 会
     * 让码流大几倍）。MJPEG / YUY2 每帧独立，编码器会直接报关键帧。 */
    const uint64_t fps = (uint64_t)(m_fps > 0 ? m_fps : 30);
    const bool wantKey = ((m_idx - 1) % fps) == 0;

    m_enc.SetOutput(m_w, m_h, m_fps, m_fmt, m_quality);
    /* 输出缓冲（环里复用帧的 data）按上界预留【一次】：预留后不收缩，后续帧直接
     * 复用容量 —— 否则每帧 resize 上界都会把新增部分清零（4K 下 16MB）。 */
    const size_t cap = need;
    if (out.size() < cap) out.resize(cap);
    bool isKey = false;
    if (!m_enc.EncodeTo(m_yuy2.data(), need, wantKey,
                       out.data(), out.size(), outLen, fmt, isKey))
        return false;
    key = isKey;
    return true;
}
