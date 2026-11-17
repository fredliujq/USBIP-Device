/* VideoFileSource.cpp —— 视频文件源插件实现（声明见 VideoFileSource.h）
 * 节奏规则：麦克风不开 → 视频按墙钟自走（音频解了即丢）；
 * 麦克风交付 → 以音频已播位置为主时钟，音频从当前位置接上。
 */
#include "CompositeSource.h"
#include <tchar.h>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <algorithm>

/* 诊断日志：走库内统一日志出口（VCamLogLine）—— 不再是移植来源那个写死路径的
 * 临时文件实现。注册了 sink 就进宿主日志，否则进调试输出。 */
#define SrcLog VCamLogLine

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>
}

static std::string WideToUtf8(const std::wstring &w)
{
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

static int MapCodecId(AVCodecID id)
{
    switch (id) {
    case AV_CODEC_ID_H264:  return FgCodec_H264;
    case AV_CODEC_ID_HEVC:  return FgCodec_H265;
    case AV_CODEC_ID_MJPEG: return FgCodec_MJPEG;
    case AV_CODEC_ID_AAC:   return FgCodec_AAC;
    case AV_CODEC_ID_MP2:   return FgCodec_MP2;
    case AV_CODEC_ID_MP3:   return FgCodec_MP3;
    default:                return FgCodec_None;
    }
}

/* ==================== FgAnnexB ==================== */

/* 4 字节起始码（00 00 00 01）：访问单元内每个 NAL 前都要有它。 */
static void PutStartCode(std::vector<uint8_t> &v)
{ v.push_back(0); v.push_back(0); v.push_back(0); v.push_back(1); }

static void PutNal(std::vector<uint8_t> &v, const uint8_t *p, size_t n)
{ PutStartCode(v); v.insert(v.end(), p, p + n); }

/* d[i] 处的起始码长度（3 / 4），不是起始码返回 0。 */
static size_t StartCodeLenAt(const uint8_t *d, size_t n, size_t i)
{
    if (i + 3 <= n && d[i] == 0 && d[i+1] == 0 && d[i+2] == 1) return 3;
    if (i + 4 <= n && d[i] == 0 && d[i+1] == 0 && d[i+2] == 0 && d[i+3] == 1) return 4;
    return 0;
}

/* H.264 nal_unit_type = 低 5 位；H.265 = byte0 高 6 位 */
static int NalTypeAt(const uint8_t *p, bool hevc)
{ return hevc ? ((p[0] >> 1) & 0x3F) : (p[0] & 0x1F); }

static bool IsParamSetNal(int type, bool hevc)
{
    return hevc ? (type == 32 || type == 33 || type == 34)   /* VPS / SPS / PPS */
                : (type == 7  || type == 8);                 /* SPS / PPS */
}

/* AU 开头是否已内联参数集（有就不再重复插一份：重复虽合法但纯属浪费，
 * 且会让解码器每帧重解析参数集 → 周期性重配置 → "画面跳一下"）。 */
static bool AuHasParamSets(const std::vector<uint8_t> &au, bool hevc)
{
    size_t i = 0;
    while (i + 4 < au.size()) {
        const size_t sc = StartCodeLenAt(au.data(), au.size(), i);
        if (sc == 0) break;
        if (i + sc >= au.size()) break;
        if (!IsParamSetNal(NalTypeAt(au.data() + i + sc, hevc), hevc)) break;
        return true;
    }
    return false;
}

/* 从 Annex-B 访问单元【开头】提取连续的参数集 NAL（连起始码一起），遇到第一个
 * 非参数集 NAL 即止 —— extradata 缺失时（TS / 裸流）的兜底路径。 */
static void ExtractParamSetsFromAu(const std::vector<uint8_t> &au, bool hevc,
                                   std::vector<uint8_t> &out)
{
    out.clear();
    size_t i = 0;
    while (i + 4 < au.size()) {
        const size_t sc = StartCodeLenAt(au.data(), au.size(), i);
        if (sc == 0) break;
        const size_t nalStart = i + sc;
        if (nalStart >= au.size()) break;
        if (!IsParamSetNal(NalTypeAt(au.data() + nalStart, hevc), hevc)) break;
        size_t j = nalStart + (hevc ? 2 : 1);
        while (j + 2 < au.size()) {
            if (au[j] == 0 && au[j+1] == 0 &&
                (au[j+2] == 1 || (j + 3 < au.size() && au[j+2] == 0 && au[j+3] == 1)))
                break;
            ++j;
        }
        if (j + 2 >= au.size()) j = au.size();
        out.insert(out.end(), au.begin() + (long)i, au.begin() + (long)j);
        i = j;
    }
}

/* 长度前缀 → 起始码 */
static void LengthToAnnexB(const uint8_t *d, int n, int lenSize, std::vector<uint8_t> &out)
{
    int pos = 0;
    while (pos + lenSize <= n) {
        long len = 0;
        for (int i = 0; i < lenSize; ++i) len = (len << 8) | d[pos + i];
        pos += lenSize;
        if (len <= 0 || pos + (int)len > n) break;
        PutStartCode(out);
        out.insert(out.end(), d + pos, d + pos + (int)len);
        pos += (int)len;
    }
}

/* 裸流兜底：容器没设 AV_PKT_FLAG_KEY 时扫 NAL 判关键帧
 * （H.264 = IDR 类型 5；H.265 = IRAP 类型 16..21）。 */
static bool PacketHasKeyNal(const uint8_t *d, int size, bool hevc)
{
    if (d == nullptr || size < 5) return false;
    for (int i = 0; i + 4 < size; ++i) {
        if (d[i] == 0 && d[i+1] == 0) {
            int nalStart = -1;
            if      (d[i+2] == 0 && d[i+3] == 1) nalStart = i + 4;
            else if (d[i+2] == 1)                nalStart = i + 3;
            if (nalStart >= 0 && nalStart < size) {
                const int t = NalTypeAt(d + nalStart, hevc);
                if (hevc ? (t >= 16 && t <= 21) : (t == 5)) return true;
            }
        }
    }
    return false;
}

void FgAnnexB::Init(const uint8_t *ex, int n, bool isHevc)
{
    paramSets.clear(); lenSize = 4; hevc = isHevc; lenPrefixed = false;
    if (ex == nullptr || n <= 0) return;

    if (!isHevc) {
        /* avcC（ISO/IEC 14496-15）：
         *   0 配置版本 | 1 profile | 2 compat | 3 level
         *   4 保留(6)+lengthSizeMinusOne(2) | 5 保留(3)+numOfSPS(5)
         *   其后 numOfSPS 个 [2字节长度 + SPS]，再 1 字节 numOfPPS，
         *   再 numOfPPS 个 [2字节长度 + PPS]。
         * 【坑】numOfSPS 在偏移 5，SPS 数组从偏移 6 才开始 —— 少挪这一个字节
         * 会把 SPS 计数字节当成长度高位读，解出乱码参数集插进 IDR 前，
         * 码流当场被打坏（H.264 直通黑屏的主因）。 */
        if (n < 7 || ex[0] != 1) return;
        lenSize     = (ex[4] & 0x03) + 1;
        lenPrefixed = true;
        int pos = 5;
        const int numSps = ex[pos++] & 0x1F;
        for (int i = 0; i < numSps && pos + 2 <= n; ++i) {
            const int len = (int)(((unsigned)ex[pos] << 8) | ex[pos+1]); pos += 2;
            if (len <= 0 || pos + len > n) break;
            PutNal(paramSets, ex + pos, (size_t)len); pos += len;
        }
        if (pos >= n) return;
        const int numPps = ex[pos++];
        for (int i = 0; i < numPps && pos + 2 <= n; ++i) {
            const int len = (int)(((unsigned)ex[pos] << 8) | ex[pos+1]); pos += 2;
            if (len <= 0 || pos + len > n) break;
            PutNal(paramSets, ex + pos, (size_t)len); pos += len;
        }
    } else {
        /* hvcC（ISO/IEC 14496-15）：22 字节头 + numOfArrays 个
         *   [1字节 type(低6位)][2字节 numNalus][若干 2字节长度 + NAL]。
         * lengthSizeMinusOne 在偏移 21 低 2 位，numOfArrays 在偏移 22。
         * 【不能按 avcC 布局解析】—— 两者头部长度与字段位置完全不同，
         * 套 avcC 的读法会解出乱码参数集（H.265 直通黑屏的主因）。 */
        if (n < 23 || ex[0] != 1) return;
        lenSize     = (ex[21] & 0x03) + 1;
        lenPrefixed = true;
        std::vector<std::vector<uint8_t>> vps, sps, pps;
        int pos = 23;
        const int numArrays = ex[22];
        for (int a = 0; a < numArrays && pos + 3 <= n; ++a) {
            const int type   = ex[pos] & 0x3F; pos += 1;
            const int numNal = (int)(((unsigned)ex[pos] << 8) | ex[pos+1]); pos += 2;
            for (int k = 0; k < numNal && pos + 2 <= n; ++k) {
                const int len = (int)(((unsigned)ex[pos] << 8) | ex[pos+1]); pos += 2;
                if (len <= 0 || pos + len > n) break;
                if      (type == 32) vps.emplace_back(ex + pos, ex + pos + len);
                else if (type == 33) sps.emplace_back(ex + pos, ex + pos + len);
                else if (type == 34) pps.emplace_back(ex + pos, ex + pos + len);
                pos += len;
            }
        }
        /* 顺序必须是 VPS → SPS → PPS，解码器按此初始化 */
        for (auto &v : vps) PutNal(paramSets, v.data(), v.size());
        for (auto &v : sps) PutNal(paramSets, v.data(), v.size());
        for (auto &v : pps) PutNal(paramSets, v.data(), v.size());
    }
}

bool FgAnnexB::IsAnnexB(const uint8_t *d, int n) const
{
    return n >= 4 && d[0]==0 && d[1]==0 && (d[2]==1 || (d[2]==0 && d[3]==1));
}

void FgAnnexB::Convert(const uint8_t *d, int n, bool bKey, std::vector<uint8_t> &out)
{
    /* ① 起始码化。lenPrefixed 由 extradata 判定（mp4/mkv），非长度前缀的
     *    容器（TS / 裸流）才用启发式 —— 见结构注释里的"坑"。
     *    中间缓冲用成员 scratch（复用容量，避免每帧新建 vector）。 */
    std::vector<uint8_t> &au = scratch;
    au.clear();
    if (lenPrefixed) {
        LengthToAnnexB(d, n, lenSize, au);
        if (au.empty()) au.assign(d, d + n);
    } else if (IsAnnexB(d, n)) {
        au.assign(d, d + n);
    } else {
        LengthToAnnexB(d, n, 4, au);
        if (au.empty()) au.assign(d, d + n);
    }

    /* ② 参数集：extradata 没给就从码流里现提取（TS / 裸流） */
    if (paramSets.empty())
        ExtractParamSetsFromAu(au, hevc, paramSets);

    /* ③ 组装访问单元：AUD +（关键帧且未内联时）参数集 + 码流
     *    AUD 每个 AU 一个 —— UVC 帧基格式靠它划 AU 边界。缺了它，
     *    VLC 在 avcodec 前强制插的 packetizer 切不出 AU，直接解不出图。
     *    out 是调用方复用的缓冲：clear() 只清长度、容量留着。 */
    out.clear();
    out.reserve(au.size() + paramSets.size() + 8);
    PutStartCode(out);
    if (hevc) {
        out.push_back(0x46);                    /* (35<<1)：AUD nal_unit_type = 35 */
        out.push_back(0x01);                    /* nuh_layer_id(0)<<3 | tid_plus1(1) */
        out.push_back(bKey ? 0x10 : 0x30);      /* pic_type：0=I / 1=I,P */
    } else {
        out.push_back(0x09);                    /* nal 9 = AUD */
        out.push_back(bKey ? 0x10 : 0x30);      /* primary_pic_type：0=I / 1=I,P */
    }
    if (bKey && !AuHasParamSets(au, hevc) && !paramSets.empty())
        out.insert(out.end(), paramSets.begin(), paramSets.end());
    out.insert(out.end(), au.begin(), au.end());
}

/* ==================== FgRing ==================== */

template <typename T>
void FgRing<T>::Push(T v)
{
    std::lock_guard<std::mutex> lk(mx);
    if (q.size() >= cap) {                       /* 满：丢最旧（实时语义） */
        if (!q.empty()) { delete q.front(); q.pop_front(); }
    }
    q.push_back(v);
    cvPop.notify_one();
}

/* 满则【等空位】，绝不丢帧。
 * 直通（压缩帧）必须用这个：H.264/H.265 的 P/B 帧依赖前面的参考帧，为了给新帧
 * 腾位置而丢掉队首那帧，就等于吞掉参考链中间的一环 —— 主机侧直接花屏。
 * 旧架构为此直通专门走同步、严格按序的 frame_source_read_next()（由推帧节拍
 * 驱动，天然不会丢帧）；新架构有独立解码线程，这里用"生产者等待"达到同样效果。
 * quit 置位时（正在停止）不再等，退化为丢最旧，保证解码线程能退出。 */
template <typename T>
void FgRing<T>::PushWait(T v, const std::atomic<bool> &quit)
{
    std::unique_lock<std::mutex> lk(mx);
    while (q.size() >= cap) {
        if (quit.load(std::memory_order_relaxed)) break;
        cvSpace.wait_for(lk, std::chrono::milliseconds(20));
    }
    if (q.size() >= cap) {                       /* 退出中：丢最旧以让出位置 */
        if (!q.empty()) { delete q.front(); q.pop_front(); }
    }
    q.push_back(v);
    cvPop.notify_one();
}

template <typename T>
T FgRing<T>::Pop(int iWaitMs)
{
    std::unique_lock<std::mutex> lk(mx);
    /* iWaitMs <= 0（取数路径每帧/每 1ms 都走这条）不碰条件变量：wait_for(0ms) 的效果
     * 就是"锁内查一次"，直接查省掉条件变量那套开销。 */
    if (iWaitMs > 0)
        cvPop.wait_for(lk, std::chrono::milliseconds(iWaitMs), [&]{ return !q.empty(); });
    if (q.empty()) return nullptr;
    T v = q.front(); q.pop_front();
    cvSpace.notify_one();
    return v;
}

/* 队头放回（绝不丢帧）：FillVideo 拿到关键帧后若已领先主时钟，放回并返回无帧，
 * 渲染器维持上一画面（冻结），等时钟追到该帧再送 —— 直通跳变若把画面"越过"
 * 主时钟，跳过量会永久保持（音画恒定偏移，实测 0.67s），必须靠冻结消除。 */
template <typename T>
void FgRing<T>::PushFront(T v)
{
    std::lock_guard<std::mutex> lk(mx);
    q.push_front(v);
    cvPop.notify_one();
}

template <typename T>
void FgRing<T>::Clear()
{
    std::lock_guard<std::mutex> lk(mx);
    while (!q.empty()) { delete q.front(); q.pop_front(); }
    cvSpace.notify_one();
}

template <typename T>
size_t FgRing<T>::Size()
{
    std::lock_guard<std::mutex> lk(mx);
    return q.size();
}

/* ==================== CCompositeSource ==================== */

CCompositeSource::CCompositeSource()
    : m_qVideo(FG_VIDEO_RING_CAP), m_qAudio(FG_AUDIO_RING_CAP)
{
    m_outVideo = {};
    m_audioPara = { FG_DEFAULT_SAMPLES, FG_DEFAULT_CHANNELS, FG_DEFAULT_BITS };
    fmt = nullptr; vIdx = aIdx = -1;
    vctx = actx = nullptr;
    frame = nullptr; pkt = nullptr;
    sws = nullptr; swr = nullptr;
    swrDirty = true; swsW = 0; swsH = 0; swsFmt = -1;
    swsOW = 0; swsOH = 0; swsDW = 0; swsDH = 0; m_decOutW = 0; m_decOutH = 0;
    passthrough = false; codecV = codecA = 0;
    m_srcFmt = -1;
    m_reqFmt.store(-1, std::memory_order_relaxed);
    m_needKey = false;
    m_audioPendPos = 0;
    quit = false; paused = false;
    baseUs = 0; fileDurationUs = 0; loopOffsetUs = 0;
    m_paceLastUs = -1;
    m_audioPlayedUs = 0; m_micActive = false;
    m_lastAudioDeliveredMs = 0; m_lastDecodedAudioUs = 0;
    m_lastVideoDeliveredMs = 0; m_audioAnchorPending = false;
    m_audioSilenceUs = 0; m_playStartMs = 0;
    m_lastPopPtsUs = 0; m_lastPopDtsUs = 0; m_wasActive = false;
}

CCompositeSource::~CCompositeSource()
{
    StopPlay();                       /* 线程已 join，此后才动 pkt / 池 */
    if (pkt) { av_packet_free(&pkt); pkt = nullptr; }
}

void CCompositeSource::GetOutVideoHeader(FgVideoHeader &h) { h = m_outVideo; }
void CCompositeSource::SetOutVideoHeader(const FgVideoHeader &h) { m_outVideo = h; }
void CCompositeSource::GetAudioPara(int &r, int &c, int &b)
{ r = m_audioPara.iSamples; c = m_audioPara.iChannels; b = m_audioPara.iBits; }
void CCompositeSource::SetAudioPara(int r, int c, int b)
{ m_audioPara.iSamples = r; m_audioPara.iChannels = c; m_audioPara.iBits = b; swrDirty = true; }
void CCompositeSource::SetPaused(bool p) { paused = p; }
bool CCompositeSource::IsPaused() const { return paused; }
int  CCompositeSource::DurationMs() const { return (int)(fileDurationUs / 1000); }

int CCompositeSource::OpenFile(const char *utf8)
{
    if (utf8 == nullptr || utf8[0] == '\0') return 0;
    /* 记住路径：composite_start() 不带 URL，靠它重新打开（见 StartPlay 的说明） */
    {
        const int n = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, nullptr, 0);
        std::wstring w((size_t)(n > 0 ? n : 1), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, utf8, -1, &w[0], n);
        if (!w.empty() && w.back() == L'\0') w.pop_back();
        m_strURL = w;
    }
    if (avformat_open_input(&fmt, utf8, nullptr, nullptr) != 0) return 0;
    if (avformat_find_stream_info(fmt, nullptr) < 0) return 0;

    vIdx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    aIdx = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (vIdx < 0 && aIdx < 0) return 0;

    long long vStart = 0, aStart = 0;
    if (vIdx >= 0) {
        AVStream *vs = fmt->streams[vIdx];
        codecV = MapCodecId(vs->codecpar->codec_id);
        annexb.Init(vs->codecpar->extradata, (int)vs->codecpar->extradata_size,
                    codecV == FgCodec_H265);
        vStart = av_rescale_q(vs->start_time != AV_NOPTS_VALUE ? vs->start_time : 0,
                              vs->time_base, { 1, FG_US_PER_SEC });
        /* 源的编码（库内域）：只有 H.264 / H.265 能与"同名输出格式"配成直通
         * （压缩帧原样透传，完全不解码）。MJPEG 源不在此列 —— 本库的 MJPEG 一直
         * 走"解码 → 现场编"（与 FilterGraph 的 MJPEG 编码滤镜同一路），保持原行为。 */
        m_srcFmt = (codecV == FgCodec_H264) ? FgVF_H264
                 : (codecV == FgCodec_H265) ? FgVF_H265
                 : -1;
        /* 【单格式】打开文件时就把"直通还是解码"定死（与以前完全一致）。
         * 【双格式】不能定死：描述符声明了两路，主机可能选任意一路 ——
         * 选中"源编码"那一路就直通（零解码开销、画质无损），选另一路才解码，
         * 见 UsePassthroughNow()。 */
        passthrough = !IsDualFormat() && (m_srcFmt >= 0 && m_outVideo.eFormat == m_srcFmt);
        {
            /* 【加锁】m_outVideo 与推流线程的 FillVideo 共享（它按此宽度/高度出帧）。
             * 顺带把"解码输出尺寸"快照下来 —— 解码线程据此把帧缩放到设备尺寸，
             * 之后只读写快照，不再碰 m_outVideo（避免跨线程无保护访问）。 */
            std::lock_guard<std::mutex> lk(m_vidMx);
            if (m_outVideo.iWidth <= 0) {
                m_outVideo.iWidth  = vs->codecpar->width;
                m_outVideo.iHeight = vs->codecpar->height;
            }
            m_decOutW = m_outVideo.iWidth;
            m_decOutH = m_outVideo.iHeight;
        }
    }
    if (aIdx >= 0) {
        AVStream *as = fmt->streams[aIdx];
        codecA = MapCodecId(as->codecpar->codec_id);
        aStart = av_rescale_q(as->start_time != AV_NOPTS_VALUE ? as->start_time : 0,
                              as->time_base, { 1, FG_US_PER_SEC });
    } else {
        codecA = FgCodec_None;
    }
    baseUs = (vStart < ((aIdx >= 0) ? aStart : vStart)) ? vStart : ((aIdx >= 0) ? aStart : vStart);
    if (fmt->duration > 0) fileDurationUs = fmt->duration;

    /* 创建解码器上下文：视频仅非透传（要解码）时需要；音频始终需要。
     * frame 由 MakeVideoSample / MakeAudioSample 共用。缺了它们，解码路径
     * 上 avcodec_send_packet(nullptr) 直接访问违例（已实测崩溃）。
     * 【双格式】即使当前选中的是直通那一路也要建解码器 —— 主机随时可能切到
     * 另一路（MJPEG），届时必须有解码链可用。 */
    if (vIdx >= 0 && (!passthrough || IsDualFormat())) {
        const AVCodec *vc = avcodec_find_decoder(fmt->streams[vIdx]->codecpar->codec_id);
        vctx = avcodec_alloc_context3(vc);
        avcodec_parameters_to_context(vctx, fmt->streams[vIdx]->codecpar);
        if (avcodec_open2(vctx, vc, nullptr) < 0) {
            avcodec_free_context(&vctx); vctx = nullptr;
        }
    }
    if (aIdx >= 0) {
        const AVCodec *ac = avcodec_find_decoder(fmt->streams[aIdx]->codecpar->codec_id);
        actx = avcodec_alloc_context3(ac);
        avcodec_parameters_to_context(actx, fmt->streams[aIdx]->codecpar);
        if (avcodec_open2(actx, ac, nullptr) < 0) {
            avcodec_free_context(&actx); actx = nullptr; aIdx = -1;
        }
    }
    frame = av_frame_alloc();
    return 1;
}

void CCompositeSource::CloseFile()
{
    if (vctx) { avcodec_free_context(&vctx); vctx = nullptr; }
    if (actx) { avcodec_free_context(&actx); actx = nullptr; }
    if (frame) { av_frame_free(&frame); frame = nullptr; }
    /* 【pkt 不在这里释放】它是解码线程复用的读包（成员），而本函数会在解码线程里
     * 被调用（文件末尾 NextFile）—— 在这里 free 会让循环里的 unref 踩已释放内存。
     * 由析构函数（线程已 join）负责释放。 */
    if (sws) { sws_freeContext(sws); sws = nullptr; }
    if (swr) { swr_free(&swr); swr = nullptr; }
    swrDirty = true;
    if (fmt) { avformat_close_input(&fmt); fmt = nullptr; }
    vIdx = aIdx = -1;
    loopOffsetUs = 0;
    /* 出口编码器 / 关键帧状态随源一起释放（换文件后分辨率多半不同，直接关干净）：
     * 单格式 MJPEG 与双格式出口都走 m_outEnc（见 FillVideo）。
     * 【加锁】这些与推流线程的 FillVideo 共享，文件末尾本函数在解码线程里被调用。 */
    {
        std::lock_guard<std::mutex> lk(m_vidMx);
        m_needKey = false;        /* 源已关：下次开流重新按"首帧必须关键帧"走 */
        m_outEncFmt = -1;
        m_outEncKeyLeft = 0;
        /* 编码器复位与推流线程的编码互斥（见 m_encMx 的说明）：本函数在解码线程里
         * 被调用，而推流线程可能正在编码这一帧。 */
        std::lock_guard<std::mutex> el(m_encMx);
        m_outEnc.Reset();
    }
    /* 【加锁】音频挂起缓冲与虚拟麦线程的 FillAudio 共享，绝不能裸清。 */
    {
        std::lock_guard<std::mutex> lk(m_audMx);
        m_audioPend.clear(); m_audioPendPos = 0;
    }
    m_micActive.store(false, std::memory_order_relaxed);
    m_lastAudioDeliveredMs.store(0, std::memory_order_relaxed);
    m_lastDecodedAudioUs.store(0, std::memory_order_relaxed);
    /* 对象池随源一起释放（停播后不必再占着几帧内存；换文件时重建 1~2 帧，不是
     * 每帧代价）。锁内取走、锁外 delete，避免持锁做释放。视频帧与音频块两套。 */
    {
        std::vector<FgVideoFrame*> drop;
        {
            std::lock_guard<std::mutex> lk(m_poolMx);
            drop.swap(m_pool);
        }
        for (FgVideoFrame *p : drop) delete p;
    }
    {
        std::vector<FgAudioBlock*> drop;
        {
            std::lock_guard<std::mutex> lk(m_aPoolMx);
            drop.swap(m_aPool);
        }
        for (FgAudioBlock *p : drop) delete p;
    }
}

/* ==================== 视频帧对象池 ==================== */

FgVideoFrame* CCompositeSource::AcquireVideoFrame()
{
    FgVideoFrame *f = nullptr;
    {
        std::lock_guard<std::mutex> lk(m_poolMx);
        if (!m_pool.empty()) { f = m_pool.back(); m_pool.pop_back(); }
    }
    if (f == nullptr) return new FgVideoFrame();
    /* 帧头字段必须复位：池里的帧还带着上一轮的 pts / 格式标志，不复位会让
     * FillVideo 按旧格式或旧时间戳处理（例如把解码帧当成彩条帧直送）。 */
    f->ptsUs = 0; f->dtsUs = 0; f->bKey = false; f->len = 0;
    f->w = 0; f->h = 0; f->outFmt = -1; f->srcFmt = -1;
    return f;                       /* data 保持不动：缓冲区与它的 size 都留着复用 */
}

void CCompositeSource::ReleaseVideoFrame(FgVideoFrame *f)
{
    if (f == nullptr) return;
    /* 【不清 data，连 size 都不清】留着 size 才能让下一帧"容量够就直接写、不 resize"
     * —— vector::resize 变大会把新增元素清零（4K 每帧 16MB），而这一帧的数据马上
     * 会被整帧覆盖。有效长度看 FgVideoFrame::len（生产者负责写）。 */
    f->len = 0;
    std::lock_guard<std::mutex> lk(m_poolMx);
    if (m_pool.size() < (size_t)FG_FRAME_POOL_CAP) m_pool.push_back(f);
    else delete f;
}

/* ---- 音频块对象池（块小，纯粹顺手；语义与视频池一致，但音频块的 data.size()
 *      就是"有效长度"（TrimAudioTo / FillAudio 都按它算时长），所以这里【不清长度】：
 *      下一帧 resize 上界时只有增量部分会被清零，随后又收缩到实际长度。 ---- */
FgAudioBlock* CCompositeSource::AcquireAudioBlock()
{
    FgAudioBlock *b = nullptr;
    {
        std::lock_guard<std::mutex> lk(m_aPoolMx);
        if (!m_aPool.empty()) { b = m_aPool.back(); m_aPool.pop_back(); }
    }
    if (b == nullptr) return new FgAudioBlock();
    b->ptsUs = 0;
    return b;
}

void CCompositeSource::ReleaseAudioBlock(FgAudioBlock *b)
{
    if (b == nullptr) return;
    std::lock_guard<std::mutex> lk(m_aPoolMx);
    if (m_aPool.size() < (size_t)FG_AUDIO_RING_CAP) m_aPool.push_back(b);
    else delete b;
}

bool CCompositeSource::MakeVideoSample(AVPacket *p, long long ptsUs, long long dtsUs)
{
    FgVideoFrame *f = AcquireVideoFrame();
    /* 【这一包直通还是解码】单格式 = 打开时定好的 passthrough；双格式 = 主机选中
     * 的那一路是不是就是源的编码（见 UsePassthroughNow）。 */
    const bool pass = UsePassthroughNow();
    if (pass) {
        /* 关键帧判定：容器的 AV_PKT_FLAG_KEY 为准。
         * 【只有裸流（TS / 裸 .h264/.h265，无 extradata）才允许扫 NAL 兜底】——
         * 长度前缀封装（mp4/mkv 的 avcC/hvcC）里每个 NAL 前面是 4 字节长度，
         * 扫起始码会把"NAL 长度恰好落在 0x00000120..0x0000012B"的字节误认成
         * "起始码 + IRAP"，于是 B/P 帧被当成关键帧推给驱动 → 宿主解码器从非
         * 关键帧起步 → 丢参考帧/花屏（H.265 直通实测就是这样）。 */
        bool key = (p->flags & AV_PKT_FLAG_KEY) != 0;
        if (!key && !annexb.lenPrefixed)
            key = PacketHasKeyNal(p->data, p->size, codecV == FgCodec_H265);
        /* 组装结果【直接写进 f->data】（它来自对象池，容量可复用）——
         * 不再每帧新建一个 vector 再 swap 过来（那样等于每帧丢掉一块池缓冲）。 */
        annexb.Convert(p->data, p->size, key, f->data);
        f->len   = f->data.size();            /* 直通帧：长度就是组装出来的 AU 大小 */
        f->bKey  = key;
        f->srcFmt = m_srcFmt;                 /* 自带格式 = 源编码（H.264 / H.265） */
    } else {
        if (vctx == nullptr) { ReleaseVideoFrame(f); return false; }
        if (avcodec_send_packet(vctx, p) < 0) { ReleaseVideoFrame(f); return false; }
        if (avcodec_receive_frame(vctx, frame) < 0) { ReleaseVideoFrame(f); return false; }
        int w = frame->width, h = frame->height;
        /* 【解码输出一律缩放到设备尺寸】摄像头参数（分辨率）与视频文件不一致时，
         * 出口是按设备尺寸工作的：YUY2 直送按"设备一帧大小"校验缓冲并写帧头，
         * MJPEG / H.264 编码器 open(设备w, 设备h) 后按【设备行距】读这段 YUY2。
         * 若这里按源尺寸出帧，两边行距不同 → 每行起点逐行错位（撕裂 / 重影 /
         * 花屏）；源更大时还会被出口判成"装不下"而不出图。所以统一缩放到设备
         * 尺寸（m_decOutW/H 为 0 = 上层没给设备尺寸，退回源尺寸，保持旧行为）。 */
        const int ow = (m_decOutW > 0) ? m_decOutW : w;
        const int oh = (m_decOutH > 0) ? m_decOutH : h;
        /* 【保持宽高比 + 居中黑边（letterbox / pillarbox）】直接把源拉伸到设备尺寸
         * 会变形（16:9 的源塞进 4:3 的摄像头就是拉扁），所以按【较小的那个缩放比】
         * 把画面完整装进设备尺寸，居中摆放，多出来的地方填黑。
         * 内容与横向偏移都取偶数：YUY2 以 2 像素为一个宏像素（Y0 U Y1 V），奇数
         * 宽/偏移会把色度错开半行，画面泛紫发绿。 */
        int dw = ow, dh = oh;
        if (w > 0 && h > 0) {
            const double sx = (double)ow / (double)w;
            const double sy = (double)oh / (double)h;
            const double s  = (sx < sy) ? sx : sy;      /* 取小 = 完整装下，不裁画面 */
            dw = ((int)(w * s + 0.5)) & ~1;
            dh =  (int)(h * s + 0.5);
            if (dw > ow) dw = ow;
            if (dh > oh) dh = oh;
            if (dw < 2)  dw = 2;
            if (dh < 1)  dh = 1;
        }
        const int offX = ((ow - dw) / 2) & ~1;
        const int offY = (oh - dh) / 2;
        /* 【只在容量不够时 resize】缓冲区由对象池复用：resize 变大会把新增元素清零
         * （4K 每帧 16MB），而下面 sws_scale 会整帧写满 —— 有效长度记在 f->len。 */
        const size_t strideB = (size_t)ow * 2;
        {
            const size_t need = strideB * (size_t)oh;
            if (f->data.size() < need) f->data.resize(need);
            f->len = need;
        }
        /* 解码输出多为 YUV420P（平面格式），必须转成 UVC 需要的 YUY2
         * （打包格式）—— 之前直接把 Y 平面当 YUY2 拷，画面是花的。 */
        if (sws == nullptr || swsW != w || swsH != h || swsFmt != frame->format ||
            swsOW != ow || swsOH != oh || swsDW != dw || swsDH != dh) {
            if (sws) { sws_freeContext(sws); sws = nullptr; }
            sws = sws_getContext(w, h, (AVPixelFormat)frame->format,
                                 dw, dh, AV_PIX_FMT_YUYV422,
                                 SWS_BILINEAR, nullptr, nullptr, nullptr);
            swsW = w; swsH = h; swsFmt = frame->format;
            swsOW = ow; swsOH = oh; swsDW = dw; swsDH = dh;
            if (sws == nullptr) { av_frame_unref(frame); ReleaseVideoFrame(f); return false; }
        }
        /* 黑边：只填画面【外面】那圈（内容区紧接着被 sws 整块覆盖）。帧缓冲来自
         * 对象池、上一帧的内容还在，不填就会露出上一画面。
         * YUY2 的黑 = Y 0x00 + U/V 0x80（中性色度），字节序 Y0 U Y1 V → 00 80 00 80… */
        if (offX > 0 || offY > 0 || dw < ow || dh < oh) {
            if (m_blackRow.size() != strideB) {
                m_blackRow.resize(strideB);
                for (size_t i = 0; i + 1 < strideB; i += 2) {
                    m_blackRow[i]     = 0x00;           /* Y */
                    m_blackRow[i + 1] = 0x80;           /* U / V 中性 */
                }
            }
            uint8_t *base = f->data.data();
            for (int y = 0; y < offY; ++y)              /* 上边（整行） */
                memcpy(base + (size_t)y * strideB, m_blackRow.data(), strideB);
            for (int y = offY + dh; y < oh; ++y)        /* 下边（整行） */
                memcpy(base + (size_t)y * strideB, m_blackRow.data(), strideB);
            if (offX > 0) {
                const size_t lb = (size_t)offX * 2;                 /* 左边 */
                const size_t rb = (size_t)(ow - offX - dw) * 2;     /* 右边 */
                for (int y = 0; y < dh; ++y) {
                    uint8_t *row = base + (size_t)(offY + y) * strideB;
                    memcpy(row, m_blackRow.data(), lb);
                    if (rb) memcpy(row + strideB - rb, m_blackRow.data(), rb);
                }
            }
        }
        /* 直接把缩放结果写进内容区（靠指针偏移 + 整帧行距定位），不经过临时缓冲 */
        uint8_t *dst[1] = { f->data.data() + (size_t)offY * strideB + (size_t)offX * 2 };
        int dstStride[1] = { (int)strideB };
        sws_scale(sws, frame->data, frame->linesize, 0, h, dst, dstStride);
        f->w = ow; f->h = oh; f->bKey = true;
        f->srcFmt = FgVF_YUY2;                /* 解码帧：出口按目标格式编（或目标本就是 YUY2） */
        av_frame_unref(frame);
    }
    f->ptsUs = ptsUs;
    f->dtsUs = dtsUs;
    /* 直通：ring 满时【等】而不是丢最旧的一帧 —— 丢一帧就是断参考链、主机花屏。
     * 解码输出的每一帧都是完整画面，丢旧保新才是正确的实时语义。 */
    if (pass) m_qVideo.PushWait(f, quit);
    else      m_qVideo.Push(f);
    return true;
}

bool CCompositeSource::MakeAudioSample(AVPacket *p, long long ptsUs)
{
    if (actx == nullptr || avcodec_send_packet(actx, p) < 0) return false;
    if (avcodec_receive_frame(actx, frame) < 0) return false;

    if (swrDirty || swr == nullptr) {
        if (swr) { swr_free(&swr); swr = nullptr; }
        AVChannelLayout inL, outL;
        av_channel_layout_default(&inL, frame->ch_layout.nb_channels);
        av_channel_layout_default(&outL, m_audioPara.iChannels);
        if (swr_alloc_set_opts2(&swr, &outL, AV_SAMPLE_FMT_S16, m_audioPara.iSamples,
                                &frame->ch_layout, (AVSampleFormat)frame->format,
                                frame->sample_rate, 0, nullptr) < 0 || swr_init(swr) < 0) {
            av_frame_unref(frame); return false;
        }
        swrDirty = false;
    }
    int outN = (int)swr_get_out_samples(swr, frame->nb_samples);
    if (outN <= 0) { av_frame_unref(frame); return false; }
    FgAudioBlock *b = AcquireAudioBlock();      /* 对象池复用（见 AcquireAudioBlock） */
    b->data.resize((size_t)outN * m_audioPara.iChannels * FG_BYTES_PER_SAMPLE);
    uint8_t *outPtr[1] = { b->data.data() };
    int n = swr_convert(swr, outPtr, outN, (const uint8_t**)frame->data, frame->nb_samples);
    const int srate = frame->sample_rate;
    av_frame_unref(frame);
    if (n <= 0) { ReleaseAudioBlock(b); return false; }
    b->data.resize((size_t)n * m_audioPara.iChannels * FG_BYTES_PER_SAMPLE);
    b->ptsUs = ptsUs;
    m_qAudio.Push(b);
    /* 记录最新解码到的音频位置 —— 开麦对齐用 */
    m_lastDecodedAudioUs.store(ptsUs + (long long)n * FG_US_PER_SEC / (long long)srate,
                               std::memory_order_relaxed);
    return true;
}

void CCompositeSource::DecodeLoop()
{
    /* 解码节奏（关键修复）：解码速度是实时的几十倍，全速解码会让有界队列
     * （丢旧保新）永远满载 —— 内容以解码速度前进 = 几十倍快进。
     *
     * 节流基准 =【麦克风在交付：音频已播位置】（用户既定原则：时间戳以
     * 音频为准）；麦克风没开：视频按墙钟自走，音频解了即丢。
     * 节流进度用 DTS（解码顺序，单调）：B 帧流的文件序 PTS 乱序，
     * 按 PTS 节流会把乱序回退误判成 seek 反复重锚 → 节流失效快进。 */
    using clock = std::chrono::steady_clock;
    while (!quit) {
        if (paused) { Sleep(50); m_paceLastUs = -1; continue; }

        /* 列表从空变成有文件（运行期补上文件 / 热替换）：打开首个，切到文件模式。
         * 少了这一步会一直出彩条 —— 源线程原来的判断只在开播那一刻做过一次。 */
        if (HasVideo() && fmt == nullptr) {
            std::lock_guard<std::mutex> lk(m_pathMx);
            m_pathIdx = 0;
            if (!m_paths.empty() && !OpenFile(m_paths[0].c_str())) {
                /* 打不开：保持彩条，下一轮再试 */
            }
            m_paceLastUs = -1;
            {
                /* 【加锁】m_needKey 与推流线程的 FillVideo 共享 */
                std::lock_guard<std::mutex> vlk(m_vidMx);
                m_needKey = true;
            }
            m_barAnchor  = clock::now();       /* 换到文件模式：墙钟锚点重建 */
            m_barNext    = m_barAnchor;
        }

        /* 【彩条模式】没有视频文件（或都打不开）：按帧周期出彩条。
         * Camera 库同语义（未配文件 → 彩条，而不是黑屏）。 */
        if (!HasVideo() || fmt == nullptr) {
            TakeColorbarFrame();
            continue;
        }

        /* 【读包复用】pkt 是成员，每轮 unref 后再用 —— 原来每包 av_packet_alloc/free
         * 一次（每秒几十次堆分配 + 缓冲分配）。 */
        if (pkt == nullptr) pkt = av_packet_alloc();
        if (pkt == nullptr) break;
        AVPacket *p = pkt;
        av_packet_unref(p);
        int r = av_read_frame(fmt, p);
        if (r < 0) {
            if (!quit) {
                /* 文件播完：切列表里下一个（只有一个文件时 = 重开它，即循环）。
                 * 换成单文件 av_seek_frame 的做法是因为现在有播放列表了 —— 而
                 * loopOffsetUs 的累加语义不变（PTS 必须跨文件连续）。 */
                if (!NextFile()) Sleep(20);
                continue;
            }
            break;
        }
        long long ptsUs = 0;
        if (p->pts != AV_NOPTS_VALUE) {
            AVStream *st = fmt->streams[p->stream_index];
            ptsUs = av_rescale_q(p->pts, st->time_base, { 1, FG_US_PER_SEC }) - baseUs + loopOffsetUs;
        }
        long long dtsUs = ptsUs;
        if (p->dts != AV_NOPTS_VALUE) {
            AVStream *st = fmt->streams[p->stream_index];
            dtsUs = av_rescale_q(p->dts, st->time_base, { 1, FG_US_PER_SEC }) - baseUs + loopOffsetUs;
        }
        const bool isVideo = (p->stream_index == vIdx && vIdx >= 0);
        const bool isAudio = (p->stream_index == aIdx && aIdx >= 0);
        /* 【同步修复 B】音频包【不再】按音频主时钟节流 —— 主时钟一旦因欠载而落后，
         * 音频包被卡住 → 音频环更填不满 → 更多欠载 → 主时钟更落后，形成"越缺越等"
         * 的正反馈（转码占 CPU 时尤其明显）。音频包改为【一律走墙钟节流】（见下面
         * 的 else 分支）：墙钟是实时的，音频环既不会饿死也不会被塞爆。
         *
         * 【绝不能改成"等环腾出空位"】关麦期间没有任何消费者取音频，环永远是满的，
         * 死等会把整条解码线程（视频也在这条线程上解码）卡死 → 画面不动（实测回归）。 */
        if ((isVideo || isAudio) && dtsUs > 0 && aIdx >= 0) {
            const bool active = m_micActive.load(std::memory_order_relaxed) &&
                (GetTickCount64() - m_lastAudioDeliveredMs.load(std::memory_order_relaxed)) < FG_MIC_FRESH_MS;
            if (active != m_wasActive) {           /* 模式切换：节流基准重建 */
                m_wasActive = active;
                /* 【关麦切换点】切到墙钟时【不能】简单重锚到"下一个解码包"：
                 * 解码位置领先画面约一个环深度（实测 ~480ms），拿它当墙钟起点等于
                 * 让时间凭空前进 480ms —— 缓冲里那些已解码但还没送出的帧会整体落
                 * 到新时钟后面，被判成落后帧丢掉；直通（264/265）丢一帧就断参考链，
                 * 必须一路丢到下一个 IDR → 黑屏数秒。MJPEG 每帧独立解码所以看不出
                 * 来，直通下必现。
                 * 锚到【最后送出那一帧 + 1】：墙钟从画面当前位置继续走，缓冲里的
                 * 帧依然有效，切换前后画面连续。 */
                const long long lpSw = m_lastPopDtsUs.load(std::memory_order_relaxed);
                if (!active && lpSw > 0) {
                    m_paceLastUs = lpSw + 1;
                    m_paceAnchor = clock::now() - std::chrono::microseconds(lpSw + 1);
                } else {
                    m_paceLastUs = -1;             /* 开麦 / 无视频基准：照旧重锚 */
                }
            }
            /* 【只有视频】按音频主时钟节流；音频包走 else 的墙钟节流（修复 B）。 */
            if (active && isVideo) {
                /* 音频为主时钟：等内容位置追上【音频已播 + LEAD】。
                 * 附加下限：视频缓冲见底就不再等 —— 音频侧一旦不推进（没真正
                 * 出数据/交付慢），死等会把解码线程卡死、无帧可送 → 黑屏。 */
                while (!quit &&
                       ptsUs > m_audioPlayedUs.load(std::memory_order_relaxed) + FG_PACE_LEAD_US &&
                       (GetTickCount64() - m_lastAudioDeliveredMs.load(std::memory_order_relaxed)) < FG_MIC_FRESH_MS &&
                       m_qVideo.Size() >= FG_MIN_VIDEO_BUFFER)
                    Sleep(FG_PACE_SLEEP_MS);
            } else {
                /* 墙钟节流（允许提前 LEAD 解码）。DTS 单调，仅首帧/seek 重建
                 * 锚点；乱序回退一律钳位到高水位，绝不重锚。 */
                long long paceUs = dtsUs;
                if (m_paceLastUs >= 0 && paceUs < m_paceLastUs)
                    paceUs = m_paceLastUs;                 /* B 帧回退：钳位 */
                else if (m_paceLastUs < 0)                 /* 首帧 / seek 后首包 */
                    m_paceAnchor = clock::now() - std::chrono::microseconds(paceUs);
                m_paceLastUs = paceUs;
                const auto due = m_paceAnchor + std::chrono::microseconds(paceUs - FG_PACE_LEAD_US);
                const auto now = clock::now();
                if (now < due) std::this_thread::sleep_until(due);
            }
        }
        if (isVideo)                                  MakeVideoSample(p, ptsUs, dtsUs);
        else if (isAudio)                             MakeAudioSample(p, ptsUs);
        av_packet_unref(p);           /* 复用成员包：解引用即可，不释放（见 DecodeLoop 开头） */
    }
    m_qVideo.Clear(); m_qAudio.Clear();
}

/* 【开流对齐用】把音频环裁剪到内容位置 targetUs：丢掉早于它的整块，targetUs 落在
 * 中间那一块则按字节裁掉前段，余下的放进 m_audioPend（下一次 FillAudio 会先送出）。
 * 返回【第一个将被送出的字节】的内容位置；环被掏空（目标已越过环头）返回 -1。 */
long long CCompositeSource::TrimAudioTo(long long targetUs)
{
    const long long bytesPerSec =
        (long long)m_audioPara.iSamples * (long long)m_audioPara.iChannels * FG_BYTES_PER_SAMPLE;
    if (bytesPerSec <= 0) return -1;
    const size_t frameBytes = (size_t)m_audioPara.iChannels * FG_BYTES_PER_SAMPLE;
    if (frameBytes == 0) return -1;

    m_audioPend.clear(); m_audioPendPos = 0;
    m_audioTrimGapUs = 0;
    for (;;) {
        FgAudioBlock *b = m_qAudio.Pop(0);
        if (b == nullptr) return -1;                       /* 环空：等首块再锚 */
        const long long blkUs = (long long)b->data.size() * FG_US_PER_SEC / bytesPerSec;
        if (targetUs >= b->ptsUs + blkUs) { ReleaseAudioBlock(b); continue; }  /* 整块都早于目标 */

        /* 【时钟绝不前跳】目标还在这一块【之前】（画面位置领先音频内容起点，
         * 典型：视频起点 dts 带负偏移 / 音频流晚启）。旧行为返回 b->ptsUs =
         * 把主时钟直接跳到音频内容起点 —— 画面当前位置之后的视频帧从此全部
         * 落后于时钟，直通（264/265）只能一路丢到下一个 IDR（黑屏一个 GOP）。
         * 现在时钟锚在目标位置（= 画面正在显示的内容位置），缺口记入
         * m_audioTrimGapUs，由 FillAudio 的补静音按真实时间走到块头再送真实
         * 数据 —— 期间视频帧与时钟同步前进，不会被判落后。 */
        const long long headPts = b->ptsUs;
        const bool beforeBlock = (headPts > targetUs);

        size_t dropBytes = 0;
        if (!beforeBlock && targetUs > headPts) {
            dropBytes = (size_t)((targetUs - headPts) * bytesPerSec / FG_US_PER_SEC);
            dropBytes -= (dropBytes % frameBytes);          /* 对齐到采样边界 */
        }
        if (dropBytes >= b->data.size()) { ReleaseAudioBlock(b); return -1; }
        m_audioPend.insert(m_audioPend.end(), b->data.begin() + dropBytes, b->data.end());
        m_audioPendPos = 0;
        ReleaseAudioBlock(b);
        if (beforeBlock) {
            long long gap = headPts - targetUs;
            if (gap > FG_AUDIO_MAX_SILENCE_US) gap = FG_AUDIO_MAX_SILENCE_US;
            m_audioTrimGapUs = gap;
            return targetUs;
        }
        const long long pos = headPts + (long long)dropBytes * FG_US_PER_SEC / bytesPerSec;
        return pos;
    }
}

int CCompositeSource::FillVideo(BYTE *pBuffer, int &iBufferLen, FgVideoHeader &h)
{
    /* 【线程安全 / 锁粒度】提供方线程（UVC 推流）入口，与 CloseFile/OpenFile
     * （解码线程在文件末尾调用）互斥：m_vidMx 保护 m_outEncFmt / m_outEncKeyLeft /
     * m_needKey / m_outVideo 这些【状态】。
     * 【锁只护状态，不护大拷贝与编码】取到帧与出口参数后立刻 unlock()，再去做整帧
     * memcpy 或 H.264/H.265 编码（可耗时数毫秒）—— 否则解码线程在文件末尾调
     * CloseFile/NextFile 时会被这条拷贝/编码挡在外面（表现为切文件时一顿）。
     * 编码器另有 m_encMx（见下面编码段）：CloseFile 的 m_outEnc.Reset() 与编码互斥；
     * 两把锁【从不同时持有】，不存在死锁。 */
    std::unique_lock<std::mutex> vlock(m_vidMx);

    /* 时间戳以音频为准：内容位置已落后音频已播位置的帧直接丢弃（晚开的
     * 消费者、瞬时卡顿都不让画面拖着声音走）。 */
    const long long audioUs = m_audioPlayedUs.load(std::memory_order_relaxed);
    /* ---- 目标输出格式 ----
     * 单格式 = 配置的输出格式；双格式 = 主机 COMMIT 选中的那一路。
     * ResolveTargetFmt 顺带把结果写给解码线程 —— 它据此决定后续的包"直通还是解码"。
     * 【提前取值】空队列插帧分支要用它校验缓存格式（换路后旧字节不可用）。 */
    const int tgt = ResolveTargetFmt();
    /* 【不启用首播闭环 hold】QVDevice 那份在取帧前发现"画面领先音钟"就压住画面
     * 等音钟追上，用于收敛接入窗口造成的固定偏差。但本复合设备（USB/IP UVC）的
     * 音频主时钟会被 FillAudio 的 audio-resume 周期性重锚，音钟-画面在 ±900ms
     * 间振荡，画面经常"名义领先"而实际并未超音钟内容；此 hold 会把本该送出的帧
     * 反复压回队列（日志 hold=5~32/5s、视频环堆到 8~11），主机侧表现为播放卡顿。
     * 这里不启用：帧按音频主时钟 + 500ms stale 追赶 + 插帧补齐即可连续流动。 */
    FgVideoFrame *f = m_qVideo.Pop(0);
    /* 落后音频太多要丢帧追赶，但直通（压缩帧）绝不能"随便丢一帧" —— P/B 帧依赖
     * 前面的参考帧，吞掉中间一帧参考链就断，主机侧表现为花屏而不是卡顿。
     * 直通的规则：一旦决定丢，就必须一路丢到【下一个关键帧】再恢复送帧，让主机
     * 从 IRAP 重新起链（对应旧架构 audioSkip → 强制 IDR 的处理）。
     * 解码输出的每一帧都是完整画面，可以随意丢旧保新。 */
    /* 【单调画面游标】= 最近送出帧的内容位置（送出时推进）。stale 判定必须用
     * 它而不是"这一帧自己的 dts"：mkv 等容器的包没有 dts，代码以呈现序 pts
     * 充当，B 帧使它在帧间乱序回退（实测 100ms+ > 80ms 阈值）——按帧判定会因
     * 回退误武装"等关键帧"，黑屏一个 GOP 且跳变后画面恒定领先音频（永久不同步）。 */
    const long long vCur = m_vCursorUs;
    /* 【聚合诊断】逐帧 [vdrop]/[vhold]/[vstarve] 已移除（会刷爆日志），改为
     * 5 秒汇总一条，只在实际发生时打印。
     * 【如实区分两种"环空"】插帧补齐 = 产帧不足，用上一帧重复顶上（流不断，画面
     * 内容帧率略低）；真无帧可送 = 连插帧缓存都没有（真断帧）。额外打印
     * "音钟-画面"与"视频环"长度，便于定位"丢帧=0 但持续饿帧"这类游标记死。 */
    {
        const ULONGLONG nowT = GetTickCount64();
        if (m_vLogWinMs == 0) m_vLogWinMs = nowT;
        if (nowT - m_vLogWinMs >= 5000) {
            if (m_vDropCnt || m_vHoldCnt || m_vStarveCnt || m_vRepeatCnt)
                SrcLog("[v-dbg] 5s: 丢帧=%d hold=%d 无帧可送=%d 插帧补齐=%d ｜ 音钟-画面=%lldms 视频环=%d\n",
                       m_vDropCnt, m_vHoldCnt, m_vStarveCnt, m_vRepeatCnt,
                       (audioUs - vCur) / 1000, (int)m_qVideo.Size());
            m_vDropCnt = 0; m_vHoldCnt = 0; m_vStarveCnt = 0; m_vRepeatCnt = 0;
            m_vLogWinMs = nowT;
        }
    }
    while (f != nullptr) {
        /* 彩条帧（自带最终格式）直接送出，不参与下面"直通丢帧到关键帧"的逻辑：
         * 它是每帧现场生成的，丢弃反而会断 H.264/H.265 的参考链（P 帧依赖前帧）。 */
        if (f->outFmt >= 0) break;
        /* 丢帧规则按【这一帧自己是什么】判，而不是全局的 passthrough —— 双格式下
         * 主机换路会让环里同时存在压缩直通帧与解码帧：
         *   H.264 / H.265 直通：P/B 依赖前帧，丢一帧就断参考链 → 必须丢到下一个
         *   关键帧再恢复送帧（对应旧架构 audioSkip → 强制 IDR）；
         *   解码帧（YUY2）：每帧完整画面，丢旧保新即可。 */
        const bool fRef = (f->srcFmt == FgVF_H264 || f->srcFmt == FgVF_H265);
        if (!fRef) {
            /* 【真落后才丢，阈值 500ms 与直通武装（REARM）同口径】旧的 80ms
             * （FG_VIDEO_STALE_US）会把稳态的管道深度残差（实测 36~120ms）误判成
             * 落后 → 每拍唯一新帧被丢 → 队列恒空 → 画面卡死（日志表现为丢帧=0、
             * 饿帧=120：旧代码不计数也不推进游标）。超过 500ms 才是真落后。
             * 【丢帧追赶必须推进游标】游标只在【真正送出】时推进的话，一旦落后
             * 超阈值，之后每帧都被判 stale 丢掉 → 游标冻结 → 永久卡在旧帧。
             * 推到"时钟 - 500ms + 80ms"留一帧周期余量，下一拍起恢复正常流动，
             * 画面一次跳变完成追赶（与 QVDevice 复合设备同一修法）。 */
            if (!(m_vCursorUs + FG_VIDEO_REARM_US < audioUs)) break;   /* 画面整体落后音频 */
            if (f->dtsUs > m_vCursorUs) m_vCursorUs = f->dtsUs;
            if (m_vCursorUs < audioUs - FG_VIDEO_REARM_US + FG_VIDEO_STALE_US)
                m_vCursorUs = audioUs - FG_VIDEO_REARM_US + FG_VIDEO_STALE_US;
            ++m_vDropCnt;
            ReleaseVideoFrame(f);
            f = m_qVideo.Pop(0);
            continue;
        }
        /* 只在"时钟已与画面对齐"（接入完成）后才做落后判定：接入期间主时钟尚未
         * 锚定到画面时间线（文件视频起点可为负/早于音频内容起点），此时
         * "画面落后时钟"不成立——若据此武装，会把画面起点整段丢到下一个
         * 关键帧（黑屏一个 GOP），且接入帧数永远凑不齐、3 秒兜底把时钟跳到
         * 音频头 → 永久黑屏（实测回归）。 */
        /* 【武装阈值】瞬时抖动（<FG_VIDEO_REARM_US）不武装"等关键帧"：直通参考链
         * 完好，继续送帧即可快进追上；武装的代价是丢到下一个 IDR —— 长 GOP 文件
         * （实测 8.5s）一次 80ms 抖动就黑屏一个 GOP。 */
        const long long vBehind = audioUs - vCur;
        if (vBehind > FG_VIDEO_REARM_US && m_audioJoinDone) m_needKey = true;
        if (m_needKey && !f->bKey) {
            ++m_vDropCnt;
            ReleaseVideoFrame(f); f = m_qVideo.Pop(0); continue;
        }
        /* 【跳变不越头】等关键帧状态下拿到的关键帧若已领先主时钟，送出会让画面
         * 恒定领先音频（领先量 = 跳变时刻关键帧与时钟的距离，实测 0.67s 永久
         * 不同步）。放回队头返回无帧（渲染器维持上一画面），等时钟追到再送。 */
        /* 时钟未锚定（pending）时绝不 hold：时钟不推进，pts>audioUs 永远成立，
         * 会死锁在这里（实测循环边界 + 无音轨文件 → 黑屏到关播）。 */
        /* 【无麦克风 = 视频自己的节拍】与首播 hold 同一口径：mic 未在交付时没有
         * 人推主时钟，audioUs 冻结在锚点，pts>audioUs 永远成立，hold 会把首个
         * IDR 永久扣住（画面冻结）。此时立即交付，视频按自己的节拍走。 */
        const bool clkAlive = m_micActive.load(std::memory_order_relaxed) &&
            (GetTickCount64() - m_lastAudioDeliveredMs.load(std::memory_order_relaxed)) < FG_MIC_FRESH_MS;
        if (m_needKey && clkAlive && f->ptsUs > audioUs &&
            !m_audioAnchorPending.load(std::memory_order_relaxed)) {
            m_qVideo.PushFront(f);
            ++m_vHoldCnt;
            iBufferLen = 0;
            return 0;                       /* f 已放回队头，不释放 */
        }
        m_needKey = false;
        break;
    }
    if (f == nullptr) {
        /* 【产帧不足 → 插帧】环空时把最近一次送出的帧再送一遍，保证主机每个帧
         * 周期都拿到样本（USB/IP UVC 对连续多帧无数据的处理是未定义的：可能重置
         * 解码器/重新协商 → 黑屏一闪、画面重置）。视觉上就是这一帧重复显示，
         * 与渲染器维持上一画面等价，但流保持连续。
         * 【缓存格式必须与当前目标一致】换路后旧缓存是上一路的字节，用它补帧
         * 等于按新描述符解另一套格式 → 花屏。压缩帧（264/265）从不入缓存。 */
        {
            std::lock_guard<std::mutex> lk2(m_lastMx);
            if (m_lastSentOk && m_lastHdr.eFormat == tgt &&
                iBufferLen >= (int)m_lastSent.size()) {
                memcpy(pBuffer, m_lastSent.data(), m_lastSent.size());
                iBufferLen = (int)m_lastSent.size();
                h = m_lastHdr;
                h.iFlags = 0;                  /* 重复帧不算关键帧，避免误导主机 */
                ++m_vRepeatCnt;
                return 1;
            }
        }
        ++m_vStarveCnt;                        /* 插帧也失败：这一帧真的没数据 */
        iBufferLen = 0; return 0;
    }                                                       /* 渲染器维持上一画面 */

    /* 这一帧自己是什么格式：彩条帧 = outFmt（已是最终格式）；普通帧 = srcFmt
     * （压缩直通包 = H.264/H.265；解码帧 = YUY2）。 */
    const int ff = (f->outFmt >= 0) ? f->outFmt
                 : ((f->srcFmt >= 0) ? f->srcFmt : FgVF_YUY2);

    if (ff == tgt) {
        /* 直送：格式已经对上 —— 压缩直通包、目标正好就是 YUY2 的解码帧、彩条帧
         * 都走这里（不重新编码，直通的意义就在这）。
         * 状态取进快照 base 后【放锁】再做整帧拷贝。 */
        const ULONG n2 = (ULONG)f->len;          /* 用 len，不是 data.size()（见 FgVideoFrame） */
        const FgVideoHeader base = m_outVideo;
        vlock.unlock();
        if (iBufferLen < (int)n2) { ReleaseVideoFrame(f); iBufferLen = 0; return 0; }
        memcpy(pBuffer, f->data.data(), n2);
        iBufferLen = (int)n2;
        h = base;
        h.eFormat   = ff;
        h.iBitCount = (ff == FgVF_YUY2) ? 16 : 0;
        h.iFlags    = f->bKey ? FG_FRAME_FLAG_KEY : 0;
        h.iWidth    = f->w ? f->w : base.iWidth;
        h.iHeight   = f->h ? f->h : base.iHeight;
        m_lastPopPtsUs.store(f->ptsUs, std::memory_order_relaxed);
        m_lastPopDtsUs.store(f->dtsUs, std::memory_order_relaxed);
        if (m_vCursorInit) { if (f->dtsUs > m_vCursorUs) m_vCursorUs = f->dtsUs; }
        else { m_vCursorUs = f->dtsUs; m_vCursorInit = true; }   /* 会话首帧：游标初始化到文件时间线 */
        m_vJoinFrames.fetch_add(1, std::memory_order_relaxed);   /* 接入窗口帧数（见门控） */
        m_lastVideoDeliveredMs.store(GetTickCount64(), std::memory_order_relaxed);
        /* 【插帧缓存】只留每帧独立的格式（YUY2/MJPEG）：环空时按新送出的字节补帧。
         * 判据必须是实际送出的格式 ff，绝不能是 srcFmt —— 直送的压缩直通包
         * （H.264/H.265）不入缓存，重复送同一 AU 会打乱主机参考链/时间戳。 */
        if (ff != FgVF_H264 && ff != FgVF_H265) {
            std::lock_guard<std::mutex> lk2(m_lastMx);
            m_lastSent.assign(pBuffer, pBuffer + n2);
            m_lastHdr    = h;
            m_lastSentOk = true;
        }
        ReleaseVideoFrame(f);
        return 1;
    }

    if (ff == FgVF_YUY2) {
        /* 解码帧编成目标格式（MJPEG / H.264 / H.265），与 FilterGraph 的
         * "源 → 编码滤镜 → 渲染器"等价。
         * 编码失败返回 0（渲染器维持上一画面）—— 绝不能把 YUY2 当压缩帧送出去
         * （主机按压缩描述符解析原始像素只会花屏）。 */
        const FgVideoHeader base = m_outVideo;                 /* 快照：放锁后用 */
        const int fps = (base.iFps > 0) ? base.iFps : 30;
        if (tgt != m_outEncFmt) {              /* 首次 / 主机换路：立刻出关键帧 */
            m_outEncFmt     = tgt;
            m_outEncKeyLeft = 0;
        }
        const bool wantKey = (m_outEncKeyLeft <= 0);
        if (++m_outEncKeyLeft > fps) m_outEncKeyLeft = 0;   /* 平时每秒一个 */
        const int quality = m_jpegQuality.load(std::memory_order_relaxed);

        /* 状态取完：放 m_vidMx（解码线程的 CloseFile/NextFile 不必再等编码完成），
         * 编码期间用 m_encMx 与 CloseFile 里的 m_outEnc.Reset() 串行化。 */
        vlock.unlock();

        int    encFmt = tgt;
        bool   encKey = false;
        size_t encLen = 0;
        {
            std::lock_guard<std::mutex> elock(m_encMx);
            m_outEnc.SetOutput(base.iWidth, base.iHeight, fps, tgt, quality);
            /* 【直接编进 pBuffer】不再经局部 vector 中转（原来"编进 vector → 再 memcpy
             * 到 pBuffer"）。MJPEG 由 MjpegEncoder 直接写进 pBuffer；H.264/H.265 组装完
             * 拷一次（组装必须在库内缓冲里做）。pBuffer 装不下时返回 false，
             * 由这里维持上一画面。 */
            if (!m_outEnc.EncodeTo(f->data.data(), f->len, wantKey,
                                   pBuffer, (size_t)iBufferLen, encLen, encFmt, encKey)) {
                ReleaseVideoFrame(f); iBufferLen = 0; return 0;
            }
        }
        iBufferLen = (int)encLen;
        h = base;
        h.eFormat   = encFmt;
        h.iBitCount = 0;                       /* 压缩格式位深一律 0 */
        h.iFlags    = encKey ? FG_FRAME_FLAG_KEY : 0;
        h.iWidth    = f->w ? f->w : base.iWidth;
        h.iHeight   = f->h ? f->h : base.iHeight;
        m_lastPopPtsUs.store(f->ptsUs, std::memory_order_relaxed);
        m_lastPopDtsUs.store(f->dtsUs, std::memory_order_relaxed);
        if (m_vCursorInit) { if (f->dtsUs > m_vCursorUs) m_vCursorUs = f->dtsUs; }
        else { m_vCursorUs = f->dtsUs; m_vCursorInit = true; }   /* 会话首帧：游标初始化到文件时间线 */
        m_vJoinFrames.fetch_add(1, std::memory_order_relaxed);   /* 接入窗口帧数（见门控） */
        m_lastVideoDeliveredMs.store(GetTickCount64(), std::memory_order_relaxed);
        /* 【插帧缓存】只缓存每帧独立的输出（YUY2/MJPEG）—— 重复送等价于这一帧
         * 多显示一次。H.264/H.265 输出不缓存：重复同一 AU 会让主机把同一帧解两次、
         * 时间戳重复，没有收益反而花屏。判据用实际输出格式 encFmt。 */
        if (encFmt == FgVF_YUY2 || encFmt == FgVF_MJPEG) {
            std::lock_guard<std::mutex> lk2(m_lastMx);
            m_lastSent.assign(pBuffer, pBuffer + encLen);
            m_lastHdr    = h;
            m_lastSentOk = true;
        }
        ReleaseVideoFrame(f);
        return 1;
    }

    /* 压缩包，但目标换成了另一路 —— 主机刚 COMMIT 换路时的过渡帧（解码线程还没按
     * 新目标产出）。丢掉，等新形态的帧；渲染器维持上一画面，不会花屏也不会黑屏。 */
    ReleaseVideoFrame(f);
    iBufferLen = 0;
    return 0;
}

int CCompositeSource::FillAudio(BYTE *pBuffer, int &iBufferLen)
{
    /* 【线程安全】提供方线程（虚拟麦驱动，每 1ms 一次）入口：与 CloseFile/OpenFile
     * （解码线程在文件末尾调用）互斥，保护 m_audioPend / m_audioPendPos —— 否则文件
     * 切下一个时 m_audioPend 被 clear()，本线程还拿着旧的 m_audioPendPos 去取数，会
     * 越界访问直接崩（实测"播到文件结束后台就死"）。 */
    std::lock_guard<std::mutex> alock(m_audMx);

    /* 开麦切换点（首次交付 / 中断后恢复）：清掉停播期间积压的旧音频块，
     * 已播位置对齐到当前解码位置 —— 音频从"当前位置"开始送，此后以麦克风
     * 为主时钟。不区分这两者会导致第二次播放死锁：播放器关闭期间解码按
     * 墙钟继续前进，恢复交付时主时钟（已播位置）还停在关闭时刻，差距永不
     * 闭合 → 解码永久等待 → 画面卡死、无声。 */
    const ULONGLONG nowMs = GetTickCount64();

    /* 【接入窗口：音频送静音】对齐旧架构 vcam_source.cpp 的 audioHold。
     * 主机开流后画面还在等第一个 IDR（并要重复推它 300ms 覆盖播放器接入窗口），
     * 这段时间画面根本没开始走 —— 音频若照常推进就会【永久领先这一段】，开播即
     * 不同步。旧架构在这里压住音频，等接入窗口过去才放行。
     * 注意：主时钟（=音频已播位置）也跟着不推进，视频侧才有"一起从 0 起步"的效果。 */
    {
        const ULONGLONG st = m_playStartMs.load(std::memory_order_relaxed);
        const bool overTime  = (st != 0) && ((nowMs - st) > FG_JOIN_HOLD_MAX_MS);
        /* 【等画面跑起来】视频侧送出帧数达标才放行 —— 放行时主时钟锚定到画面
         * 当前位置（resume 的 TrimAudioTo），时钟与画面同步起步，视频帧不会被
         * 判"落后"。旧条件（距上次视频交付 < 300ms）有两个坑：IDR hold 的
         * 300ms 停顿会提前放行（时钟领先画面起步 → 启动即武装丢帧、黑一个
         * GOP）；视频恢复交付后门又会重闭（把锚定后的时钟饿死 → 音画失步）。
         * 帧数条件天然覆盖 hold 停顿与启动抖动。 */
        const bool videoReady = (m_vJoinFrames.load(std::memory_order_relaxed) >= FG_JOIN_MIN_VIDEO_FRAMES);
        if (!m_audioJoinDone && !overTime && !videoReady) {
            iBufferLen = 0;
            return 0;                       /* UAC 补静音；主时钟不推进 */
        }
    }

    /* 【文件切换/会话重建不重开麦】循环/切播放列表（NextFile）、摄像头重开
     * （StopPlay→StartPlay）期间，解码线程正在重建，这不是"开麦"——绝不能走
     * 下面的开麦对齐：
     *   - 循环第二轮 vFresh=0 时走"清环+等首块锚定"，无音轨文件永远等不到锚定
     *     → 主时钟冻结 → vhold 死锁（实测）；
     *   - 会话重建中途读到半旧半新状态（dec 已清、lp/ap 还是上一轮几十秒）→
     *     TrimAudioTo 从旧环裁出旧内容送出，然后会话复位歌从头再锚 —— 开麦先响
     *     ~0.5s 错误位置的声音（实测音质异常主因）。 */
    const bool resumed =
        !m_fileSwitching.load(std::memory_order_relaxed) &&
        !m_sessionSwitching.load(std::memory_order_relaxed) &&
        (!m_micActive.exchange(true) ||
        (nowMs - m_lastAudioDeliveredMs.load(std::memory_order_relaxed)) > FG_MIC_RESUME_MS);
    if (resumed) {
        m_audioPend.clear(); m_audioPendPos = 0;

        /* 【开流对齐】不变式：主时钟必须等于【实际送出那一段音频的内容位置】。
         *
         * 旧写法把时钟锚到"视频最后送出的帧" lp，却把音频环整个清空 —— 于是实际
         * 开始送出的音频是【解码头】（领先 lp 一个视频环深度，实测 481ms）。时钟
         * 因此比真实音频内容落后整整这个超前量，视频又跟着时钟走 → 永久固定偏移
         * （实测 -443ms）。而这个超前量取决于"先开摄像头还是先开麦、间隔多久"，
         * 正是"第一次播放同步、重新打开就不同步"的来源。
         *
         * 现在分两种情形，都保证"时钟 == 实际送出的音频内容位置"：
         *  1) 摄像头正在取帧（视频位置新鲜）→ 把音频环【裁剪】到 lp：丢掉早于 lp
         *     的整块，lp 所在那一块按字节裁掉前段，余下的放进 m_audioPend 先送。
         *     音频于是"从画面此刻的位置"开始送，与画面天然对齐。
         *  2) 摄像头没在取帧（先开麦 / 都刚开）→ 环里没有可对齐的基准，整环清空，
         *     音频从解码头开始送；此时无法预知第一个块的时间戳，置"待锚定"标志，
         *     真正送出第一个块时再用它的真实 pts 锚定（见下面的取块循环）。 */
        const long long lp  = m_lastPopDtsUs.load(std::memory_order_relaxed);
        const long long dec = m_lastDecodedAudioUs.load(std::memory_order_relaxed);
        const long long ap  = m_audioPlayedUs.load(std::memory_order_relaxed);
        /* 【画面位置新鲜即可用，不看 lp 的正负】lp 是"最后送出的视频帧"的内容
         * 位置，文件起点带偏移（baseUs）/ B 帧使它为负是合法的。旧条件 lp > 0
         * 会把这类文件的开麦对齐整个打进"清环 + 等首块锚定"兜底：时钟被锚到
         * 音频首块的内容位置（领先画面起点几百毫秒），画面起点之后的帧从此
         * 全部被判落后帧 —— 直通（264/265）一路丢到下一个 IDR，黑屏一个 GOP。
         * 改按"视频在 FRESH 窗口内交付过"判定（vd 在 StartPlay 复位为 0，
         * 非 0 即本会话至少交付过一帧），负 lp 交给 TrimAudioTo 用补静音对齐。 */
        const ULONGLONG vdNow = m_lastVideoDeliveredMs.load(std::memory_order_relaxed);
        const bool vFresh = vdNow != 0 && (nowMs - vdNow) < FG_MIC_FRESH_MS;

        long long anchor = -1;
        if (vFresh) {
            anchor = TrimAudioTo(lp);              /* -1 = 环被掏空，等首块再锚；
                                                      画面位置在环头之前时带回静音缺口 */
        } else {
            m_qAudio.Clear();
        }
        if (anchor >= 0) {
            m_audioAnchorPending.store(false, std::memory_order_relaxed);
            m_audioPlayedUs.store(anchor, std::memory_order_relaxed);
            /* TrimAudioTo 的返回值 = 时钟锚点；若画面位置还在音频环头之前，
             * 它会带回补静音缺口（m_audioTrimGapUs > 0）—— 时钟从画面位置按
             * 真实时间走到音频内容起点，期间送静音，视频帧与时钟同步前进。 */
            m_audioSilenceUs.store(m_audioTrimGapUs, std::memory_order_relaxed);
            m_audioTrimGapUs = 0;
        } else if (vFresh) {
            /* 环里没有"画面当前位置"对应的音频（音频流起点晚于视频 / 解码刚起步）：
             * 时钟【停在 lp 不动】，这段用静音顶掉（下面 FillAudio 会直接返回 0，
             * 由 UAC 补静音），等时钟自己追上音频内容位置再送真实数据。
             * 绝不把时钟跳到环头块的时间戳 —— 那比 lp 领先约一个解码超前量，
             * 会把缓冲里的视频帧整体判成落后帧丢掉（直通 → 黑屏数秒）。 */
            m_audioAnchorPending.store(false, std::memory_order_relaxed);
            m_audioPlayedUs.store(lp, std::memory_order_relaxed);
            long long gap = dec - lp;
            if (gap < 0) gap = 0;
            if (gap > FG_AUDIO_MAX_SILENCE_US) gap = FG_AUDIO_MAX_SILENCE_US;
            m_audioSilenceUs.store(gap, std::memory_order_relaxed);
            anchor = lp;                           /* 仅用于日志 */
        } else {
            /* 摄像头没在取帧：没有可保护的视频，照旧清空并从解码头开始送 */
            m_audioAnchorPending.store(true, std::memory_order_relaxed);
            m_audioAnchorPendingMs.store(GetTickCount64(), std::memory_order_relaxed);
            m_audioSilenceUs.store(0, std::memory_order_relaxed);
            anchor = dec;                          /* 仅用于日志 */
        }
        SrcLog("[audio-resume] anchor=%lld lp=%lld dec=%lld ap=%lld vFresh=%d pending=%d\n",
               anchor, lp, dec, ap, (int)vFresh,
               (int)m_audioAnchorPending.load(std::memory_order_relaxed));
        /* 对齐完成（时钟已锚定 / 待首块锚定）：本会话接入窗口到此为止。
         * 之后 FillAudio 正常取数 —— 补静音缺口按真实时间走完、音频内容从画面
         * 当前位置接上。门若可重闭（vd 恢复刷新），锚定后的取数会被重新压住，
         * 主时钟停在锚点而画面继续前进 → 音画失步 + 音频内容被二次 resume
         * 整段跳过（实测回归，见 m_audioJoinDone 的说明）。 */
        m_audioJoinDone = true;
    }
    m_lastAudioDeliveredMs.store(nowMs, std::memory_order_relaxed);
    const long long bytesPerSec =
        (long long)m_audioPara.iSamples * (long long)m_audioPara.iChannels * FG_BYTES_PER_SAMPLE;

    /* 【补静音对齐】见上面 [audio-resume] 的说明：>0 期间本窗口【不送数据】——
     * UacSink::ProviderFn 会把缺口补成静音 —— 主时钟照常按窗口推进，等它自己追上
     * 音频内容位置后再送真实数据。这样缓冲里已解码未送出的视频帧一帧都不会被判成
     * 落后帧丢掉（直通下不会黑屏），代价只是一次性静音。 */
    if (bytesPerSec > 0) {
        const long long silUs = m_audioSilenceUs.load(std::memory_order_relaxed);
        if (silUs > 0) {
            /* 窗口为 0（异常/未请求）时兜底按 1ms 推进，保证静音计数一定会走完，
             * 不会永远卡在补静音状态。 */
            long long winUs =
                (long long)(iBufferLen > 0 ? iBufferLen : 0) * FG_US_PER_SEC / bytesPerSec;
            if (winUs <= 0) winUs = 1000;
            m_audioSilenceUs.store((silUs > winUs) ? (silUs - winUs) : 0,
                                   std::memory_order_relaxed);
            m_audioPlayedUs.fetch_add(winUs, std::memory_order_relaxed);
            iBufferLen = 0;
            return 0;
        }
    }
    /* 取数窗口（1ms）远小于解码块（AAC 一帧≈23ms）：一次 Pop 出的块在本窗
     * 装不下的部分缓存到 m_audioPend，下次续取——之前直接 delete 整块，
     * 每窗丢 ~95% 数据，声音碎裂。 */
    size_t have = (m_audioPend.size() > m_audioPendPos)
                ? (m_audioPend.size() - m_audioPendPos) : 0;
    while (have < (size_t)iBufferLen) {
        FgAudioBlock *b = m_qAudio.Pop(0);
        if (b == nullptr) break;
        /* 开麦时环被掏空（摄像头没在取帧、或视频位置已不可用）：用真正送出的
         * 第一个块的真实时间戳锚定主时钟 —— 时钟必须反映实际送出的内容位置。 */
        if (m_audioAnchorPending.exchange(false, std::memory_order_relaxed)) {
            m_audioPlayedUs.store(b->ptsUs, std::memory_order_relaxed);
            m_audioAnchorPendingMs.store(0, std::memory_order_relaxed);
            SrcLog("[audio-anchor] first block pts=%lld\n", b->ptsUs);
        }
        m_audioPend.insert(m_audioPend.end(), b->data.begin(), b->data.end());
        ReleaseAudioBlock(b);
        have = m_audioPend.size() - m_audioPendPos;
    }
    const size_t want = (size_t)(iBufferLen > 0 ? iBufferLen : 0);
    const size_t take = (std::min)(have, want);
    if (take > 0) {
        memcpy(pBuffer, m_audioPend.data() + m_audioPendPos, take);
        m_audioPendPos += take;
        if (m_audioPendPos == m_audioPend.size()) { m_audioPend.clear(); m_audioPendPos = 0; }
    }
    iBufferLen = (int)take;

    /* 【临时诊断】供数不足统计：take<want = 本窗拿不满，UAC 补静音（听感断续）。
     * 5 秒汇总一条，只在实际出现欠数时打印。 */
    {
        const ULONGLONG dbgNow = GetTickCount64();
        if (m_audDbgWinMs == 0) m_audDbgWinMs = dbgNow;
        if (take < want) {
            ++m_audDbgShort;
            if (take == 0) ++m_audDbgZero;
            m_audDbgGapUs += (long long)(want - take) * FG_US_PER_SEC /
                             (bytesPerSec > 0 ? bytesPerSec : 1);
        }
        if (dbgNow - m_audDbgWinMs >= 5000) {
            if (m_audDbgShort > 0)
                SrcLog("[aud-dbg] 5s: 欠数窗=%d 全空窗=%d 累计缺口=%lldms（正常应为 0）\n",
                       m_audDbgShort, m_audDbgZero, m_audDbgGapUs / 1000);
            m_audDbgShort = 0; m_audDbgZero = 0; m_audDbgGapUs = 0;
            m_audDbgWinMs = dbgNow;
        }
    }

    /* 【同步修复 A】主时钟必须按【请求的整个窗口】推进，而不是只按实际交付量。
     *
     * 原写法只按 take 推进；而 UacSink::ProviderFn 会把缺口补成静音 —— 主机收到
     * 的字节数并不欠，但“内容时钟”永久少了这一段，且没有任何追赶机制。视频那侧
     * 走的是墙钟（UvcSink::Loop 按 1/fps 自校正），于是音频内容相对视频越来越
     * 落后：实测约 15ms/秒，60 秒后接近 1 秒（表现为声音逐渐滞后）。
     *
     * 现在把补掉的静音当作“已播出的内容”计入时钟：宁可偶发短促静音，也不让误差
     * 累积。 */
    const size_t credited = (take < want) ? want : take;      /* take==want 时等价 */
    /* 还没锚定（开麦瞬间环空、一个块都没送到）时不要推进时钟：此时推的是上一个
     * 播放会话留下的旧值，等首块到达后会被真实时间戳覆盖，只会让画面白等一下。
     * 【兜底】等首块超过 FG_ANCHOR_WAIT_MS 仍无音频块（文件无音轨/解码失败）就
     * 放弃等待按静音推进 —— 否则主时钟永久冻结，vhold/落后判定全部卡死。 */
    if (m_audioAnchorPending.load(std::memory_order_relaxed)) {
        const ULONGLONG pendT0 = m_audioAnchorPendingMs.load(std::memory_order_relaxed);
        if (pendT0 != 0 && GetTickCount64() - pendT0 > FG_ANCHOR_WAIT_MS)
            m_audioAnchorPending.store(false, std::memory_order_relaxed);
    }
    if (!m_audioAnchorPending.load(std::memory_order_relaxed)) {
        m_audioPlayedUs.fetch_add((long long)credited * FG_US_PER_SEC / bytesPerSec,
                                  std::memory_order_relaxed);
    }
    return (take > 0) ? 1 : 0;
}

int CCompositeSource::CurPosMs()
{
    return (int)(m_lastPopPtsUs.load(std::memory_order_relaxed) / 1000);
}

void CCompositeSource::SeekMs(int iMs)
{
    if (fmt == nullptr || vIdx < 0) return;
    AVStream *vs = fmt->streams[vIdx];
    int64_t ts = av_rescale_q((int64_t)iMs * 1000 + baseUs, { 1, FG_US_PER_SEC }, vs->time_base);
    av_seek_frame(fmt, vIdx, ts, AVSEEK_FLAG_BACKWARD);
    m_qVideo.Clear(); m_qAudio.Clear();
    {
        std::lock_guard<std::mutex> lk(m_audMx);
        m_audioPend.clear(); m_audioPendPos = 0;
    }
    m_audioPlayedUs.store((long long)iMs * 1000, std::memory_order_relaxed); /* 主时钟随 seek */
    m_vCursorUs = (long long)iMs * 1000;                 /* 画面游标随 seek 重建 */
    m_vCursorInit = true;
    m_paceLastUs = -1;                                   /* 节流锚点随 seek 重建 */
    loopOffsetUs = 0;
}

int CCompositeSource::StartPlay(const wchar_t *strURL)
{
    StopPlay();
    if (strURL != nullptr && strURL[0] != L'\0') {
        m_strURL = strURL;
        /* 显式给了 URL = 单文件列表（覆盖之前的列表） */
        const std::string u8 = WideToUtf8(m_strURL);
        const char *one[1] = { u8.c_str() };
        SetPlaylist(one, 1);
    }
    /* 【没有 ini 持久化】移植来源这里会从 PluginConfig\VideoFileSource.ini 恢复
     * 上次选择，那是 FilterGraph 插件的属性机制；本库的文件路径由 composite_open()
     * / composite_set_playlist() 传入并记在 m_paths，不再读写任何 ini。
     * 注意：列表为空【不是】失败 —— 那就是彩条模式（未配视频文件的回退画面）。 */

    /* 【每次开播彻底复位播放态】主时钟 / 同步基准 / 节拍锚点若留着上一轮的值，
     * 重新开播时文件时间戳回到 0，而时钟还停在上一轮的几十秒 —— 视频帧会被整段
     * 判成"落后帧"丢掉等 IDR（直通 → 黑屏数秒），音频主时钟也对不上，表现为
     * 不同步。真实产品是"连上摄像头才开播、断开就关流关文件"，每次开播都必须
     * 是干净起点。 */
    m_audioPlayedUs.store(0, std::memory_order_relaxed);
    m_lastPopPtsUs.store(0, std::memory_order_relaxed);
    m_lastPopDtsUs.store(0, std::memory_order_relaxed);
    m_lastVideoDeliveredMs.store(0, std::memory_order_relaxed);
    m_playStartMs.store(GetTickCount64(), std::memory_order_relaxed);
    m_micActive.store(false, std::memory_order_relaxed);
    m_lastAudioDeliveredMs.store(0, std::memory_order_relaxed);
    m_lastDecodedAudioUs.store(0, std::memory_order_relaxed);
    m_audioSilenceUs.store(0, std::memory_order_relaxed);
    m_audioAnchorPending.store(false, std::memory_order_relaxed);
    m_audioAnchorPendingMs.store(0, std::memory_order_relaxed);
    m_fileSwitching.store(false, std::memory_order_relaxed);
    m_audioJoinDone = false;               /* 接入窗口随会话重来（见成员说明） */
    m_vCursorUs = 0;                       /* 画面游标随会话重来（首帧送达时初始化） */
    m_vCursorInit = false;
    m_vJoinFrames.store(0, std::memory_order_relaxed);   /* 接入窗口帧数随会话重来 */
    {   /* 【插帧缓存】整场重新开播时清掉，避免首帧到达前补出上一场的内容 */
        std::lock_guard<std::mutex> lk(m_lastMx);
        m_lastSentOk = false;
        m_lastSent.clear();
    }
    {   /* 【加锁】与虚拟麦线程 FillAudio / 推流线程 FillVideo 共享的裸状态 */
        std::lock_guard<std::mutex> lk(m_audMx);
        m_audioPend.clear(); m_audioPendPos = 0;
    }
    m_paceLastUs  = -1;                  /* 墙钟节流锚点重建 */
    m_wasActive   = false;
    {
        std::lock_guard<std::mutex> lk(m_vidMx);
        m_needKey     = false;
    }

    /* USB/IP 复合设备没有本地 UVC 回调可查询"主机选中哪一路"：m_reqFmt 保持 -1，
     * 由 UsePassthroughNow() 的"未确定先解码"分支兜底（宁可多解几帧也不丢 IDR）。 */

    /* 【有文件播文件、没文件出彩条】文件取自播放列表首项；列表空 = 彩条模式。
     * 配了文件但打不开时退回彩条（比黑屏好排查，也保证"挂上就有画面"）。 */
    {
        std::lock_guard<std::mutex> lk(m_pathMx);
        m_pathIdx = 0;
        if (!m_paths.empty() && !OpenFile(m_paths[0].c_str())) {
            m_paths.clear();
            m_pathCount.store(0, std::memory_order_relaxed);
        }
    }
    /* 彩条基准复位：时间戳从 0 起、编码器重开、帧号归零 */
    m_bar.Reset();
    m_barAnchor = std::chrono::steady_clock::now();
    m_barNext   = m_barAnchor;

    quit = false;
    thread = std::thread(&CCompositeSource::DecodeLoop, this);
    /* 【会话重建护栏解除】新会话已就绪（解码线程在跑），此后麦克风的开播边沿
     * 才允许走开麦对齐 —— 那时 lp/dec/环 都是本会话的干净状态。 */
    m_sessionSwitching.store(false, std::memory_order_relaxed);
    return 1;
}

/* 【只准备、不开播】记住要播的文件（OpenFile 已写进 m_strURL），但不打开文件、
 * 不起解码线程 —— 真正开播由"主机打开摄像头"驱动（见 CCompositeSink::Loop 里
 * 对 hostOpen 边沿的处理）。语义 = "打开摄像头才开始播放"。
 * 返回 1 表示已具备开播条件。 */
/* 双格式是否真的成立：设备层（vcam_camera.c）只为下面三种组合生成双路描述符
 * （desc->Format = 3 / 6 / 7），其余组合没有对应的描述符形态，落回单格式。 */
bool CCompositeSource::DualFormatSupported() const
{
    if (m_eFormat2 < 0 || m_eFormat2 == m_outVideo.eFormat) return false;
    return (m_outVideo.eFormat == FgVF_H264  && m_eFormat2 == FgVF_MJPEG)
        || (m_outVideo.eFormat == FgVF_MJPEG && m_eFormat2 == FgVF_H264)
        || (m_outVideo.eFormat == FgVF_H265  && m_eFormat2 == FgVF_MJPEG);
}

/* 当前这一包该不该直通（不解码）—— 解码线程调用。
 *   单格式：静态的 passthrough（打开文件时定好，行为与以前一致）；
 *   双格式：主机选中的那一路 == 源的编码才直通；否则必须解出 YUY2 供出口编码。
 * 源不是可直通的压缩格式（YUY2 / MJPEG）时一律解码。 */
bool CCompositeSource::UsePassthroughNow() const
{
    if (!IsDualFormat() || m_srcFmt < 0) return passthrough;
    const int req = m_reqFmt.load(std::memory_order_relaxed);
    /* 【目标还没确定时绝不直通】
     * req < 0 = 推流线程还没把主机选中的那一路写进来（解码线程通常比它更早开始
     * 读包，每次开播开头都会经历这个状态，只有几十毫秒）。旧写法在这里退回 idx1，
     * 而 idx1 往往正好等于源编码（H.264/H.265）→ 于是走直通：压缩包【原样透传，
     * 不进解码器】，开头那个 IDR 就这么被透传掉了。等目标确定为另一路（如 MJPEG）
     * 再切回解码时，解码器缺参考帧、一帧都吐不出来，必须干等到下一个 IDR —— 表现
     * 是开播后黑屏一个 GOP（实测 1k@30-2.mp4 的 GOP 7 秒 → 169 条 vstarve ≈ 5.6 秒）。
     * 先解码则无论后面切到哪一路都不会丢 IDR：直通是整包透传，不依赖解码器状态，
     * 随时可以切过去。代价只是开头几帧多解一次（几十毫秒）。
     * 【不影响同步】这一处只在上面那个几十毫秒的窗口里生效，决定的是"产出什么
     * 格式的帧"；帧的 dts/pts 不变，音频时钟、开麦对齐、兜底放行一行没碰，稳定
     * 播放阶段根本走不到这里。
     * 注：这也解释了为什么只有"挂载后第一次播放"会黑 —— m_reqFmt 在 StartPlay 里
     * 不重置，之后一直带着上一轮查到的正确值，只有第一次是"未确定"。 */
    if (req < 0) return false;                               /* 未确定 → 先解码 */
    return (req == m_srcFmt);
}

/* 当前目标输出格式 —— 推流线程调用（FillVideo / 彩条每帧）。
 *
 * 【不再每帧去设备层问"主机选了哪一路"】双格式的目标在开流那一刻就确定了
 * （见 StartPlay 里的"开流前置"，那里读一次并写进 m_reqFmt）。播放过程中它不
 * 会变：主机换路必然伴随关流再开流，下一次 StartPlay 会重新确定。
 * 旧写法在这里每帧调 HostSelectedFmt()（内部每 250ms 真去调一次设备层的
 * VCamCameraGetStreamCfg），那是一次同步调用，挂在推流线程的取帧路径上 ——
 * 单格式没有这个调用（直接返回固定值），双格式有，这正是两条路径唯一的差别。 */
int CCompositeSource::ResolveTargetFmt()
{
    int tgt = m_outVideo.eFormat;
    if (IsDualFormat()) {
        const int req = m_reqFmt.load(std::memory_order_relaxed);
        if (req >= 0) tgt = req;                      /* 用开流时定下的那一路 */
    }
    return tgt;
}

int CCompositeSource::PreparePlay()
{
    /* 有文件播文件、没文件出彩条 —— 两者都算"就绪"（与 Camera 库一致：
     * 未配视频文件不是错误，而是彩条源）。 */
    return 1;
}

/* 设置/替换播放列表（UTF-8）。空列表 = 彩条模式。
 * 运行期可调：当前文件播到 EOF 才按新列表继续（不打断正在播的文件），
 * 与 MediaPipeline::setPlaylist 同语义（原来的 camera 库源引擎也是这个行为）。 */
void CCompositeSource::SetPlaylist(const char *const *pathsUtf8, int count)
{
    std::lock_guard<std::mutex> lk(m_pathMx);
    m_paths.clear();
    for (int i = 0; i < count && pathsUtf8 != nullptr; ++i) {
        if (pathsUtf8[i] != nullptr && pathsUtf8[i][0] != '\0')
            m_paths.push_back(pathsUtf8[i]);
    }
    if (!m_paths.empty())
        m_pathIdx %= m_paths.size();      /* 下标取模保留：尽量接着当前进度走 */
    m_pathCount.store((int)m_paths.size(), std::memory_order_relaxed);
}

/* EOF：切列表里的下一个文件（只有一个文件时 = 重开同一个，即循环）。
 *
 * 【时间戳必须跨文件连续】主时钟（音频已播位置）一直在涨；若新文件的 PTS 从 0
 * 重新开始，FillVideo 的落后判定会把它的每一帧都当成"落后音频"一路丢掉 ——
 * 画面再也不动。所以按上一个文件的内容时长累加 loopOffsetUs（本库单文件循环
 * 一直是这么做的，这里只是把"同一个文件"换成"列表里的下一个"）。 */
bool CCompositeSource::NextFile()
{
    /* 【切换护栏】整个重建期间禁止 FillAudio 走"开麦对齐"（理由见下面 micWasActive 处）。 */
    m_fileSwitching.store(true, std::memory_order_relaxed);
    std::vector<std::string> paths;
    {
        std::lock_guard<std::mutex> lk(m_pathMx);
        paths = m_paths;
    }
    if (paths.empty()) {
        /* 列表被清空（运行期改成彩条）：关掉文件，交给 DecodeLoop 的彩条分支 */
        m_pathCount.store(0, std::memory_order_relaxed);
        CloseFile();
        m_fileSwitching.store(false, std::memory_order_relaxed);
        return false;
    }

    const long long prevDur    = fileDurationUs;   /* 刚播完这个文件的内容时长 */
    /* 【黑屏修复·时序】CloseFile() 会把 loopOffsetUs 清零。跨文件的 PTS 偏移必须
     * 【累计】（= 之前所有文件时长之和），否则每切一次都从"上一个文件时长"重算：
     * 主时钟一直涨，而新文件 PTS 只加了 1 个文件时长 → 每多切一轮就落后一个文件
     * 时长 → 超过 FG_VIDEO_STALE_US(80ms) 后 FillVideo 把每帧都判成"落后帧"丢掉
     * → 画面永远黑、声音照旧。先存下累计值、切完再恢复，避免被 CloseFile 清零吞掉。 */
    const long long prevOffset = loopOffsetUs;
    /* 【循环/切文件不是"重新开麦"】CloseFile 会把 m_micActive 清掉 —— 若不恢复，
     * 下一次 FillAudio 就误判为重新开播走开麦对齐：轻则重锚顿一下，重则（vFresh=0
     * 且文件无音频块）等首块锚定永远等不到 → 主时钟冻结 → vhold 死锁（实测循环
     * 第二轮必现）。麦克风会话跨文件连续，状态原样带回（m_lastAudioDeliveredMs
     * 由 FillAudio 每 1ms 刷新，不用带）。 */
    const bool micWasActive    = m_micActive.load(std::memory_order_relaxed);
    const long long lastDecUs  = m_lastDecodedAudioUs.load(std::memory_order_relaxed);
    CloseFile();
    m_micActive.store(micWasActive, std::memory_order_relaxed);
    m_lastDecodedAudioUs.store(lastDecUs, std::memory_order_relaxed);
    m_pathIdx = (m_pathIdx + 1) % paths.size();
    if (!OpenFile(paths[m_pathIdx].c_str())) {
        loopOffsetUs = prevOffset;        /* 打不开：偏移保持不变，下一轮重试不重复累加 */
        m_fileSwitching.store(false, std::memory_order_relaxed);
        return false;                     /* 调用方下一轮再试 */
    }
    loopOffsetUs = prevOffset + (prevDur > 0 ? prevDur : 0);
    /* 主时钟回锚到新时间线起点：重开文件期间时钟的推进对应的全是静音（环已清空，
     * 没有真实内容被回退掉），不回锚则时钟领先画面一个重开耗时，直通又要追。 */
    m_audioPlayedUs.store(loopOffsetUs, std::memory_order_relaxed);
    /* 换文件后解码器/节流锚点重建；直通下必须重新等关键帧。
     * 【加锁】m_needKey 与推流线程的 FillVideo 共享（m_audioPend 已由上面的
     * CloseFile 在锁内清空，这里不再重复清）。 */
    {
        std::lock_guard<std::mutex> lk(m_vidMx);
        m_needKey = true;
    }
    m_paceLastUs = -1;
    /* 画面游标随新文件时间线起点重建（loopOffset 已在上面累加） */
    m_vCursorUs = loopOffsetUs;
    m_vCursorInit = true;
    /* 环里混着旧文件的帧会让直通参考链断裂（新旧文件编码可能不同），清干净
     * （FgRing::Clear 自带锁，与提供方线程安全） */
    m_qVideo.Clear();
    m_qAudio.Clear();
    m_fileSwitching.store(false, std::memory_order_relaxed);
    return true;
}

/* 彩条模式：产一帧推进视频环（按真实墙钟节拍，见头文件里的说明）。
 * 时间戳按墙钟走：主时钟（无文件时由麦克风补静音按墙钟推进）不会把它判成落后帧。 */
bool CCompositeSource::TakeColorbarFrame()
{
    using clock = std::chrono::steady_clock;
    const int fps = (m_outVideo.iFps > 0) ? m_outVideo.iFps : 30;
    const auto period = std::chrono::microseconds(FG_US_PER_SEC / (fps > 0 ? fps : 30));

    /* 【按当前目标格式编】单格式 = 配置的输出格式；双格式 = 主机选中那一路
     * （ResolveTargetFmt）。彩条帧的格式必须与出口目标一致，否则会被出口判成
     * "形态不匹配"丢掉（见 FillVideo 末条分支）。 */
    const int tgt = ResolveTargetFmt();
    m_bar.SetOutput(m_outVideo.iWidth, m_outVideo.iHeight, fps, tgt);

    const auto now = clock::now();
    FgVideoFrame *f = AcquireVideoFrame();      /* 对象池复用（见 AcquireVideoFrame） */
    bool key = false;
    int  fmt = FgVF_YUY2;
    if (m_bar.Take(f->data, f->len, key, fmt)) {
        f->bKey   = key;
        f->outFmt = fmt;                  /* 已是最终输出格式，FillVideo 直接送 */
        f->w = m_outVideo.iWidth;
        f->h = m_outVideo.iHeight;
        f->dtsUs = f->ptsUs =
            std::chrono::duration_cast<std::chrono::microseconds>(now - m_barAnchor).count();
        /* 压缩彩条（H.264/H.265）不能丢帧：P/B 帧依赖前帧，吞掉一帧参考链就断。
         * PushWait 满时等空位（quit 置位即退出），与直通路径同一套做法。 */
        m_qVideo.PushWait(f, quit);
    } else {
        ReleaseVideoFrame(f);
    }

    /* 节拍到下一帧（按绝对时刻累计；落后就丢拍，不追赶） */
    m_barNext += period;
    const auto t = clock::now();
    if (t < m_barNext) std::this_thread::sleep_until(m_barNext);
    else               m_barNext = t;
    return true;
}

int CCompositeSource::StopPlay()
{
    /* 【会话重建护栏】从这一刻起 FillAudio 不得再做开麦对齐（理由见成员说明），
     * 只补静音，等 StartPlay 建好新会话后一次对齐到位。 */
    m_sessionSwitching.store(true, std::memory_order_relaxed);
    quit = true;
    if (thread.joinable()) thread.join();
    CloseFile();
    m_qVideo.Clear(); m_qAudio.Clear();
    return 1;
}

/* 【没有插件导出】原移植来源这里是 FgCreateInstance / FgGetPluginBaseInfo 两个
 * 插件工厂导出，属于 FilterGraph 的插件架构，本库不需要 —— 对外一律走下面这组
 * composite_* C 函数。 */

/* ==================== C 接口实现（见 SDK\Include\composite_source.h）==================== */

static void CompHeaderFromInternal(const FgVideoHeader& in, COMP_VIDEO_HEADER* out)
{
    if (out == nullptr) return;
    out->iWidth = in.iWidth; out->iHeight = in.iHeight; out->iBitCount = in.iBitCount;
    out->iFps = in.iFps; out->eFormat = in.eFormat; out->iFlags = in.iFlags;
}

static FgVideoHeader CompHeaderToInternal(const COMP_VIDEO_HEADER* in)
{
    FgVideoHeader h{};
    if (in != nullptr) {
        h.iWidth = in->iWidth; h.iHeight = in->iHeight; h.iBitCount = in->iBitCount;
        h.iFps = in->iFps; h.eFormat = in->eFormat; h.iFlags = in->iFlags;
    }
    return h;
}

composite_source_t* composite_open(const char* path)
{
    CCompositeSource* s = new CCompositeSource();
    /* path 为空 = 彩条模式（未配视频文件的回退画面）—— 不是失败，
     * 之后还可以用 composite_set_playlist 补上文件列表。 */
    if (path != nullptr && path[0] != '\0') {
        if (!s->OpenFile(path)) {
            delete s;
            return nullptr;
        }
        const char* one[1] = { path };
        s->SetPlaylist(one, 1);
    }
    return reinterpret_cast<composite_source_t*>(s);
}

void composite_close(composite_source_t* p)
{ delete reinterpret_cast<CCompositeSource*>(p); }

void composite_set_video_out(composite_source_t* p, int w, int h, int fps, int format)
{
    CCompositeSource* s = reinterpret_cast<CCompositeSource*>(p);
    if (s == nullptr) return;
    FgVideoHeader hd{};
    s->GetOutVideoHeader(hd);
    hd.iWidth = w; hd.iHeight = h; hd.iFps = fps; hd.eFormat = format;
    hd.iBitCount = (format == FgVF_YUY2) ? 16 : 0;
    s->SetOutVideoHeader(hd);
}

void composite_set_playlist(composite_source_t* p, const char* const* pathsUtf8, int count)
{
    CCompositeSource* s = reinterpret_cast<CCompositeSource*>(p);
    if (s != nullptr) s->SetPlaylist(pathsUtf8, count);
}

void composite_set_video_out2(composite_source_t* p, int format2)
{
    CCompositeSource* s = reinterpret_cast<CCompositeSource*>(p);
    if (s != nullptr) s->SetOutVideoFormat2(format2);
}

void composite_set_mjpeg_quality(composite_source_t* p, int quality)
{
    CCompositeSource* s = reinterpret_cast<CCompositeSource*>(p);
    if (s != nullptr) s->SetMjpegQuality(quality);
}

void composite_set_audio_out(composite_source_t* p, int rate, int channels)
{
    CCompositeSource* s = reinterpret_cast<CCompositeSource*>(p);
    if (s != nullptr) s->SetAudioPara(rate, channels > 0 ? channels : 2, 16);
}

void composite_get_video_out(composite_source_t* p, COMP_VIDEO_HEADER* h)
{
    CCompositeSource* s = reinterpret_cast<CCompositeSource*>(p);
    if (s == nullptr) return;
    FgVideoHeader hd{};
    s->GetOutVideoHeader(hd);
    CompHeaderFromInternal(hd, h);
}

int composite_start(composite_source_t* p)
{
    CCompositeSource* s = reinterpret_cast<CCompositeSource*>(p);
    if (s == nullptr) return 0;
    /* 【打开摄像头才开始播放】这里只准备（记住要播的文件、参数），不打开文件、
     * 不起解码线程 —— 真正开播由"主机打开摄像头"驱动：摄像头状态回调置
     * m_sink 的 hostOpen，推流线程按它的边沿调 StartPlay / StopPlay。
     * 这样播放器的生命周期与摄像头一致：打开就播、关掉就停。 */
    return s->PreparePlay();
}

/* ---- 开播 / 停播（USB/IP 复合设备的推流侧用，见 SDK 头的说明）----
 * 开播时机由 USB/IP 服务端收到的 UVC CONTROL / SET_INTERFACE 决定。
 * StartPlay 内部先 StopPlay 再重开，本身幂等；是否重复调用由调用方按开流
 * 边沿把关。 */
int composite_start_play(composite_source_t* p)
{
    CCompositeSource* s = reinterpret_cast<CCompositeSource*>(p);
    return (s != nullptr) ? s->StartPlay(nullptr) : 0;
}

void composite_stop_play(composite_source_t* p)
{
    CCompositeSource* s = reinterpret_cast<CCompositeSource*>(p);
    if (s != nullptr) s->StopPlay();
}

void composite_stop(composite_source_t* p)
{
    CCompositeSource* s = reinterpret_cast<CCompositeSource*>(p);
    if (s != nullptr) s->StopPlay();
}

void composite_pause(composite_source_t* p, int bPause)
{
    CCompositeSource* s = reinterpret_cast<CCompositeSource*>(p);
    if (s != nullptr) s->SetPaused(bPause != 0);
}

int composite_seek_ms(composite_source_t* p, int ms)
{
    CCompositeSource* s = reinterpret_cast<CCompositeSource*>(p);
    if (s == nullptr) return 0;
    s->SeekMs(ms);
    return 1;
}

int composite_duration_ms(const composite_source_t* p)
{
    const CCompositeSource* s = reinterpret_cast<const CCompositeSource*>(p);
    return (s != nullptr) ? s->DurationMs() : 0;
}

int composite_pos_ms(const composite_source_t* p)
{
    CCompositeSource* s = const_cast<CCompositeSource*>(reinterpret_cast<const CCompositeSource*>(p));
    return (s != nullptr) ? s->CurPosMs() : 0;
}

int composite_get_video(composite_source_t* p, uint8_t* buf, int cap, COMP_VIDEO_HEADER* hdr)
{
    CCompositeSource* s = reinterpret_cast<CCompositeSource*>(p);
    if (s == nullptr || buf == nullptr || cap <= 0) return 0;
    FgVideoHeader hd = CompHeaderToInternal(hdr);
    int len = cap;
    const int n = s->FillVideo(buf, len, hd);
    if (n > 0 && hdr != nullptr) CompHeaderFromInternal(hd, hdr);
    return (n > 0) ? len : 0;
}

int composite_get_audio(composite_source_t* p, uint8_t* buf, int bytes)
{
    CCompositeSource* s = reinterpret_cast<CCompositeSource*>(p);
    if (s == nullptr || buf == nullptr || bytes <= 0) return 0;
    int len = bytes;
    const int n = s->FillAudio(buf, len);
    return (n > 0) ? len : 0;
}
