/* VideoFileSource.cpp —— 视频文件源插件实现（声明见 VideoFileSource.h）
 * 节奏规则：麦克风不开 → 视频按墙钟自走（音频解了即丢）；
 * 麦克风交付 → 以音频已播位置为主时钟，音频从当前位置接上。
 */
#include "VideoFileSource.h"
#include <tchar.h>
#include <cstring>
#include <algorithm>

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

void FgAnnexB::Init(const uint8_t *ex, int n)
{
    paramSets.clear(); lenSize = 4;
    if (ex == nullptr || n < 7 || ex[0] != 1) return;
    lenSize = (ex[4] & 0x0F) + 1;
    int pos = 5;
    auto push = [&](const uint8_t *p, int k) {
        static const uint8_t sc[4] = { 0,0,0,1 };
        paramSets.insert(paramSets.end(), sc, sc + 4);
        paramSets.insert(paramSets.end(), p, p + k);
    };
    int numSps = ex[5];
    for (int i = 0; i < numSps && pos + 2 <= n; ++i) {
        int len = (ex[pos] << 8) | ex[pos+1]; pos += 2;
        if (pos + len > n) return;
        push(ex + pos, len); pos += len;
    }
    if (pos >= n) return;
    int numPps = ex[pos]; ++pos;
    for (int i = 0; i < numPps && pos + 2 <= n; ++i) {
        int len = (ex[pos] << 8) | ex[pos+1]; pos += 2;
        if (pos + len > n) return;
        push(ex + pos, len); pos += len;
    }
}

bool FgAnnexB::IsAnnexB(const uint8_t *d, int n) const
{
    return n >= 4 && d[0]==0 && d[1]==0 && (d[2]==1 || (d[2]==0 && d[3]==1));
}

std::vector<uint8_t> FgAnnexB::Convert(const uint8_t *d, int n, bool bKey)
{
    std::vector<uint8_t> out;
    if (IsAnnexB(d, n)) out.assign(d, d + n);
    else {
        static const uint8_t sc[4] = { 0,0,0,1 };
        int pos = 0;
        while (pos + lenSize <= n) {
            long len = 0;
            for (int i = 0; i < lenSize; ++i) len = (len << 8) | d[pos+i];
            pos += lenSize;
            if (len <= 0 || pos + (int)len > n) break;
            out.insert(out.end(), sc, sc + 4);
            out.insert(out.end(), d + pos, d + pos + (int)len);
            pos += (int)len;
        }
        if (out.empty()) out.assign(d, d + n);
    }
    if (bKey && !paramSets.empty())
        out.insert(out.begin(), paramSets.begin(), paramSets.end());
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

template <typename T>
T FgRing<T>::Pop(int iWaitMs)
{
    std::unique_lock<std::mutex> lk(mx);
    cvPop.wait_for(lk, std::chrono::milliseconds(iWaitMs), [&]{ return !q.empty(); });
    if (q.empty()) return nullptr;
    T v = q.front(); q.pop_front();
    return v;
}

template <typename T>
void FgRing<T>::Clear()
{
    std::lock_guard<std::mutex> lk(mx);
    while (!q.empty()) { delete q.front(); q.pop_front(); }
}

/* ==================== 内嵌角色转发 ==================== */

void CVideoSrc::Destroy() { /* 内嵌对象：不独立释放 */ }
int  CVideoSrc::SetBitmapInfo(const FgVideoHeader &h) { m_pOwner->SetOutVideoHeader(h); return 1; }
int  CVideoSrc::GetBitmapInfo(FgVideoHeader &h) { m_pOwner->GetOutVideoHeader(h); return 1; }
int  CVideoSrc::GetData(BYTE *pBuffer, int &iBufferLen, FgVideoHeader &h) { return m_pOwner->FillVideo(pBuffer, iBufferLen, h); }

void CAudioSrc::Destroy() { /* 内嵌对象：不独立释放 */ }
int  CAudioSrc::GetMediaPara(int &r, int &c, int &b) { m_pOwner->GetAudioPara(r, c, b); return 1; }
int  CAudioSrc::SetMediaPara(int r, int c, int b) { m_pOwner->SetAudioPara(r, c, b); return 1; }
int  CAudioSrc::GetData(BYTE *pBuffer, int &iBufferLen) { return m_pOwner->FillAudio(pBuffer, iBufferLen); }

void CFgMediaControl::Destroy() { /* 内嵌对象：不独立释放 */ }
int  CFgMediaControl::Run() { m_pOwner->SetPaused(false); return 1; }
int  CFgMediaControl::Pause() { m_pOwner->SetPaused(true); return 1; }
int  CFgMediaControl::Stop() { m_pOwner->StopPlay(); return 1; }
int  CFgMediaControl::GetDurationMs(int &iMs) { iMs = m_pOwner->DurationMs(); return 1; }
int  CFgMediaControl::GetCurPosMs(int &iMs) { iMs = m_pOwner->CurPosMs(); return 1; }
int  CFgMediaControl::SetPositionMs(int iMs) { m_pOwner->SeekMs(iMs); return 1; }
int  CFgMediaControl::PutVolume(int iPercent) { return 0; }  /* 音量归麦克风传输库 */

/* ==================== CVideoFileSource ==================== */

CVideoFileSource::CVideoFileSource()
    : m_videoSrc(this), m_audioSrc(this), m_control(this),
      m_qVideo(FG_VIDEO_RING_CAP), m_qAudio(FG_AUDIO_RING_CAP)
{
    m_outVideo = {};
    m_audioPara = { FG_DEFAULT_SAMPLES, FG_DEFAULT_CHANNELS, FG_DEFAULT_BITS };
    fmt = nullptr; vIdx = aIdx = -1;
    vctx = actx = nullptr;
    frame = nullptr; pkt = nullptr;
    sws = nullptr; swr = nullptr;
    swrDirty = true; swsW = 0; swsH = 0; swsFmt = -1;
    passthrough = false; codecV = codecA = 0;
    m_audioPendPos = 0;
    quit = false; paused = false;
    baseUs = 0; fileDurationUs = 0; loopOffsetUs = 0;
    m_paceLastUs = -1;
    m_audioPlayedUs = 0; m_micActive = false;
    m_lastAudioDeliveredMs = 0; m_lastDecodedAudioUs = 0;
    m_lastPopPtsUs = 0; m_wasActive = false;
}

CVideoFileSource::~CVideoFileSource() { StopPlay(); }

void CVideoFileSource::Destroy() { delete this; }

IVideoSourcePlugin* CVideoFileSource::GetVideoInstance() { return &m_videoSrc; }
IAudioSourcePlugin* CVideoFileSource::GetAudioInstance() { return &m_audioSrc; }
IFgControl*         CVideoFileSource::GetControl() { return &m_control; }

void CVideoFileSource::GetOutVideoHeader(FgVideoHeader &h) { h = m_outVideo; }
void CVideoFileSource::SetOutVideoHeader(const FgVideoHeader &h) { m_outVideo = h; }
void CVideoFileSource::GetAudioPara(int &r, int &c, int &b)
{ r = m_audioPara.iSamples; c = m_audioPara.iChannels; b = m_audioPara.iBits; }
void CVideoFileSource::SetAudioPara(int r, int c, int b)
{ m_audioPara.iSamples = r; m_audioPara.iChannels = c; m_audioPara.iBits = b; swrDirty = true; }
void CVideoFileSource::SetPaused(bool p) { paused = p; }
bool CVideoFileSource::IsPaused() const { return paused; }
int  CVideoFileSource::DurationMs() const { return (int)(fileDurationUs / 1000); }

int CVideoFileSource::OpenFile(const char *utf8)
{
    if (avformat_open_input(&fmt, utf8, nullptr, nullptr) != 0) return 0;
    if (avformat_find_stream_info(fmt, nullptr) < 0) return 0;

    vIdx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    aIdx = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (vIdx < 0 && aIdx < 0) return 0;

    long long vStart = 0, aStart = 0;
    if (vIdx >= 0) {
        AVStream *vs = fmt->streams[vIdx];
        codecV = MapCodecId(vs->codecpar->codec_id);
        annexb.Init(vs->codecpar->extradata, (int)vs->codecpar->extradata_size);
        vStart = av_rescale_q(vs->start_time != AV_NOPTS_VALUE ? vs->start_time : 0,
                              vs->time_base, { 1, FG_US_PER_SEC });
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

void CVideoFileSource::CloseFile()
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
    m_audioPend.clear(); m_audioPendPos = 0;
    m_micActive.store(false, std::memory_order_relaxed);
    m_lastAudioDeliveredMs.store(0, std::memory_order_relaxed);
    m_lastDecodedAudioUs.store(0, std::memory_order_relaxed);
}

bool CVideoFileSource::MakeVideoSample(AVPacket *p, long long ptsUs)
{
    FgVideoFrame *f = new FgVideoFrame();
    if (passthrough) {
        std::vector<uint8_t> ab = annexb.Convert(p->data, p->size, (p->flags & AV_PKT_FLAG_KEY) != 0);
        f->data.swap(ab); f->bKey = (p->flags & AV_PKT_FLAG_KEY) != 0;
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
    m_qVideo.Push(f);
    return true;
}

bool CVideoFileSource::MakeAudioSample(AVPacket *p, long long ptsUs)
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

void CVideoFileSource::DecodeLoop()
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
        if ((isVideo || isAudio) && dtsUs > 0 && aIdx >= 0) {
            const bool active = m_micActive.load(std::memory_order_relaxed) &&
                (GetTickCount64() - m_lastAudioDeliveredMs.load(std::memory_order_relaxed)) < FG_MIC_FRESH_MS;
            if (active != m_wasActive) {           /* 模式切换：节流基准重建 */
                m_wasActive = active;
                m_paceLastUs = -1;
            }
            if (active) {
                /* 音频为主时钟：等内容位置追上【音频已播 + LEAD】 */
                while (!quit &&
                       ptsUs > m_audioPlayedUs.load(std::memory_order_relaxed) + FG_PACE_LEAD_US &&
                       (GetTickCount64() - m_lastAudioDeliveredMs.load(std::memory_order_relaxed)) < FG_MIC_FRESH_MS)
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
        if (isVideo)                                  MakeVideoSample(p, ptsUs);
        else if (isAudio)                             MakeAudioSample(p, ptsUs);
        av_packet_free(&p);
    }
    m_qVideo.Clear(); m_qAudio.Clear();
}

int CVideoFileSource::FillVideo(BYTE *pBuffer, int &iBufferLen, FgVideoHeader &h)
{
    /* 时间戳以音频为准：内容位置已落后音频已播位置的帧直接丢弃（晚开的
     * 消费者、瞬时卡顿都不让画面拖着声音走）。 */
    const long long audioUs = m_audioPlayedUs.load(std::memory_order_relaxed);
    FgVideoFrame *f = m_qVideo.Pop(0);
    while (f != nullptr && f->ptsUs + FG_VIDEO_STALE_US < audioUs) {   /* 落后：丢 */
        delete f;
        f = m_qVideo.Pop(0);
    }
    if (f == nullptr) { iBufferLen = 0; return 0; }         /* 渲染器维持上一画面 */
    ULONG need = (ULONG)f->data.size();
    if (iBufferLen < (int)need) { delete f; iBufferLen = 0; return 0; }
    memcpy(pBuffer, f->data.data(), need);
    iBufferLen = (int)need;
    h = m_outVideo;
    if (passthrough) h.eFormat = (codecV == FgCodec_H265) ? FgVF_H265 : FgVF_H264;
    else             h.eFormat = FgVF_YUY2;
    h.iWidth  = f->w ? f->w : m_outVideo.iWidth;
    h.iHeight = f->h ? f->h : m_outVideo.iHeight;
    m_lastPopPtsUs.store(f->ptsUs, std::memory_order_relaxed);
    delete f;
    return 1;
}

int CVideoFileSource::FillAudio(BYTE *pBuffer, int &iBufferLen)
{
    /* 开麦切换点（首次交付 / 中断后恢复）：清掉停播期间积压的旧音频块，
     * 已播位置对齐到当前解码位置 —— 音频从"当前位置"开始送，此后以麦克风
     * 为主时钟。不区分这两者会导致第二次播放死锁：播放器关闭期间解码按
     * 墙钟继续前进，恢复交付时主时钟（已播位置）还停在关闭时刻，差距永不
     * 闭合 → 解码永久等待 → 画面卡死、无声。 */
    const ULONGLONG nowMs = GetTickCount64();
    const bool resumed = !m_micActive.exchange(true) ||
        (nowMs - m_lastAudioDeliveredMs.load(std::memory_order_relaxed)) > FG_MIC_RESUME_MS;
    if (resumed) {
        m_audioPend.clear(); m_audioPendPos = 0;
        m_qAudio.Clear();
        m_audioPlayedUs.store(m_lastDecodedAudioUs.load(std::memory_order_relaxed),
                              std::memory_order_relaxed);
    }
    m_lastAudioDeliveredMs.store(nowMs, std::memory_order_relaxed);
    /* 取数窗口（1ms）远小于解码块（AAC 一帧≈23ms）：一次 Pop 出的块在本窗
     * 装不下的部分缓存到 m_audioPend，下次续取——之前直接 delete 整块，
     * 每窗丢 ~95% 数据，声音碎裂。 */
    size_t have = m_audioPend.size() - m_audioPendPos;
    while (have < (size_t)iBufferLen) {
        FgAudioBlock *b = m_qAudio.Pop(0);
        if (b == nullptr) break;
        m_audioPend.insert(m_audioPend.end(), b->data.begin(), b->data.end());
        delete b;
        have = m_audioPend.size() - m_audioPendPos;
    }
    const size_t take = (std::min)(have, (size_t)iBufferLen);
    if (take == 0) { iBufferLen = 0; return 0; }
    memcpy(pBuffer, m_audioPend.data() + m_audioPendPos, take);
    m_audioPendPos += take;
    if (m_audioPendPos == m_audioPend.size()) { m_audioPend.clear(); m_audioPendPos = 0; }
    iBufferLen = (int)take;
    /* 主时钟推进：按真实交付的字节数换算内容时间（S16 交错） */
    m_audioPlayedUs.fetch_add((long long)take * FG_US_PER_SEC /
        ((long long)m_audioPara.iSamples * (long long)m_audioPara.iChannels * FG_BYTES_PER_SAMPLE),
        std::memory_order_relaxed);
    return 1;
}

int CVideoFileSource::CurPosMs()
{
    return (int)(m_lastPopPtsUs.load(std::memory_order_relaxed) / 1000);
}

void CVideoFileSource::SeekMs(int iMs)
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

int CVideoFileSource::StartPlay(const wchar_t *strURL)
{
    StopPlay();
    if (strURL != nullptr && strURL[0] != L'\0') m_strURL = strURL;
    if (m_strURL.empty()) {
        /* 从 ini 恢复上次选择 */
        wchar_t path[MAX_PATH], ini[MAX_PATH], last[MAX_PATH] = L"";
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        wcsncpy_s(ini, path, _TRUNCATE);
        wchar_t *slash = wcsrchr(ini, L'\\'); if (slash) *(slash + 1) = 0;
        wcscat_s(ini, L"PluginConfig\\VideoFileSource.ini");
        GetPrivateProfileStringW(L"Config", L"LastURL", L"", last, MAX_PATH, ini);
        if (last[0] != L'\0') m_strURL = last;
    }
    if (m_strURL.empty()) return 0;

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
    thread = std::thread(&CVideoFileSource::DecodeLoop, this);
    return 1;
}

int CVideoFileSource::StopPlay()
{
    quit = true;
    if (thread.joinable()) thread.join();
    CloseFile();
    m_qVideo.Clear(); m_qAudio.Clear();
    return 1;
}

/* ---- 插件导出 ---- */
static const GUID VideoFileSourceID =
{ 0x7b5a2d10, 0x9c3e, 0x4f6a, { 0xa1, 0x2b, 0x3c, 0x4d, 0x5e, 0x6f, 0x70, 0x81 } };

extern "C" __declspec(dllexport) void* FgCreateInstance()
{ return (void*)new CVideoFileSource(); }

extern "C" __declspec(dllexport) int FgGetPluginBaseInfo(CFgPluginInfo &info)
{
    memset(&info, 0, sizeof(info));
    info.m_PluginID  = VideoFileSourceID;
    info.m_eMainType = Fg_Complex | Fg_VS | Fg_AS;
    wcscpy_s(info.m_strName, _T("视频文件源"));
    wcscpy_s(info.m_strICON, _T(""));
    return 1;
}
