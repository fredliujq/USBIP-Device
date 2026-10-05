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

bool CCompositeColorbar::Take(std::vector<uint8_t> &out, bool &key, int &fmt)
{
    if (m_w <= 0 || m_h <= 0) return false;

    /* 生成"当前这一帧"动态彩条（YUY2），再交编码器按输出格式处理 */
    const size_t need = (size_t)m_w * (size_t)m_h * 2;
    if (m_yuy2.size() < need) m_yuy2.assign(need, 0);
    {
        colorbar_t cb;
        colorbar_init(&cb, (uint16_t)m_w, (uint16_t)m_h);
        colorbar_fill_dynamic(&cb, m_yuy2.data(), m_idx);
    }
    ++m_idx;

    /* 每秒第一个关键帧：主机任何时候接入都能立刻出图（中间帧用 P 帧，全 IDR 会
     * 让码流大几倍）。MJPEG / YUY2 每帧独立，编码器会直接报关键帧。 */
    const uint64_t fps = (uint64_t)(m_fps > 0 ? m_fps : 30);
    const bool wantKey = ((m_idx - 1) % fps) == 0;

    m_enc.SetOutput(m_w, m_h, m_fps, m_fmt, m_quality);
    bool isKey = false;
    if (!m_enc.Encode(m_yuy2.data(), need, wantKey, out, fmt, isKey))
        return false;
    key = isKey;
    return true;
}
