/* CompositeColorbar.cpp —— 彩条源实现
 * 照搬 Camera 库 vcam_source.cpp 的 TakeColorbar / BuildH264Au / BuildH265Au
 * 与它们的两个辅助函数（PushStartCode / ExtractParamSets[265]），逻辑未改，
 * 只把"Source& 的字段"换成"本对象的成员"。 */
#include "CompositeColorbar.h"

#include <cstring>

extern "C" {
#include "colorbar.h"      /* 彩条生成（MediaCommon，符号由 media_common 提供） */
}

/* ==================== H.264 / H.265 访问单元组装 ==================== */

static void PushStartCode(std::vector<uint8_t> &v)
{
    v.push_back(0); v.push_back(0); v.push_back(0); v.push_back(1);
}

/* 从 Annex-B 访问单元【开头】提取 SPS(7)/PPS(8) NAL（连起始码一起）。
 * 只取开头的连续参数集，遇到第一个非参数集 NAL 即停。 */
static void ExtractParamSets(const uint8_t *d, size_t n, std::vector<uint8_t> &out)
{
    out.clear();
    size_t i = 0;
    while (i + 4 < n) {
        size_t sc;
        if      (d[i] == 0 && d[i+1] == 0 && d[i+2] == 0 && d[i+3] == 1) sc = 4;
        else if (d[i] == 0 && d[i+1] == 0 && d[i+2] == 1)                sc = 3;
        else break;
        const size_t nalStart = i + sc;
        if (nalStart >= n) break;
        const uint8_t t = d[nalStart] & 0x1F;
        if (t != 7 && t != 8) break;
        size_t j = nalStart + 1;
        while (j + 2 < n) {
            if (d[j] == 0 && d[j+1] == 0 &&
                (d[j+2] == 1 || (j + 3 < n && d[j+2] == 0 && d[j+3] == 1)))
                break;
            ++j;
        }
        if (j + 2 >= n) j = n;
        out.insert(out.end(), d + i, d + j);
        i = j;
    }
}

/* H.265：NAL 头 2 字节，nal_unit_type 在 byte0 高 6 位；参数集 32=VPS/33=SPS/34=PPS */
static void ExtractParamSets265(const uint8_t *d, size_t n, std::vector<uint8_t> &out)
{
    out.clear();
    size_t i = 0;
    while (i + 4 < n) {
        size_t sc;
        if      (d[i] == 0 && d[i+1] == 0 && d[i+2] == 0 && d[i+3] == 1) sc = 4;
        else if (d[i] == 0 && d[i+1] == 0 && d[i+2] == 1)                sc = 3;
        else break;
        const size_t nalStart = i + sc;
        if (nalStart >= n) break;
        const uint8_t t = (uint8_t)((d[nalStart] >> 1) & 0x3F);
        if (t != 32 && t != 33 && t != 34) break;
        size_t j = nalStart + 2;
        while (j + 2 < n) {
            if (d[j] == 0 && d[j+1] == 0 &&
                (d[j+2] == 1 || (j + 3 < n && d[j+2] == 0 && d[j+3] == 1)))
                break;
            ++j;
        }
        if (j + 2 >= n) j = n;
        out.insert(out.end(), d + i, d + j);
        i = j;
    }
}

/* AUD(nal 9) + （条件）SPS/PPS + auIn，写进 m_au */
void CCompositeColorbar::BuildH264Au(const uint8_t *auIn, size_t n, bool key)
{
    if (m_paramSets.empty())
        ExtractParamSets(auIn, n, m_paramSets);

    m_au.clear();

    /* ① AUD：每个 AU 一个（primary_pic_type 占高 3 位：0=I(0x10)，1=I/P(0x30)） */
    PushStartCode(m_au);
    m_au.push_back(0x09);
    m_au.push_back(key ? 0x10 : 0x30);

    /* ② SPS/PPS：只在 IDR / 本轮首帧内联；上游已内联过就不重复插 */
    bool alreadyHasParam = false;
    {
        size_t i = 0;
        while (i + 4 < n) {
            size_t sc;
            if      (auIn[i] == 0 && auIn[i+1] == 0 && auIn[i+2] == 0 && auIn[i+3] == 1) sc = 4;
            else if (auIn[i] == 0 && auIn[i+1] == 0 && auIn[i+2] == 1)                   sc = 3;
            else break;
            if (i + sc >= n) break;
            const uint8_t t = auIn[i + sc] & 0x1F;
            if (t != 7 && t != 8) break;
            alreadyHasParam = true;
            break;
        }
    }
    if ((key || m_firstFrame) && !alreadyHasParam && !m_paramSets.empty())
        m_au.insert(m_au.end(), m_paramSets.begin(), m_paramSets.end());

    m_au.insert(m_au.end(), auIn, auIn + n);
}

void CCompositeColorbar::BuildH265Au(const uint8_t *auIn, size_t n, bool key)
{
    if (m_paramSets265.empty())
        ExtractParamSets265(auIn, n, m_paramSets265);

    m_au.clear();

    /* ① AUD（nal 35）：byte0 = (35<<1) = 0x46，byte1 = nuh_layer_id(0)<<3 | tid_plus1(1) */
    PushStartCode(m_au);
    m_au.push_back(0x46);
    m_au.push_back(0x01);
    m_au.push_back(key ? 0x10 : 0x30);

    /* ② VPS/SPS/PPS：只在 IRAP / 本轮首帧内联（与 H.264 同策略） */
    bool alreadyHasParam = false;
    {
        size_t i = 0;
        while (i + 4 < n) {
            size_t sc;
            if      (auIn[i] == 0 && auIn[i+1] == 0 && auIn[i+2] == 0 && auIn[i+3] == 1) sc = 4;
            else if (auIn[i] == 0 && auIn[i+1] == 0 && auIn[i+2] == 1)                   sc = 3;
            else break;
            if (i + sc >= n) break;
            const uint8_t t = (uint8_t)((auIn[i + sc] >> 1) & 0x3F);
            if (t != 32 && t != 33 && t != 34) break;
            alreadyHasParam = true;
            break;
        }
    }
    if ((key || m_firstFrame) && !alreadyHasParam && !m_paramSets265.empty())
        m_au.insert(m_au.end(), m_paramSets265.begin(), m_paramSets265.end());

    m_au.insert(m_au.end(), auIn, auIn + n);
}

/* ==================== 输出参数 / 生命周期 ==================== */

void CCompositeColorbar::SetOutput(int w, int h, int fps, int eFormat)
{
    if (w != m_w || h != m_h || eFormat != m_fmt) {
        /* 尺寸或格式变了：编码器必须重开（分辨率写死在编码器上下文里） */
        m_mjpeg.FreeCtx();
        m_h264.close();
        m_h265.close();
        m_paramSets.clear();
        m_paramSets265.clear();
        m_firstFrame = true;
    }
    m_w = w; m_h = h;
    if (fps > 0) m_fps = fps;
    m_fmt = eFormat;
}

void CCompositeColorbar::SetMjpegQuality(int q)
{
    if (q > 0 && q <= 100) m_quality = q;
}

void CCompositeColorbar::Reset()
{
    m_mjpeg.FreeCtx();
    m_h264.close();
    m_h265.close();
    m_paramSets.clear();
    m_paramSets265.clear();
    m_idx = 0;
    m_firstFrame = true;
}

/* ==================== 产出一帧 ==================== */
/* = TakeColorbar：先统一生成"当前这一帧"动态彩条，再按输出格式处理 */
bool CCompositeColorbar::Take(std::vector<uint8_t> &out, bool &key, int &fmt)
{
    if (m_w <= 0 || m_h <= 0) return false;

    const size_t need = (size_t)m_w * (size_t)m_h * 2;
    if (m_yuy2.size() < need) m_yuy2.assign(need, 0);
    {
        colorbar_t cb;
        colorbar_init(&cb, (uint16_t)m_w, (uint16_t)m_h);
        colorbar_fill_dynamic(&cb, m_yuy2.data(), m_idx);
    }
    ++m_idx;

    const uint64_t fps = (uint64_t)(m_fps > 0 ? m_fps : 30);
    const bool needKey = ((m_idx - 1) % fps) == 0;      /* 每秒第一个关键帧 */

    if (m_fmt == FgVF_YUY2) {
        out.assign(m_yuy2.begin(), m_yuy2.end());
        key = true;                                     /* 未压缩：每帧独立 */
        fmt = FgVF_YUY2;
        return true;
    }

    if (m_fmt == FgVF_MJPEG) {
        /* JPEG 每帧独立，天然支持动态彩条；原地编码（YUY2 进、JPEG 出） */
        int len = (int)m_yuy2.size();
        FgVideoHeader h;
        memset(&h, 0, sizeof(h));
        h.iWidth = m_w; h.iHeight = m_h; h.iFps = m_fps; h.eFormat = FgVF_YUY2;
        if (m_mjpeg.MakeEffect(m_yuy2.data(), len, h) != 1) return false;
        out.assign(m_yuy2.data(), m_yuy2.data() + len);
        key = true;
        fmt = FgVF_MJPEG;
        return true;
    }

    if (m_fmt == FgVF_H264) {
        if (!m_h264.isOpen()) {
            if (!m_h264.open(m_w, m_h, m_fps)) return false;
        }
        if (m_enc.size() < (size_t)m_w * (size_t)m_h)
            m_enc.assign((size_t)m_w * (size_t)m_h, 0);
        const size_t hn = m_h264.encode(m_yuy2.data(), m_enc.data(), m_enc.size(), needKey);
        if (hn == 0) return false;
        BuildH264Au(m_enc.data(), hn, needKey);
        out.assign(m_au.begin(), m_au.end());
        key = needKey;
        fmt = FgVF_H264;
        m_firstFrame = false;
        return true;
    }

    if (m_fmt == FgVF_H265) {
        if (!m_h265.isOpen()) {
            if (!m_h265.open(m_w, m_h, m_fps)) return false;
        }
        if (m_enc.size() < (size_t)m_w * (size_t)m_h)
            m_enc.assign((size_t)m_w * (size_t)m_h, 0);
        const size_t hn = m_h265.encode(m_yuy2.data(), m_enc.data(), m_enc.size(), needKey);
        if (hn == 0) return false;
        BuildH265Au(m_enc.data(), hn, needKey);
        out.assign(m_au.begin(), m_au.end());
        key = needKey;
        fmt = FgVF_H265;
        m_firstFrame = false;
        return true;
    }

    return false;                                        /* 其它格式没有彩条输出 */
}
