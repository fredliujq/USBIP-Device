/*
 * VideoDecoder.cpp - FFmpeg SDK video file decoder (-> YUY2 frames).
 */
#include "VideoDecoder.h"
#include "frame_source.h"   // VCAM_VIDEO_INFO / VCAM_API（视频文件探测的 C 接口）

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/imgutils.h>
#include <libavutil/error.h>
#include <libavutil/samplefmt.h>
#include <libavutil/channel_layout.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>
}

#include <atomic>
#include <cstring>
#include <deque>
#include <mutex>
#include <vector>

struct VideoDecoder::Impl {
    AVFormatContext* fmt   = nullptr;
    AVCodecContext*  codecCtx = nullptr;
    const AVCodec*   codec = nullptr;
    AVFrame*         frame = nullptr;
    AVPacket*       pkt   = nullptr;
    SwsContext*      sws   = nullptr;

    int streamIdx = -1;
    int width  = 0;
    int height = 0;
    double fps  = 0.0;
    std::string codecName;

    // 播放列表支持（见 VideoDecoder.h 的 setFileLoop / takeEof）：
    //   fileLoop = true （默认）—— 单文件循环：读到末尾自己 seek 回 0，行为与以前一致；
    //   fileLoop = false        —— 交给上层：读到末尾返回 0 并置起 eof 标记，
    //                              由 MediaPipeline 切到播放列表的下一个文件。
    bool fileLoop = true;
    bool eof      = false;

    // sws destination (YUYV422 == YUY2 byte layout).
    std::vector<uint8_t> dst;
    std::vector<uint8_t> dstData;
    uint8_t* dstPtrs[4] = { nullptr, nullptr, nullptr, nullptr };
    int      dstLines[4] = { 0, 0, 0, 0 };

    // NV12 输出（UVC NV12 格式用）：与上面的 YUY2 输出并存，open() 里按需建立。
    SwsContext* swsNv12     = nullptr;
    uint8_t*    nv12Ptrs[4] = { nullptr, nullptr, nullptr, nullptr };
    int         nv12Lines[4] = { 0, 0, 0, 0 };

    // ---- 音频（可选）：与视频共用同一个 fmt / av_read_frame 循环 ----
    // 音频包在视频读取循环里就地解码并重采样成 S16 交错，累积在环形缓冲里，
    // 由 readAudio() 取走。这就是"一次打开、一个解码"：音视频同源。
    int   audioStreamIdx = -1;
    int   audioOutRate = 48000;
    int   audioOutCh   = 2;
    AVCodecContext* audioCtx   = nullptr;
    SwrContext*     audioSwr   = nullptr;
    AVFrame*        audioFrame = nullptr;

    // ---- 音频 PCM 环形缓冲（单消费者 = 音频推流线程；生产者 = 持 im.lock 的
    //      解码路径）----
    // 为什么必须无锁消费：转码负载下视频线程每帧持 im.lock 几十毫秒，音频
    // 线程若每 1ms 取数都等这把锁，会被卡出大段静音（一顿一顿）、播放头推进
    // 慢于墙钟（声音持续落后几秒）。改为：生产者持锁写入并发布写位置；
    // 消费者【不拿锁】按快照读取 —— 常规路径完全不与视频线程接触。
    std::vector<uint8_t> audioRing;          // 定长环形缓冲（open 时按 2 秒分配）
    size_t audioCap = 0;                     // 环容量（字节）
    size_t ringHead = 0;                     // 写位置（仅生产者，持 im.lock 访问）
    std::atomic<size_t> headPub{0};          // 写位置发布（release）
    std::atomic<size_t> tailPub{0};          // 读位置发布（消费者 release）
    std::vector<uint8_t> audioTmp;           // swr 输出中转（锁内）
    size_t audioDropped = 0;                 // 环满丢弃的字节（诊断）

    size_t ringUsedBytes(size_t head, size_t tail) const
    {
        return (head >= tail) ? head - tail : head + audioCap - tail;
    }
    // 生产者（持 im.lock）：写入 PCM；环满丢样本（2 秒缓冲下不应发生）。
    void ringWrite(const uint8_t* data, size_t n)
    {
        if (audioCap == 0 || n == 0)
            return;
        const size_t tail = tailPub.load(std::memory_order_acquire);
        const size_t used = ringUsedBytes(ringHead, tail);
        if (audioCap - used < n) {
            audioDropped += n;
            return;
        }
        /* 【整段拷贝，最多绕回一次】原来是逐字节 for 循环：一个音频包几千字节、
         * 每秒几十个包，纯浪费 CPU（读侧 readAudio 早就是分段 memcpy 了）。 */
        const size_t first = (audioCap - ringHead < n) ? (audioCap - ringHead) : n;
        std::memcpy(audioRing.data() + ringHead, data, first);
        if (n > first)
            std::memcpy(audioRing.data(), data + first, n - first);
        size_t h = ringHead + n;
        if (h >= audioCap) h -= audioCap;      /* n <= audioCap（上面已判过剩余空间） */
        ringHead = h;
        headPub.store(h, std::memory_order_release);
    }
    // 消费者：前移读位置（无锁）。n < audioCap（一次取数远小于 2 秒缓冲），
    // 故最多绕一圈，无需取模（原来的 % 在 audioCap==0 时还会除零）。
    void ringConsume(size_t n)
    {
        if (audioCap == 0 || n == 0)
            return;
        size_t t = tailPub.load(std::memory_order_relaxed) + n;
        if (t >= audioCap) t -= audioCap;
        tailPub.store(t, std::memory_order_release);
    }

    /* 音视频流起始 PTS 对齐（见 readAudio 的 startAligned 块）：以视频流为基准，
     * 音频流 start_time 相对它的偏移（µs）。MV 等文件两条流常差几百毫秒，按
     * 包顺序播放会带出固定的 A/V 偏移 —— 音频早起先丢弃，晚起先补静音。 */
    long long audioStartOffsetUs = 0;
    bool      startAligned       = false;
    size_t    diagStarved = 0;           // 自上次诊断快照以来的欠载次数

    // 把一个音频包解成 PCM（S16 交错）写入环形缓冲。失败忽略。
    // 【必须在持有 im.lock 的调用方里跑】（fmt/codecCtx 共享）。
    void decodeAudio(AVPacket* p)
    {
        if (audioCtx == nullptr || audioSwr == nullptr || audioFrame == nullptr)
            return;
        if (avcodec_send_packet(audioCtx, p) < 0)
            return;
        while (true) {
            int r = avcodec_receive_frame(audioCtx, audioFrame);
            if (r < 0)
                break;
            int outSamples = swr_get_out_samples(audioSwr, audioFrame->nb_samples);
            if (outSamples > 0) {
                audioTmp.resize((size_t)outSamples * (size_t)audioOutCh * 2u);
                uint8_t* outPtr[1] = { audioTmp.data() };
                int n = swr_convert(audioSwr, (uint8_t**)outPtr, outSamples,
                                    (const uint8_t**)audioFrame->data, audioFrame->nb_samples);
                if (n > 0)
                    ringWrite(audioTmp.data(), (size_t)n * (size_t)audioOutCh * 2u);
            }
            av_frame_unref(audioFrame);
        }
    }

    // ---- 读前缓冲：音频要独立于视频节奏持续供给（否则一帧解码超 33ms 就 underrun
    //      出杂音）。为音频取包时遇到的【视频包】先入队，视频读取优先消费这里。
    //      视频/音频都延迟同样的缓冲深度，因此仍来自同一读取位置、保持同步。
    std::deque<AVPacket*> vq;        // 暂存的视频包
    bool feedEof = false;            // 读前缓冲到过 EOF（不再喂）
    // 音频线程（麦克风取数）与视频线程（源引擎产帧）并发访问同一解码器，必须串行化
    std::mutex lock;

    // 一直读到音频缓冲够 need 字节（或 EOF / 上限）。遇到视频包入队不丢。
    // 【必须在持有 im.lock 的调用方里跑】。
    void feedAudio(size_t need)
    {
        if (audioStreamIdx < 0 || fmt == nullptr || feedEof)
            return;
        int guard = 0;
        int audioPackets = 0;
        while (ringUsedBytes(ringHead, tailPub.load(std::memory_order_acquire)) < need
               && guard++ < 4096) {
            int r = av_read_frame(fmt, pkt);
            if (r < 0) { feedEof = true; break; }        // EOF 交给视频路径处理（切文件/回绕）
            if (pkt->stream_index == audioStreamIdx) {
                decodeAudio(pkt);
                ++audioPackets;
            } else if (pkt->stream_index == streamIdx) {
                vq.push_back(av_packet_clone(pkt));       // 视频包入队，不丢
            }
            av_packet_unref(pkt);
        }
        // 音频流耗尽检测：读了 4096 个包仍没有一个音频包、缓冲也没填够 ——
        // 本文件的音轨已经到头（音轨比视频短很常见）。置 feedEof 停止空转：
        // 否则每 1ms 都把后续视频包读进 vq（内存持续暴涨），缓冲永远填不满。
        // 回绕后音频由视频读取循环就地解码补回（见 readFrameTo）。
        if (guard > 0 && audioPackets == 0
            && ringUsedBytes(ringHead, tailPub.load(std::memory_order_acquire)) < need)
            feedEof = true;
    }

    void freeAll() {
        if (sws)       { sws_freeContext(sws);       sws = nullptr; }
        if (frame)     { av_frame_free(&frame);      frame = nullptr; }
        if (pkt)       { av_packet_free(&pkt);       pkt = nullptr; }
        if (codecCtx)  { avcodec_free_context(&codecCtx); codecCtx = nullptr; }
        if (fmt)       { avformat_close_input(&fmt); fmt = nullptr; }
        codec = nullptr;
        streamIdx = -1; width = 0; height = 0; fps = 0.0;
        codecName.clear();
        dst.clear(); dstData.clear();
        if (dstPtrs[0]) {
            av_freep(&dstPtrs[0]);
            for (int i = 0; i < 4; i++) { dstPtrs[i] = nullptr; dstLines[i] = 0; }
        }
        if (swsNv12) { sws_freeContext(swsNv12); swsNv12 = nullptr; }
        if (nv12Ptrs[0]) {
            av_freep(&nv12Ptrs[0]);
            for (int i = 0; i < 4; i++) { nv12Ptrs[i] = nullptr; nv12Lines[i] = 0; }
        }
        // 音频
        if (audioSwr)   { swr_free(&audioSwr); audioSwr = nullptr; }
        if (audioCtx)   { avcodec_free_context(&audioCtx); audioCtx = nullptr; }
        if (audioFrame) { av_frame_free(&audioFrame); audioFrame = nullptr; }
        audioStreamIdx = -1;
        ringHead = 0;
        headPub.store(0);
        tailPub.store(0);
        audioDropped = 0;
        startAligned = false;
        for (AVPacket* q : vq) av_packet_free(&q);
        vq.clear();
        feedEof = false;
    }
};

VideoDecoder::VideoDecoder() : m_pimpl(new Impl()) {}

VideoDecoder::~VideoDecoder()
{
    if (m_pimpl) {
        m_pimpl->freeAll();
        delete m_pimpl;
        m_pimpl = nullptr;
    }
}

bool VideoDecoder::open(const std::string& path)
{
    if (!m_pimpl || path.empty())
        return false;

    Impl& im = *m_pimpl;
    im.freeAll();

    // Open input.
    if (avformat_open_input(&im.fmt, path.c_str(), nullptr, nullptr) < 0)
        return false;
    if (avformat_find_stream_info(im.fmt, nullptr) < 0) {
        im.freeAll();
        return false;
    }

    // Find the first video stream.
    for (unsigned i = 0; i < im.fmt->nb_streams; i++) {
        AVStream* st = im.fmt->streams[i];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            im.streamIdx = (int)i;
            break;
        }
    }
    if (im.streamIdx < 0) {
        im.freeAll();
        return false;
    }

    AVStream* st = im.fmt->streams[im.streamIdx];
    im.codec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!im.codec) {
        im.freeAll();
        return false;
    }
    im.codecName = im.codec->name ? im.codec->name : "";
    im.codecCtx = avcodec_alloc_context3(im.codec);
    if (!im.codecCtx) {
        im.freeAll();
        return false;
    }
    if (avcodec_parameters_to_context(im.codecCtx, st->codecpar) < 0) {
        im.freeAll();
        return false;
    }
    if (avcodec_open2(im.codecCtx, im.codec, nullptr) < 0) {
        im.freeAll();
        return false;
    }

    im.width  = im.codecCtx->width;
    im.height = im.codecCtx->height;
    if (im.width <= 0 || im.height <= 0) {
        im.freeAll();
        return false;
    }
    // FPS from stream time_base or guess.
    if (st->avg_frame_rate.num > 0 && st->avg_frame_rate.den > 0)
        im.fps = (double)st->avg_frame_rate.num / st->avg_frame_rate.den;
    else if (im.codecCtx->framerate.num > 0 && im.codecCtx->framerate.den > 0)
        im.fps = (double)im.codecCtx->framerate.num / im.codecCtx->framerate.den;

    im.frame = av_frame_alloc();
    im.pkt   = av_packet_alloc();
    if (!im.frame || !im.pkt) {
        im.freeAll();
        return false;
    }

    // sws: decode output -> YUYV422 (YUY2 layout).
    im.sws = sws_getContext(im.width, im.height, im.codecCtx->pix_fmt,
                            im.width, im.height, AV_PIX_FMT_YUYV422,
                            SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!im.sws) {
        im.freeAll();
        return false;
    }
    // Allocate the YUYV422 output using FFmpeg's real (possibly padded)
    // linesize. Using width*2 blindly would misalign rows for widths whose
    // aligned stride differs from width*2 (e.g. 1440 wide), causing a visual
    // row offset. av_image_alloc fills dstLines with the correct stride.
    if (av_image_alloc(im.dstPtrs, im.dstLines, im.width, im.height,
                       AV_PIX_FMT_YUYV422, 32) < 0) {
        im.freeAll();
        return false;
    }

    // NV12 输出通道（UVC NV12 格式）：同样把行对齐交给 av_image_alloc。
    im.swsNv12 = sws_getContext(im.width, im.height, im.codecCtx->pix_fmt,
                                im.width, im.height, AV_PIX_FMT_NV12,
                                SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!im.swsNv12) {
        im.freeAll();
        return false;
    }
    if (av_image_alloc(im.nv12Ptrs, im.nv12Lines, im.width, im.height,
                       AV_PIX_FMT_NV12, 32) < 0) {
        im.freeAll();
        return false;
    }

    // ---- 音频（可选）：同一个 fmt，在视频读取循环里顺带解音频 ----
    // 失败只表示"没有音频"，不影响视频（audioStreamIdx 保持 -1）。
    if (m_audioRate > 0) {
        im.audioOutRate = m_audioRate > 0 ? m_audioRate : 48000;
        im.audioOutCh   = m_audioCh > 0 ? m_audioCh : 2;
        const AVCodec* acodec = nullptr;
        im.audioStreamIdx = av_find_best_stream(im.fmt, AVMEDIA_TYPE_AUDIO, -1, -1, &acodec, 0);
        if (im.audioStreamIdx >= 0 && acodec != nullptr) {
            im.audioCtx   = avcodec_alloc_context3(acodec);
            im.audioFrame = av_frame_alloc();
            bool ok = im.audioCtx != nullptr && im.audioFrame != nullptr &&
                      avcodec_parameters_to_context(
                          im.audioCtx, im.fmt->streams[im.audioStreamIdx]->codecpar) >= 0 &&
                      avcodec_open2(im.audioCtx, acodec, nullptr) >= 0;
            if (ok) {
                AVChannelLayout outLayout;
                av_channel_layout_default(&outLayout, im.audioOutCh);
                ok = swr_alloc_set_opts2(&im.audioSwr, &outLayout, AV_SAMPLE_FMT_S16,
                                         im.audioOutRate,
                                         &im.audioCtx->ch_layout, im.audioCtx->sample_fmt,
                                         im.audioCtx->sample_rate, 0, nullptr) >= 0 &&
                     swr_init(im.audioSwr) >= 0;
            }
            if (!ok) {
                if (im.audioSwr) swr_free(&im.audioSwr);
                if (im.audioCtx) avcodec_free_context(&im.audioCtx);
                im.audioStreamIdx = -1;      // 音频不可用：退化为纯视频
            }
            if (im.audioStreamIdx >= 0) {
                // 环形缓冲容量 2 秒：常规下消费端 400ms 才补一次料，
                // 2 秒余量保证生产者永不溢出、消费者永不碰锁。
                im.audioCap = (size_t)im.audioOutRate * (size_t)im.audioOutCh * 2u * 2u;
                im.audioRing.assign(im.audioCap, 0);
                im.ringHead = 0;
                im.headPub.store(0);
                im.tailPub.store(0);
            }
        }
    }

    // 音视频流起始 PTS 偏移（µs，音频相对视频）。两条流 start_time 常差几百毫秒
    // （封装 / edit list / 音频 priming），不按 PTS 对齐的话这个差就是固定的
    // A/V 偏移（实测：带字幕的 MV 声音落后几百毫秒）。取不到 start_time 按 0。
    {
        const AVStream* vs = (im.streamIdx >= 0) ? im.fmt->streams[im.streamIdx] : nullptr;
        const AVStream* as = (im.audioStreamIdx >= 0) ? im.fmt->streams[im.audioStreamIdx] : nullptr;
        int64_t vst = (vs && vs->start_time != AV_NOPTS_VALUE) ? vs->start_time
                    : (im.fmt->start_time != AV_NOPTS_VALUE ? im.fmt->start_time : 0);
        int64_t ast = (as && as->start_time != AV_NOPTS_VALUE) ? as->start_time
                    : (im.fmt->start_time != AV_NOPTS_VALUE ? im.fmt->start_time : 0);
        long long vUs = vs ? av_rescale_q(vst, vs->time_base, AVRational{1, 1000000}) : 0;
        long long aUs = as ? av_rescale_q(ast, as->time_base, AVRational{1, 1000000}) : 0;
        im.audioStartOffsetUs = aUs - vUs;
        im.startAligned = false;             // 首次 readAudio 时生效
    }

    return true;
}

void VideoDecoder::close()
{
    if (m_pimpl)
        m_pimpl->freeAll();
}

int VideoDecoder::width() const
{
    return m_pimpl ? m_pimpl->width : 0;
}
int VideoDecoder::height() const
{
    return m_pimpl ? m_pimpl->height : 0;
}
double VideoDecoder::fps() const
{
    return m_pimpl ? m_pimpl->fps : 0.0;
}
std::string VideoDecoder::codecName() const
{
    return m_pimpl ? m_pimpl->codecName : std::string();
}

int VideoDecoder::colorRange() const
{
    if (!m_pimpl || !m_pimpl->codecCtx) return -1;
    const int v = m_pimpl->codecCtx->color_range;
    return (v == AVCOL_RANGE_UNSPECIFIED) ? -1 : v;
}
int VideoDecoder::colorSpace() const
{
    if (!m_pimpl || !m_pimpl->codecCtx) return -1;
    const int v = m_pimpl->codecCtx->colorspace;
    return (v == AVCOL_SPC_UNSPECIFIED) ? -1 : v;
}
int VideoDecoder::colorPrimaries() const
{
    if (!m_pimpl || !m_pimpl->codecCtx) return -1;
    const int v = m_pimpl->codecCtx->color_primaries;
    return (v == AVCOL_PRI_UNSPECIFIED) ? -1 : v;
}
int VideoDecoder::colorTrc() const
{
    if (!m_pimpl || !m_pimpl->codecCtx) return -1;
    const int v = m_pimpl->codecCtx->color_trc;
    return (v == AVCOL_TRC_UNSPECIFIED) ? -1 : v;
}

bool VideoDecoder::rewind()
{
    if (!m_pimpl || !m_pimpl->fmt || !m_pimpl->codecCtx)
        return false;
    Impl& im = *m_pimpl;
    avcodec_flush_buffers(im.codecCtx);
    int r = av_seek_frame(im.fmt, im.streamIdx, 0, AVSEEK_FLAG_BACKWARD);
    avcodec_flush_buffers(im.codecCtx);
    im.eof = false;
    return r >= 0;
}

void VideoDecoder::setFileLoop(bool on)
{
    if (m_pimpl)
        m_pimpl->fileLoop = on;
}

bool VideoDecoder::takeEof()
{
    if (!m_pimpl)
        return false;
    const bool v = m_pimpl->eof;
    m_pimpl->eof = false;
    return v;
}

// 取帧的共用实现：nv12=false 输出 YUY2(W*H*2)；nv12=true 输出 NV12(W*H*3/2)。
size_t VideoDecoder::readFrameTo(uint8_t* out, size_t cap, bool nv12)
{
    if (!m_pimpl || !m_pimpl->codecCtx || !m_pimpl->frame || !m_pimpl->pkt)
        return 0;
    Impl& im = *m_pimpl;
    std::lock_guard<std::mutex> lk(im.lock);   // 视频/音频线程串行化
    const size_t need = nv12 ? ((size_t)im.width * im.height * 3 / 2)
                             : ((size_t)im.width * im.height * 2);
    if (!out || cap < need)
        return 0;
    SwsContext* swsCtx = nv12 ? im.swsNv12 : im.sws;
    if (!swsCtx) return 0;

    while (true) {
        // 1) Drain any frames already sitting in the decoder (HEVC reorders
        //    B-frames, so one packet can produce 0..N output frames and the
        //    input buffer can fill up). If we only receive once and then read
        //    the next packet, avcodec_send_packet returns EAGAIN forever and
        //    we spin until av_read_frame hits EOF -> rewind -> looping a few
        //    frames. So: receive first, and send only when the decoder wants
        //    more input.
        int rec = avcodec_receive_frame(im.codecCtx, im.frame);
        if (rec >= 0) {
            if (nv12) {
                sws_scale(swsCtx, im.frame->data, im.frame->linesize, 0, im.height,
                          im.nv12Ptrs, im.nv12Lines);
                // 平面 0 = Y（每行 width 字节，height 行）
                // 平面 1 = 交织 UV（每行 width 字节，height/2 行）
                const int yBytes  = im.width;
                const int uvBytes = im.width;
                for (int y = 0; y < im.height; y++)
                    std::memcpy(out + (size_t)y * yBytes,
                                im.nv12Ptrs[0] + (size_t)y * im.nv12Lines[0], (size_t)yBytes);
                uint8_t* uv = out + (size_t)im.width * im.height;
                for (int y = 0; y < im.height / 2; y++)
                    std::memcpy(uv + (size_t)y * uvBytes,
                                im.nv12Ptrs[1] + (size_t)y * im.nv12Lines[1], (size_t)uvBytes);
            } else {
                sws_scale(swsCtx, im.frame->data, im.frame->linesize, 0, im.height,
                          im.dstPtrs, im.dstLines);
                const uint8_t* src = im.dstPtrs[0];
                const int rowBytes = im.width * 2;
                for (int y = 0; y < im.height; y++) {
                    std::memcpy(out + (size_t)y * rowBytes, src, (size_t)rowBytes);
                    src += im.dstLines[0];
                }
            }
            av_frame_unref(im.frame);
            return need;
        }
        if (rec != AVERROR(EAGAIN)) {
            // A real decode error (not "need more input"). Flush to recover.
            avcodec_flush_buffers(im.codecCtx);
            return 0;
        }

        // 2) Decoder wants more input: 先消费"音频取包时缓冲的视频包"，再读文件。
        if (!im.vq.empty()) {
            AVPacket* q = im.vq.front();
            im.vq.pop_front();
            av_packet_move_ref(im.pkt, q);
            av_packet_free(&q);
            avcodec_send_packet(im.codecCtx, im.pkt);
            av_packet_unref(im.pkt);
            continue;                        // 回去 receive_frame
        }
        int r = av_read_frame(im.fmt, im.pkt);
        if (r < 0) {
            if (r == AVERROR_EOF) {
                if (!im.fileLoop) {
                    // 播放列表模式：本文件播完，不回绕，把 EOF 交给上层去换下一个文件
                    im.eof = true;
                    return 0;
                }
                // EOF: rewind and keep looping.
                avcodec_flush_buffers(im.codecCtx);
                av_seek_frame(im.fmt, im.streamIdx, 0, AVSEEK_FLAG_BACKWARD);
                avcodec_flush_buffers(im.codecCtx);
            } else {
                return 0;
            }
        } else if (im.pkt->stream_index == im.streamIdx) {
            int send = avcodec_send_packet(im.codecCtx, im.pkt);
            (void)send; // EAGAIN can't happen here since we just drained
        } else if (im.audioStreamIdx >= 0 && im.pkt->stream_index == im.audioStreamIdx) {
            im.decodeAudio(im.pkt);     // 同一个读取循环里顺带解音频（音视频同源）
        }
        av_packet_unref(im.pkt);
        // Loop back: try receive again (now either a buffered frame or EAGAIN
        // -> read the next packet, etc.)
    }
}

size_t VideoDecoder::readFrame(uint8_t* yuy2, size_t cap)
{
    return readFrameTo(yuy2, cap, false);
}

size_t VideoDecoder::readFrameNV12(uint8_t* nv12, size_t cap)
{
    return readFrameTo(nv12, cap, true);
}

// ---- 音频（可选）----
void VideoDecoder::enableAudio(int rate, int channels)
{
    m_audioRate = rate > 0 ? rate : 48000;   // >0 才启用
    m_audioCh   = channels > 0 ? channels : 2;
}

bool VideoDecoder::hasAudio() const
{
    return m_pimpl != nullptr && m_pimpl->audioStreamIdx >= 0;
}

size_t VideoDecoder::readAudio(uint8_t* dst, size_t bytes)
{
    if (m_pimpl == nullptr || dst == nullptr || bytes == 0)
        return 0;
    Impl& im = *m_pimpl;
    if (im.audioStreamIdx < 0 || im.audioCap == 0)
        return 0;                            // 没有音频

    const size_t bps = (size_t)im.audioOutRate * (size_t)im.audioOutCh * 2u;

    // ---- 音视频流起始 PTS 对齐（一次）：见 Impl::audioStartOffsetUs 注释 ----
    if (!im.startAligned && bps > 0) {
        im.startAligned = true;
        if (im.audioStartOffsetUs > 0) {
            // 音频流起始晚于视频流：先给等长的静音（本次调用内），缓冲不动 ——
            // 音频内容从它的 start_time 才开始，与视频对齐。
            const size_t pad = (size_t)std::min<long long>(
                im.audioStartOffsetUs * (long long)bps / 1000000LL, (long long)bytes);
            std::memset(dst, 0, pad);
            return pad;
        }
        if (im.audioStartOffsetUs < 0) {
            // 音频流起始早于视频流：把多出的部分从缓冲前端丢掉（丢 1 秒封顶）
            const size_t drop = (size_t)std::min<long long>(
                -(long long)im.audioStartOffsetUs * (long long)bps / 1000000LL, (long long)bps);
            {
                std::lock_guard<std::mutex> lk(im.lock);
                im.feedAudio(drop + bytes + bps * 2 / 5);
                const size_t head = im.headPub.load(std::memory_order_acquire);
                const size_t avail = im.ringUsedBytes(
                    head, im.tailPub.load(std::memory_order_relaxed));
                im.ringConsume(avail < drop ? avail : drop);
            }
        }
    }

    // 无锁消费：读位置到写位置快照之间是本消费者独占的（生产者只在快照之后
    // 追加）。缓冲不足才拿 im.lock 补料 —— 400ms 水位下很少发生，转码负载
    // 下音频线程的常规路径完全不等视频线程的锁。
    size_t head = im.headPub.load(std::memory_order_acquire);
    size_t tail = im.tailPub.load(std::memory_order_relaxed);
    size_t avail = im.ringUsedBytes(head, tail);
    // 【消费端永不拿锁、永不喂料】——补料全部由视频线程每帧做一次
    // （audioFeedIfLow）。音频推流线程的 1ms 节拍不容被打断。

    const size_t n = avail < bytes ? avail : bytes;
    size_t t = tail;
    size_t left = n;
    size_t off = 0;
    while (left > 0) {
        const size_t chunk = (t + left <= im.audioCap) ? left : im.audioCap - t;
        std::memcpy(dst + off, im.audioRing.data() + t, chunk);
        off += chunk;
        t += chunk;
        if (t == im.audioCap) t = 0;
        left -= chunk;
    }
    if (n > 0)
        im.ringConsume(n);
    if (n < bytes)
        ++im.diagStarved;                 // 欠载（供诊断）
    return n;
}

bool VideoDecoder::audioDiag(size_t* buffered, size_t* starved, bool* eof,
                             long long* startOffsetUs){
    if (!m_pimpl || m_pimpl->audioStreamIdx < 0)
        return false;
    Impl& im = *m_pimpl;
    const size_t head = im.headPub.load(std::memory_order_acquire);
    const size_t tail = im.tailPub.load(std::memory_order_relaxed);
    if (buffered)      *buffered = im.ringUsedBytes(head, tail);
    if (starved)       *starved = im.diagStarved;
    if (eof)           *eof = im.feedEof;
    if (startOffsetUs) *startOffsetUs = im.audioStartOffsetUs;
    im.diagStarved = 0;
    return true;
}

// 视频线程每产一帧调用一次：缓冲低于 400ms 水位才实际读包解码（feedAudio
// 内部水位判断，够就直接返回，开销一次原子读）。见 VideoDecoder.h 注释。
void VideoDecoder::audioFeedIfLow()
{
    if (!m_pimpl || m_pimpl->audioStreamIdx < 0 || m_pimpl->audioCap == 0)
        return;
    Impl& im = *m_pimpl;
    const size_t bps = (size_t)im.audioOutRate * (size_t)im.audioOutCh * 2u;
    if (bps == 0)
        return;
    std::lock_guard<std::mutex> lk(im.lock);
    im.feedAudio(bps * 2 / 5);
}

// ---------------------------------------------------------------------------
// 视频文件探测（C 接口，见 frame_source.h 的说明）
//
// 为什么必须有这层：调用方以前直接 `VideoDecoder dec;`
// 自己构造/析构这个 DLL 导出的 C++ 类，而本工程用静态 CRT（Debug /MTd、
// Release /MT）——每个模块各一套堆，跨模块的 C++ 对象/STL 成员释放会命中
// debug_heap.cpp:996 `_acrt_first_block == header`（Debug 必炸，Release 只是
// 因为都落在同一个进程堆才没暴露）。
// 现在把解码器的构造/析构留在库内，调用方只拿 POD 结果，彻底消除跨模块对象。
// ---------------------------------------------------------------------------
namespace {
// 探测文件的音频流（供"添加摄像头"：是否有音轨 + 真实采样率/声道）。
// 独立于视频解码：只打开容器扫一遍流类型，不解码。探测是一次性操作（选文件时），
// 多开一次容器的开销可忽略。取【第一个】音频流的参数。没有音频流时 has=false、
// rate/channels 填 0。打不开文件同样返回 false（参数原样为 0）。
bool ProbeAudioStream(const char* utf8Path, bool* has, int* rate, int* channels)
{
    if (has)      *has = false;
    if (rate)     *rate = 0;
    if (channels) *channels = 0;
    AVFormatContext* fmt = nullptr;
    if (avformat_open_input(&fmt, utf8Path, nullptr, nullptr) != 0)
        return false;
    if (avformat_find_stream_info(fmt, nullptr) >= 0) {
        for (unsigned i = 0; i < fmt->nb_streams; ++i) {
            const AVStream* st = fmt->streams[i];
            if (st == nullptr || st->codecpar == nullptr ||
                st->codecpar->codec_type != AVMEDIA_TYPE_AUDIO)
                continue;
            if (has)      *has = true;
            if (rate)     *rate = st->codecpar->sample_rate;
            // FFmpeg 7：AVChannelLayout，不再有 codecpar->channels
            if (channels) *channels = st->codecpar->ch_layout.nb_channels;
            break;
        }
    }
    avformat_close_input(&fmt);
    return true;
}
} // namespace

extern "C" VCAM_API int frame_source_probe_video(const char* utf8Path, VCAM_VIDEO_INFO* out)
{
    if (utf8Path == nullptr || out == nullptr)
        return 0;
    std::memset(out, 0, sizeof(*out));

    if (utf8Path[0] == '\0')
        return 0;

    VideoDecoder dec;                       // 构造/析构都在本模块内
    if (!dec.open(std::string(utf8Path)))
        return 0;

    const int w = dec.width();
    const int h = dec.height();
    if (w <= 0 || h <= 0)
        return 0;

    out->width  = w;
    out->height = h;
    out->fps    = dec.fps();
    const std::string name = dec.codecName();
    std::strncpy(out->codec, name.c_str(), sizeof(out->codec) - 1);
    out->codec[sizeof(out->codec) - 1] = '\0';
    bool fHasAudio = false;
    int  fAudioRate = 0, fAudioCh = 0;
    ProbeAudioStream(utf8Path, &fHasAudio, &fAudioRate, &fAudioCh);
    out->hasAudio      = fHasAudio ? 1 : 0;
    out->audioRate     = fAudioRate;
    out->audioChannels = fAudioCh;
    return 1;
}
