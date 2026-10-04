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

std::vector<uint8_t> FgAnnexB::Convert(const uint8_t *d, int n, bool bKey)
{
    /* ① 起始码化。lenPrefixed 由 extradata 判定（mp4/mkv），非长度前缀的
     *    容器（TS / 裸流）才用启发式 —— 见结构注释里的"坑"。 */
    std::vector<uint8_t> au;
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
     *    VLC 在 avcodec 前强制插的 packetizer 切不出 AU，直接解不出图。 */
    std::vector<uint8_t> out;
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
    return out;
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
    cvPop.wait_for(lk, std::chrono::milliseconds(iWaitMs), [&]{ return !q.empty(); });
    if (q.empty()) return nullptr;
    T v = q.front(); q.pop_front();
    cvSpace.notify_one();
    return v;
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
    passthrough = false; codecV = codecA = 0;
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
    m_diagUnderrunCnt = 0; m_diagUnderrunUs = 0; m_diagVideoDrops = 0;
    m_diagLastSec = 0; m_diagAnchorWallUs = 0; m_diagAnchorAudioUs = 0;
}

CCompositeSource::~CCompositeSource() { StopPlay(); }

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
        /* 与 VideoFileSource 一致：只有 H.264 / H.265 才直通（压缩帧透传不解码）。
         * MJPEG 不是直通路径 —— 它在 FilterGraph 里是由【MJPEG 编码滤镜】从 YUY2
         * 编出来的，本库同样在 FillVideo 出口做（见 MakeJpeg）。 */
        passthrough = (m_outVideo.eFormat == FgVF_H264 && codecV == FgCodec_H264)
                   || (m_outVideo.eFormat == FgVF_H265 && codecV == FgCodec_H265);
        if (m_outVideo.iWidth <= 0) {
            m_outVideo.iWidth  = vs->codecpar->width;
            m_outVideo.iHeight = vs->codecpar->height;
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
     * 上 avcodec_send_packet(nullptr) 直接访问违例（已实测崩溃）。 */
    if (vIdx >= 0 && !passthrough) {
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
    if (pkt) { av_packet_free(&pkt); pkt = nullptr; }
    if (sws) { sws_freeContext(sws); sws = nullptr; }
    if (swr) { swr_free(&swr); swr = nullptr; }
    swrDirty = true;
    if (fmt) { avformat_close_input(&fmt); fmt = nullptr; }
    vIdx = aIdx = -1;
    loopOffsetUs = 0;
    m_needKey = false;            /* 源已关：下次开流重新按"首帧必须关键帧"走 */
    /* MJPEG 编码器随源一起释放（换文件后分辨率多半不同，直接关干净） */
    FreeJpegCtx();
    m_audioPend.clear(); m_audioPendPos = 0;
    m_micActive.store(false, std::memory_order_relaxed);
    m_lastAudioDeliveredMs.store(0, std::memory_order_relaxed);
    m_lastDecodedAudioUs.store(0, std::memory_order_relaxed);
}

bool CCompositeSource::MakeVideoSample(AVPacket *p, long long ptsUs, long long dtsUs)
{
    FgVideoFrame *f = new FgVideoFrame();
    if (passthrough) {
        /* 关键帧判定：容器的 AV_PKT_FLAG_KEY 为准。
         * 【只有裸流（TS / 裸 .h264/.h265，无 extradata）才允许扫 NAL 兜底】——
         * 长度前缀封装（mp4/mkv 的 avcC/hvcC）里每个 NAL 前面是 4 字节长度，
         * 扫起始码会把"NAL 长度恰好落在 0x00000120..0x0000012B"的字节误认成
         * "起始码 + IRAP"，于是 B/P 帧被当成关键帧推给驱动 → 宿主解码器从非
         * 关键帧起步 → 丢参考帧/花屏（H.265 直通实测就是这样）。 */
        bool key = (p->flags & AV_PKT_FLAG_KEY) != 0;
        if (!key && !annexb.lenPrefixed)
            key = PacketHasKeyNal(p->data, p->size, codecV == FgCodec_H265);
        std::vector<uint8_t> ab = annexb.Convert(p->data, p->size, key);
        f->data.swap(ab); f->bKey = key;
    } else {
        if (vctx == nullptr) { delete f; return false; }
        if (avcodec_send_packet(vctx, p) < 0) { delete f; return false; }
        if (avcodec_receive_frame(vctx, frame) < 0) { delete f; return false; }
        int w = frame->width, h = frame->height;
        f->data.resize((size_t)w * h * 2);
        /* 解码输出多为 YUV420P（平面格式），必须转成 UVC 需要的 YUY2
         * （打包格式）—— 之前直接把 Y 平面当 YUY2 拷，画面是花的。 */
        if (sws == nullptr || swsW != w || swsH != h || swsFmt != frame->format) {
            if (sws) { sws_freeContext(sws); sws = nullptr; }
            sws = sws_getContext(w, h, (AVPixelFormat)frame->format,
                                 w, h, AV_PIX_FMT_YUYV422,
                                 SWS_BILINEAR, nullptr, nullptr, nullptr);
            swsW = w; swsH = h; swsFmt = frame->format;
            if (sws == nullptr) { av_frame_unref(frame); delete f; return false; }
        }
        uint8_t *dst[1] = { f->data.data() };
        int dstStride[1] = { w * 2 };
        sws_scale(sws, frame->data, frame->linesize, 0, h, dst, dstStride);
        f->w = w; f->h = h; f->bKey = true;
        av_frame_unref(frame);
    }
    f->ptsUs = ptsUs;
    f->dtsUs = dtsUs;
    /* 直通：ring 满时【等】而不是丢最旧的一帧 —— 丢一帧就是断参考链、主机花屏。
     * 解码输出的每一帧都是完整画面，丢旧保新才是正确的实时语义。 */
    if (passthrough) m_qVideo.PushWait(f, quit);
    else             m_qVideo.Push(f);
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
    FgAudioBlock *b = new FgAudioBlock();
    b->data.resize((size_t)outN * m_audioPara.iChannels * FG_BYTES_PER_SAMPLE);
    uint8_t *outPtr[1] = { b->data.data() };
    int n = swr_convert(swr, outPtr, outN, (const uint8_t**)frame->data, frame->nb_samples);
    const int srate = frame->sample_rate;
    av_frame_unref(frame);
    if (n <= 0) { delete b; return false; }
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
        AVPacket *p = av_packet_alloc();
        int r = av_read_frame(fmt, p);
        if (r < 0) {
            av_packet_free(&p);
            if (!quit) {
                av_seek_frame(fmt, -1, 0, AVSEEK_FLAG_BACKWARD);
                loopOffsetUs += fileDurationUs;   /* 内容 PTS 单调递增 */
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
        av_packet_free(&p);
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
    for (;;) {
        FgAudioBlock *b = m_qAudio.Pop(0);
        if (b == nullptr) return -1;                       /* 环空：等首块再锚 */
        const long long blkUs = (long long)b->data.size() * FG_US_PER_SEC / bytesPerSec;
        if (targetUs >= b->ptsUs + blkUs) { delete b; continue; }  /* 整块都早于目标 */

        size_t dropBytes = 0;
        if (targetUs > b->ptsUs) {
            dropBytes = (size_t)((targetUs - b->ptsUs) * bytesPerSec / FG_US_PER_SEC);
            dropBytes -= (dropBytes % frameBytes);          /* 对齐到采样边界 */
        }
        if (dropBytes >= b->data.size()) { delete b; return -1; }
        m_audioPend.insert(m_audioPend.end(), b->data.begin() + dropBytes, b->data.end());
        m_audioPendPos = 0;
        const long long pos = b->ptsUs + (long long)dropBytes * FG_US_PER_SEC / bytesPerSec;
        delete b;
        return pos;
    }
}

/* ==================== MJPEG 编码 ====================
 * 整段照搬 FilterGraph\Filters\Effects\MjpegEncode\MjpegEncode.cpp（只去掉插件外壳）。
 * FilterGraph 里 MJPEG 不是源出的，而是"源出 YUY2 → 该滤镜编码成 JPEG"；本库没有
 * 滤镜架构，就把这一步放在 FillVideo 出口，链路等价。
 */

void CCompositeSource::FreeJpegCtx()
{
    if (m_jpegCtx)   { avcodec_free_context(&m_jpegCtx);   m_jpegCtx = nullptr; }
    if (m_jpegFrame) { av_frame_free(&m_jpegFrame);        m_jpegFrame = nullptr; }
    if (m_jpegPkt)   { av_packet_free(&m_jpegPkt);         m_jpegPkt = nullptr; }
    if (m_jpegSws)   { sws_freeContext(m_jpegSws);         m_jpegSws = nullptr; }
}

bool CCompositeSource::OpenJpegCtx(int w, int h)
{
    const AVCodec *c = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
    if (c == nullptr) return false;
    m_jpegCtx = avcodec_alloc_context3(c);
    if (m_jpegCtx == nullptr) return false;
    m_jpegCtx->width = w; m_jpegCtx->height = h;
    m_jpegCtx->time_base = { 1, FG_JPEG_TIMEBASE };
    m_jpegCtx->pix_fmt = AV_PIX_FMT_YUVJ422P;
    m_jpegCtx->qmin = m_jpegCtx->qmax = 1 + (100 - m_jpegQuality) * FG_JPEG_QRANGE / 100;
    if (avcodec_open2(m_jpegCtx, c, nullptr) < 0) return false;
    m_jpegFrame = av_frame_alloc();
    if (m_jpegFrame == nullptr) return false;
    m_jpegFrame->format = AV_PIX_FMT_YUVJ422P;
    m_jpegFrame->width = w; m_jpegFrame->height = h;
    if (av_frame_get_buffer(m_jpegFrame, 0) < 0) return false;
    m_jpegPkt = av_packet_alloc();
    m_jpegSws = sws_getContext(w, h, AV_PIX_FMT_YUYV422,
                               w, h, AV_PIX_FMT_YUVJ422P,
                               SWS_POINT, nullptr, nullptr, nullptr);
    m_jpegW = w; m_jpegH = h;
    return m_jpegSws != nullptr && m_jpegPkt != nullptr;
}

/* = CMjpegEncode::MakeEffect */
int CCompositeSource::MakeJpeg(BYTE *pBuffer, int &iBufferLen, FgVideoHeader &header)
{
    if (header.eFormat != FgVF_YUY2) return 0;     /* 只吃 YUY2 */
    if (m_jpegDirty || m_jpegCtx == nullptr) {
        FreeJpegCtx();
        if (!OpenJpegCtx(header.iWidth, header.iHeight)) { iBufferLen = 0; return 0; }
        m_jpegDirty = false;
    }

    m_jpegFrame->pts = ++m_jpegPts;
    int srcLine = m_jpegW * 2;
    uint8_t *src[1] = { pBuffer };
    sws_scale(m_jpegSws, src, &srcLine, 0, m_jpegH,
              m_jpegFrame->data, m_jpegFrame->linesize);
    if (avcodec_send_frame(m_jpegCtx, m_jpegFrame) < 0) { iBufferLen = 0; return 0; }
    if (avcodec_receive_packet(m_jpegCtx, m_jpegPkt) < 0) { iBufferLen = 0; return 0; }
    if ((int)m_jpegPkt->size > iBufferLen) {             /* 缓冲不够：截断兜底 */
        memcpy(pBuffer, m_jpegPkt->data, (size_t)iBufferLen);
        iBufferLen = (int)iBufferLen;
    } else {
        memcpy(pBuffer, m_jpegPkt->data, (size_t)m_jpegPkt->size);
        iBufferLen = m_jpegPkt->size;
    }
    header.eFormat   = FgVF_MJPEG;
    header.iBitCount = 0;
    return 1;
}

int CCompositeSource::FillVideo(BYTE *pBuffer, int &iBufferLen, FgVideoHeader &h)
{
    /* 时间戳以音频为准：内容位置已落后音频已播位置的帧直接丢弃（晚开的
     * 消费者、瞬时卡顿都不让画面拖着声音走）。 */
    const long long audioUs = m_audioPlayedUs.load(std::memory_order_relaxed);
    FgVideoFrame *f = m_qVideo.Pop(0);
    /* 落后音频太多要丢帧追赶，但直通（压缩帧）绝不能"随便丢一帧" —— P/B 帧依赖
     * 前面的参考帧，吞掉中间一帧参考链就断，主机侧表现为花屏而不是卡顿。
     * 直通的规则：一旦决定丢，就必须一路丢到【下一个关键帧】再恢复送帧，让主机
     * 从 IRAP 重新起链（对应旧架构 audioSkip → 强制 IDR 的处理）。
     * 解码输出的每一帧都是完整画面，可以随意丢旧保新。 */
    while (f != nullptr) {
        const bool stale = (f->dtsUs + FG_VIDEO_STALE_US < audioUs);   /* 用解码序判定 */
        if (!passthrough) {
            if (!stale) break;
            m_diagVideoDrops.fetch_add(1, std::memory_order_relaxed);
            delete f;
            f = m_qVideo.Pop(0);
            continue;
        }
        if (stale) m_needKey = true;
        if (m_needKey && !f->bKey) {
            m_diagVideoDrops.fetch_add(1, std::memory_order_relaxed);
            SrcLog("[vdrop] dts=%lld pts=%lld audioUs=%lld stale=%d\n",
                   f->dtsUs, f->ptsUs, audioUs, (int)stale);
            delete f; f = m_qVideo.Pop(0); continue;
        }
        m_needKey = false;
        break;
    }
    if (f == nullptr) {
        SrcLog("[vstarve] audioUs=%lld needKey=%d\n", audioUs, (int)m_needKey);
        iBufferLen = 0; return 0;
    }                                                       /* 渲染器维持上一画面 */
    ULONG need = (ULONG)f->data.size();
    if (iBufferLen < (int)need) { delete f; iBufferLen = 0; return 0; }
    memcpy(pBuffer, f->data.data(), need);
    iBufferLen = (int)need;
    h = m_outVideo;
    if (passthrough) h.eFormat = (codecV == FgCodec_H265) ? FgVF_H265 : FgVF_H264;
    else             h.eFormat = FgVF_YUY2;
    /* 关键帧标志透传给渲染器 —— 它据此决定"接入窗口"该从哪一帧开始。
     * 解码输出的每一帧都是完整可独立解码的，恒按关键帧处理。 */
    h.iFlags  = f->bKey ? FG_FRAME_FLAG_KEY : 0;
    h.iWidth  = f->w ? f->w : m_outVideo.iWidth;
    h.iHeight = f->h ? f->h : m_outVideo.iHeight;
    m_lastPopPtsUs.store(f->ptsUs, std::memory_order_relaxed);
    m_lastPopDtsUs.store(f->dtsUs, std::memory_order_relaxed);
    /* 摄像头"正在取帧"的时刻 —— 开麦对齐时要据此判断视频位置是否可用作基准 */
    m_lastVideoDeliveredMs.store(GetTickCount64(), std::memory_order_relaxed);
    delete f;

    /* MJPEG 输出：与 FilterGraph 的"源 → MJPEG 编码滤镜 → 渲染器"等价 ——
     * 上面出的是 YUY2，这里编码成 JPEG 并把格式改成 FgVF_MJPEG。 */
    if (m_outVideo.eFormat == FgVF_MJPEG) {
        if (MakeJpeg(pBuffer, iBufferLen, h) != 1) { iBufferLen = 0; return 0; }
    }
    return 1;
}

int CCompositeSource::FillAudio(BYTE *pBuffer, int &iBufferLen)
{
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
        const ULONGLONG vd = m_lastVideoDeliveredMs.load(std::memory_order_relaxed);
        const ULONGLONG st = m_playStartMs.load(std::memory_order_relaxed);
        const bool overTime  = (st != 0) && ((nowMs - st) > FG_JOIN_HOLD_MAX_MS);
        const bool waiting   = (vd == 0);                              /* 首帧还没送出 */
        const bool inHold    = !waiting && ((nowMs - vd) < FG_JOIN_HOLD_MS);
        if (!overTime && (waiting || inHold)) {
            iBufferLen = 0;
            return 0;                       /* UAC 补静音；主时钟不推进 */
        }
    }

    const bool resumed = !m_micActive.exchange(true) ||
        (nowMs - m_lastAudioDeliveredMs.load(std::memory_order_relaxed)) > FG_MIC_RESUME_MS;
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
        const bool vFresh = lp > 0 &&
            (nowMs - m_lastVideoDeliveredMs.load(std::memory_order_relaxed)) < FG_MIC_FRESH_MS;

        long long anchor = -1;
        if (vFresh) {
            anchor = TrimAudioTo(lp);              /* -1 = 环被掏空，等首块再锚 */
        } else {
            m_qAudio.Clear();
        }
        if (anchor >= 0) {
            m_audioAnchorPending.store(false, std::memory_order_relaxed);
            m_audioPlayedUs.store(anchor, std::memory_order_relaxed);
            m_audioSilenceUs.store(0, std::memory_order_relaxed);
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
            m_audioSilenceUs.store(0, std::memory_order_relaxed);
            anchor = dec;                          /* 仅用于日志 */
        }
        /* 同步诊断锚点：从这一刻起，墙钟与音频内容钟应当等速前进，差值即漂移 */
        m_diagAnchorWallUs.store((long long)std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count(),
            std::memory_order_relaxed);
        m_diagAnchorAudioUs.store(anchor, std::memory_order_relaxed);
        m_diagLastSec.store(0, std::memory_order_relaxed);
        SrcLog("[audio-resume] anchor=%lld lp=%lld dec=%lld ap=%lld vFresh=%d pending=%d\n",
               anchor, lp, dec, ap, (int)vFresh,
               (int)m_audioAnchorPending.load(std::memory_order_relaxed));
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
            m_diagUnderrunCnt.fetch_add(1, std::memory_order_relaxed);
            m_diagUnderrunUs.fetch_add(winUs, std::memory_order_relaxed);
            iBufferLen = 0;
            AvSyncDiag(nowMs);
            return 0;
        }
    }
    /* 取数窗口（1ms）远小于解码块（AAC 一帧≈23ms）：一次 Pop 出的块在本窗
     * 装不下的部分缓存到 m_audioPend，下次续取——之前直接 delete 整块，
     * 每窗丢 ~95% 数据，声音碎裂。 */
    size_t have = m_audioPend.size() - m_audioPendPos;
    while (have < (size_t)iBufferLen) {
        FgAudioBlock *b = m_qAudio.Pop(0);
        if (b == nullptr) break;
        /* 开麦时环被掏空（摄像头没在取帧、或视频位置已不可用）：用真正送出的
         * 第一个块的真实时间戳锚定主时钟 —— 时钟必须反映实际送出的内容位置。 */
        if (m_audioAnchorPending.exchange(false, std::memory_order_relaxed)) {
            m_audioPlayedUs.store(b->ptsUs, std::memory_order_relaxed);
            m_diagAnchorWallUs.store((long long)std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count(),
                std::memory_order_relaxed);
            m_diagAnchorAudioUs.store(b->ptsUs, std::memory_order_relaxed);
            m_diagLastSec.store(0, std::memory_order_relaxed);
            SrcLog("[audio-anchor] first block pts=%lld\n", b->ptsUs);
        }
        m_audioPend.insert(m_audioPend.end(), b->data.begin(), b->data.end());
        delete b;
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

    /* 【同步修复 A】主时钟必须按【请求的整个窗口】推进，而不是只按实际交付量。
     *
     * 原写法只按 take 推进；而 UacSink::ProviderFn 会把缺口补成静音 —— 主机收到
     * 的字节数并不欠，但“内容时钟”永久少了这一段，且没有任何追赶机制。视频那侧
     * 走的是墙钟（UvcSink::Loop 按 1/fps 自校正），于是音频内容相对视频越来越
     * 落后：实测约 15ms/秒，60 秒后接近 1 秒（表现为声音逐渐滞后）。
     *
     * 现在把补掉的静音当作“已播出的内容”计入时钟：宁可偶发短促静音，也不让误差
     * 累积。欠载仍计入诊断，便于确认根因是否消失。 */
    const size_t credited = (take < want) ? want : take;      /* take==want 时等价 */
    if (take < want) {
        m_diagUnderrunCnt.fetch_add(1, std::memory_order_relaxed);
        m_diagUnderrunUs.fetch_add((long long)(want - take) * FG_US_PER_SEC / bytesPerSec,
                                   std::memory_order_relaxed);
    }
    /* 还没锚定（开麦瞬间环空、一个块都没送到）时不要推进时钟：此时推的是上一个
     * 播放会话留下的旧值，等首块到达后会被真实时间戳覆盖，只会让画面白等一下。 */
    if (!m_audioAnchorPending.load(std::memory_order_relaxed)) {
        m_audioPlayedUs.fetch_add((long long)credited * FG_US_PER_SEC / bytesPerSec,
                                  std::memory_order_relaxed);
    }
    AvSyncDiag(nowMs);
    return (take > 0) ? 1 : 0;
}

/* 每秒一条同步汇总：drift>0 即声音落后（墙钟比音频内容钟走得快）。
 * 判读：underrun 大 = 源供不上（解码/转码慢）；drift 单调增大 = 误差在累积。 */
void CCompositeSource::AvSyncDiag(ULONGLONG nowMs)
{
    const long long sec = (long long)(nowMs / 1000);
    long long prev = m_diagLastSec.load(std::memory_order_relaxed);
    if (prev == 0) { m_diagLastSec.store(sec, std::memory_order_relaxed); return; }
    if (sec == prev) return;
    if (!m_diagLastSec.compare_exchange_strong(prev, sec, std::memory_order_relaxed)) return;

    const long long wallUs = (long long)std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    const long long audioUs = m_audioPlayedUs.load(std::memory_order_relaxed);
    const long long wAnchor = m_diagAnchorWallUs.load(std::memory_order_relaxed);
    const long long aAnchor = m_diagAnchorAudioUs.load(std::memory_order_relaxed);
    const long long driftMs = (wAnchor > 0)
        ? (((wallUs - wAnchor) - (audioUs - aAnchor)) / 1000) : 0;

    const long long und   = m_diagUnderrunCnt.exchange(0, std::memory_order_relaxed);
    const long long undUs = m_diagUnderrunUs.exchange(0, std::memory_order_relaxed);
    const long long drops = m_diagVideoDrops.exchange(0, std::memory_order_relaxed);
    SrcLog("[AVSYNC] t=%llds drift=%lldms underrun=%lld(%lldus) vdrop=%lld "
           "aring=%zu vring=%zu audioUs=%lld\n",
           sec, driftMs, und, undUs, drops,
           m_qAudio.Size(), m_qVideo.Size(), audioUs);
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
    m_audioPend.clear(); m_audioPendPos = 0;
    m_audioPlayedUs.store((long long)iMs * 1000, std::memory_order_relaxed); /* 主时钟随 seek */
    m_paceLastUs = -1;                                   /* 节流锚点随 seek 重建 */
    loopOffsetUs = 0;
}

int CCompositeSource::StartPlay(const wchar_t *strURL)
{
    StopPlay();
    if (strURL != nullptr && strURL[0] != L'\0') m_strURL = strURL;
    /* 【没有 ini 持久化】移植来源这里会从 PluginConfig\VideoFileSource.ini 恢复
     * 上次选择，那是 FilterGraph 插件的属性机制；本库的文件路径由 composite_open()
     * 传入并记在 m_strURL（见 OpenFile），不再读写任何 ini。 */
    if (m_strURL.empty()) return 0;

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
    m_audioPend.clear(); m_audioPendPos = 0;
    m_paceLastUs  = -1;                  /* 墙钟节流锚点重建 */
    m_wasActive   = false;
    m_needKey     = false;
    m_diagUnderrunCnt.store(0, std::memory_order_relaxed);
    m_diagUnderrunUs.store(0, std::memory_order_relaxed);
    m_diagVideoDrops.store(0, std::memory_order_relaxed);
    m_diagAnchorWallUs.store(0, std::memory_order_relaxed);
    m_diagAnchorAudioUs.store(0, std::memory_order_relaxed);
    m_diagLastSec.store(0, std::memory_order_relaxed);

    if (!OpenFile(WideToUtf8(m_strURL).c_str())) { CloseFile(); return 0; }

    /* 记住本次选择 */
    wchar_t path[MAX_PATH], ini[MAX_PATH];
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    wcsncpy_s(ini, path, _TRUNCATE);
    wchar_t *slash = wcsrchr(ini, L'\\'); if (slash) *(slash + 1) = 0;
    CreateDirectoryW((std::wstring(ini) + L"PluginConfig").c_str(), nullptr);
    wcscat_s(ini, L"PluginConfig\\VideoFileSource.ini");
    WritePrivateProfileStringW(L"Config", L"LastURL", m_strURL.c_str(), ini);

    quit = false;
    thread = std::thread(&CCompositeSource::DecodeLoop, this);
    return 1;
}

int CCompositeSource::StopPlay()
{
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

/* ==================== 推流（取帧 → 推给摄像头）====================
 *
 * 【本段原样搬自 FilterGraph\Filters\Renderers\UvcSink\UvcSink.cpp / .h】
 * 只去掉插件框架部分：
 *   · IVideoRenderPlugin / SetBitmapInfo / SetFrameCallback / 插件导出 → 不要；
 *   · m_fn/m_pCtx 回调取帧 → 直接调本类的 FillVideo；
 *   · FgVideoHeader / FG_UVC_* / FG_FRAME_FLAG_KEY → 用本库的同义定义。
 * 逻辑一处不改：帧怎么交给驱动决定音画同步，必须与 FilterGraph 完全一致。
 */

void CCompositeSource::OnHostState(int iState)
{ m_hostOpen.store(iState == VCAM_CAM_STATE_OPENED, std::memory_order_relaxed); }

void CALLBACK CCompositeSource::CamStateThunk(unsigned long port, VCAM_CAMERA_STATE state, void* ctx)
{
    (void)port;
    CCompositeSource* s = reinterpret_cast<CCompositeSource*>(ctx);
    if (s != nullptr) s->OnHostState((int)state);
}

bool CCompositeSource::IsCompressed() const
{ return m_outVideo.eFormat == FgVF_H264 || m_outVideo.eFormat == FgVF_H265; }

/* 接入窗口（重复推首个关键帧）：H.264 与 H.265 都需要。
 * 播放器/相机应用打开设备后要在任意时刻接入都能拿到 IDR/IRAP，否则要等到
 * 源片的下一个 GOP 才出图；实测 H.265 只推一次时，Media Foundation 消费端
 * 会错过首帧，报 "PPS id out of range" + 丢参考帧。 */
bool CCompositeSource::NeedsIdrHold() const
{ return m_outVideo.eFormat == FgVF_H264 || m_outVideo.eFormat == FgVF_H265; }

void CCompositeSource::ResetWindow()
{
    m_needKey    = true;
    m_holdActive = false;
    m_firstIdr.clear();
}

/* 库内格式 → 摄像头库 Format（= CUvcSink::MapFormat） */
int CCompositeSource::MapFormat(int e)
{
    switch (e) {
    case FgVF_YUY2:  return 0;   /* 描述符 YUY2 */
    case FgVF_MJPEG: return 1;
    case FgVF_H264:  return 2;
    case FgVF_H265:  return 5;
    default:         return 1;
    }
}

/* 推一帧（含背压重试）。对齐旧架构 vcam_source.cpp 的 PushFrame：
 * 驱动 PendingBuffer 满时返回 ERROR_BUSY(170)，sleep 1ms 重试；到点放弃 ——
 * 主机关流后 pending 无人消费会一直 BUSY，不给上限的话本线程永远回不到
 * 状态检查点（表现为停不了推流、摄像头卸不掉）。 */
bool CCompositeSource::PushWithBackpressure(const uint8_t* p, unsigned long n)
{
    if (m_camPort == 0 || p == nullptr || n == 0) return false;
    /* 尺寸上界按格式区分：YUY2 是原始帧 W*H*2，压缩帧以 W*H 为限
     * （与 vcam_camera.c 的 VCamCameraPushFrame 一致）。超限整帧丢弃。 */
    const size_t maxFrame = (m_outVideo.eFormat == FgVF_YUY2)
        ? (size_t)m_camW * (size_t)m_camH * 2
        : (size_t)m_camW * (size_t)m_camH;
    if (n > maxFrame) return false;

    const auto giveUpAt = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(FG_UVC_BUSY_GIVEUP_MS);
    for (;;) {
        if (!m_pushRunning.load(std::memory_order_relaxed)) return false;
        if (!m_hostOpen.load(std::memory_order_relaxed)) return false;
        const LONG r = VCamCameraPushFrame(m_camPort, p, n);
        if (r == 0) return true;
        if (r == 170) {                     /* ERROR_BUSY：驱动 pending 缓冲满 */
            if (std::chrono::steady_clock::now() >= giveUpAt) return false;
            /* 用 1ms 而不是 0：sleep(0) 只让给同优先级线程，会退化成占核忙等，
             * 反而拖慢驱动的工作线程；1ms 对 33ms 的帧周期完全无感。 */
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        return false;                       /* 其它错误：不重试 */
    }
}

/* 推一帧；没推成功（背压放弃 / 尺寸超限）就等于这一帧根本没到主机。
 * 压缩流少一帧，参考链就断了 —— 若继续照常推后面的 P/B 帧，主机解码器会一直
 * 解不出图（4K@60 开麦后丢帧 → 长时间黑屏，缺的就是这一步）。
 * 因此失败后必须重新回到"等下一个关键帧"，从 IRAP 重新起链。
 * 未压缩格式每帧独立显示，不需要。 */
void CCompositeSource::PushOrResync(const uint8_t* p, unsigned long n)
{
    if (PushWithBackpressure(p, n)) return;
    if (IsCompressed()) m_needKey = true;
}

int CCompositeSource::AttachCamera(const COMP_CAM_DESC* d, int* outPort)
{
    if (m_camPort != 0) return -1;

    VCAM_CAMERA_DESC cd;
    memset(&cd, 0, sizeof(cd));
    cd.Port   = (d != nullptr && d->Port > 0) ? (ULONG)d->Port : 0;
    cd.Width  = (ULONG)m_camW;
    cd.Height = (ULONG)m_camH;
    cd.Fps    = (ULONG)m_camFps;
    cd.Format = MapFormat(m_outVideo.eFormat);
    cd.AutoBar = 0;                         /* 帧由回调供给 —— 纯传输 */
    cd.StateCallback = CamStateThunk;
    cd.CbCtx = this;
    if (d != nullptr && d->Name != nullptr && d->Name[0] != L'\0') cd.Name = d->Name;
    if (d != nullptr && d->Width  > 0) cd.Width  = (ULONG)d->Width;
    if (d != nullptr && d->Height > 0) cd.Height = (ULONG)d->Height;
    if (d != nullptr && d->Fps    > 0) cd.Fps    = (ULONG)d->Fps;
    if (d != nullptr && d->Usb3) cd.Usb3 = 1;

    LONG r = VCamCameraAdd(&cd, &m_camPort);
    if (r != 0) { m_camPort = 0; return (int)r; }

    m_camW   = (int)cd.Width;
    m_camH   = (int)cd.Height;
    m_camFps = (int)(cd.Fps > 0 ? cd.Fps : 30);
    /* 帧缓冲：压缩帧上界 W*H，原始 YUY2 为 W*H*2 —— 取大者 */
    const size_t sz1 = (size_t)m_camW * (size_t)m_camH * 2;
    const size_t sz2 = (size_t)m_camW * (size_t)m_camH;
    m_buf.resize(sz1 > sz2 ? sz1 : sz2);
    m_hostOpen.store(false, std::memory_order_relaxed);
    ResetWindow();
    if (outPort != nullptr) *outPort = (int)m_camPort;
    return 0;
}

void CCompositeSource::DetachCamera()
{
    StopPush();
    if (m_camPort != 0) { VCamCameraRemove(m_camPort); m_camPort = 0; }
    m_hostOpen.store(false, std::memory_order_relaxed);
}

int CCompositeSource::StartPush()
{
    if (m_camPort == 0) return -1;
    if (m_pushThread.joinable()) return 0;
    m_pushRunning.store(true);
    m_pushThread = std::thread(&CCompositeSource::Loop, this);
    return 0;
}

void CCompositeSource::StopPush()
{
    m_pushRunning.store(false);
    if (m_pushThread.joinable()) m_pushThread.join();
}

/* = CUvcSink::Loop（原样，仅把 m_fn 回调取帧换成本类 FillVideo） */
void CCompositeSource::Loop()
{
    const auto period = std::chrono::microseconds(1000000LL / (m_camFps > 0 ? m_camFps : 1));
    auto next = std::chrono::steady_clock::now();
    while (m_pushRunning.load(std::memory_order_relaxed)) {
        if (!m_hostOpen.load(std::memory_order_relaxed)) {
            /* 主机关流：接入窗口复位 —— 下次开流重新走"首帧必须关键帧 + hold" */
            ResetWindow();
        } else {
            if (m_holdActive) {
                /* ② 接入窗口：重复推同一个 IDR，覆盖播放器的接入时间。
                 *    期间不取新帧（与旧架构同语义）—— IDR 会重置 DPB，
                 *    中间不能插入 P 帧，否则参考链断裂会花屏。 */
                if (m_firstIdr.empty() || std::chrono::steady_clock::now() >= m_holdEnd)
                    m_holdActive = false;
                else
                    PushWithBackpressure(m_firstIdr.data(), (ULONG)m_firstIdr.size());
            } else {
                int len = (int)m_buf.size();
                FgVideoHeader hdr;
                memset(&hdr, 0, sizeof(hdr));
                hdr.iWidth = m_camW; hdr.iHeight = m_camH;
                hdr.iFps = m_camFps; hdr.eFormat = m_outVideo.eFormat;
                /* 【注意】UvcSink 里 m_fn 回调的返回值就是字节数；本库直接调
                 * FillVideo，它返回的是【成功标志(1/0)】，字节数写在 len 里。
                 * 照搬时把 n 当长度用会每帧只推 1 字节 —— 主机侧 mjpeg 解码器
                 * 收到 1 字节就报 "No JPEG data found in image"。
                 * 因此这里用 len 作长度、ok 作是否取到帧。 */
                const int ok = FillVideo(m_buf.data(), len, hdr);
                if (ok > 0 && len > 0) {
                    /* ① 压缩直通：开流后必须先拿到关键帧，之前的非关键帧一律丢弃。
                     *    播放器可能在任意时刻接入，落在 GOP 中间拿到 P 帧是解不出图的。
                     *    未压缩（YUY2）每帧都可独立显示，不需要这一步。 */
                    if (m_needKey && IsCompressed()) {
                        if ((hdr.iFlags & FG_FRAME_FLAG_KEY) != 0) {
                            m_firstIdr.assign(m_buf.data(), m_buf.data() + len);
                            m_needKey = false;
                            if (NeedsIdrHold()) {
                                m_holdActive = true;
                                m_holdEnd    = std::chrono::steady_clock::now() +
                                               std::chrono::milliseconds(FG_UVC_IDR_HOLD_MS);
                            }
                            PushOrResync(m_buf.data(), (ULONG)len);
                        }
                        /* 非关键帧：丢弃，等下一个关键帧 */
                    } else {
                        m_needKey = false;
                        PushOrResync(m_buf.data(), (ULONG)len);
                    }
                }
            }
        }
        next += period;
        auto now = std::chrono::steady_clock::now();
        if (now < next) std::this_thread::sleep_until(next);
        else            next = now;
    }
}

int composite_attach_camera(composite_source_t* p, const COMP_CAM_DESC* d, int* outPort)
{
    CCompositeSource* s = reinterpret_cast<CCompositeSource*>(p);
    return (s != nullptr) ? s->AttachCamera(d, outPort) : -1;
}

void composite_detach_camera(composite_source_t* p)
{
    CCompositeSource* s = reinterpret_cast<CCompositeSource*>(p);
    if (s != nullptr) s->DetachCamera();
}

int composite_start_push(composite_source_t* p)
{
    CCompositeSource* s = reinterpret_cast<CCompositeSource*>(p);
    return (s != nullptr) ? s->StartPush() : -1;
}

void composite_stop_push(composite_source_t* p)
{
    CCompositeSource* s = reinterpret_cast<CCompositeSource*>(p);
    if (s != nullptr) s->StopPush();
}

composite_source_t* composite_open(const char* path)
{
    CCompositeSource* s = new CCompositeSource();
    if (path == nullptr || path[0] == '\0' || !s->OpenFile(path)) {
        delete s;
        return nullptr;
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
    return (s != nullptr) ? s->StartPlay(nullptr) : 0;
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
