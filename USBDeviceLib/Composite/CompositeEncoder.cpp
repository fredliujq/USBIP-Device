/* CompositeEncoder.cpp —— 实现见头文件说明。
 * 编码部分与 AU 组装逻辑来自 Camera 库 vcam_source.cpp 的 TakeColorbar /
 * BuildH264Au / BuildH265Au（随源引擎移出后，那份实现在复合库里继续用）。 */
#include "CompositeEncoder.h"

#include <cstring>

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
void CCompositeEncoder::BuildH264Au(const uint8_t *auIn, size_t n, bool key)
{
    if (m_paramSets.empty())
        ExtractParamSets(auIn, n, m_paramSets);

    m_au.clear();

    /* ① AUD：每个 AU 一个（primary_pic_type 占高 3 位：0=I(0x10)，1=I/P(0x30)） */
    PushStartCode(m_au);
    m_au.push_back(0x09);
    m_au.push_back(key ? 0x10 : 0x30);

    /* ② SPS/PPS：只在 IDR / 本轮首帧内联；上游已内联过就不重复插。
     * 每帧都注入会让主机 packetizer 每帧重解析参数集 → 周期性重配置 = 画面跳。 */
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

void CCompositeEncoder::BuildH265Au(const uint8_t *auIn, size_t n, bool key)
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

void CCompositeEncoder::SetOutput(int w, int h, int fps, int eFormat, int mjpegQuality)
{
    if (w != m_w || h != m_h || eFormat != m_fmt) {
        /* 尺寸或格式变了：编码器必须重开（分辨率写死在上下文里），
         * 参数集也要重新提取（H.264/H.265）。 */
        m_mjpeg.close();
        m_h264.close();
        m_h265.close();
        m_paramSets.clear();
        m_paramSets265.clear();
        m_firstFrame = true;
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
    m_h264.close();
    m_h265.close();
    m_paramSets.clear();
    m_paramSets265.clear();
    m_firstFrame = true;
}

/* ==================== 编一帧 ==================== */

bool CCompositeEncoder::Encode(const uint8_t *yuy2, size_t n, bool wantKey,
                               std::vector<uint8_t> &out, int &outFmt, bool &isKey)
{
    /* 便利版：按上界预留 out 的容量（复用），编完再收缩到实际长度。
     * 彩条源走这条（它的 out 是环里复用帧的 data，池化后不会每帧分配）。 */
    if (m_w <= 0 || m_h <= 0) return false;
    const size_t cap = (size_t)m_w * (size_t)m_h * 2;      /* 上界 = YUY2 原帧大小 */
    if (out.size() < cap) out.resize(cap);
    size_t len = 0;
    if (!EncodeTo(yuy2, n, wantKey, out.data(), out.size(), len, outFmt, isKey))
        return false;
    out.resize(len);
    return true;
}

/* 编一帧【直接写进调用方缓冲】。推流出口（FillVideo）用它：少一次整帧拷贝。
 * out 会被完整覆盖，outLen 收实际长度；容量不够返回 false（不截断，也不半帧）。 */
bool CCompositeEncoder::EncodeTo(const uint8_t *yuy2, size_t n, bool wantKey,
                                 uint8_t *out, size_t outCap, size_t &outLen,
                                 int &outFmt, bool &isKey)
{
    outLen = 0;
    if (yuy2 == nullptr || n == 0 || out == nullptr || outCap == 0) return false;
    if (m_w <= 0 || m_h <= 0) return false;

    if (m_fmt == FgVF_YUY2) {
        if (n > outCap) return false;
        memcpy(out, yuy2, n);                /* 原样：一次拷贝（原来是 assign + memcpy 两次） */
        outLen = n;
        outFmt = FgVF_YUY2;
        isKey  = true;                       /* 未压缩：每帧独立 */
        return true;
    }

    if (m_fmt == FgVF_MJPEG) {
        /* MJPEG 走【共用库】的 MjpegEncoder（MediaCommon）：与 camera / Usbip /
         * frame_source / 彩条回退同一份实现、同一套参数（见 MjpegEncoder.h 的参数
         * 清单），库内不再自备一份编码器。
         * 【直接编进 out】：encode() 内部自己从调用方的 YUY2 做 sws 转换，出来就是
         * 最终 JPEG —— 全程零次全帧拷贝（原来是"编进缓冲再整帧拷到 out"）。 */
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

    /* H.264 / H.265：编码结果落 m_enc（复用），组装 AU 落 m_au（复用），
     * 再整帧拷进 out —— 组装必须在库内缓冲里做，这一次拷贝省不掉。 */
    const size_t cap = (size_t)m_w * (size_t)m_h;      /* 压缩帧上界 */
    if (m_enc.size() < cap) m_enc.assign(cap, 0);

    if (m_fmt == FgVF_H264 || m_fmt == FgVF_H265) {
        const bool h265 = (m_fmt == FgVF_H265);
        if (h265) {
            if (!m_h265.isOpen() && !m_h265.open(m_w, m_h, m_fps)) return false;
        } else {
            if (!m_h264.isOpen() && !m_h264.open(m_w, m_h, m_fps)) return false;
        }
        const size_t hn = h265
            ? m_h265.encode(yuy2, m_enc.data(), m_enc.size(), wantKey)
            : m_h264.encode(yuy2, m_enc.data(), m_enc.size(), wantKey);
        if (hn == 0) return false;
        if (h265) BuildH265Au(m_enc.data(), hn, wantKey);
        else      BuildH264Au(m_enc.data(), hn, wantKey);
        if (m_au.size() > outCap) return false;
        memcpy(out, m_au.data(), m_au.size());
        outLen = m_au.size();
        outFmt = m_fmt;
        isKey  = wantKey;
        m_firstFrame = false;
        return true;
    }

    return false;                            /* 其它格式没有编码器 */
}
