/* mic_source.cpp —— 音频文件 → PCM（S16 交错）解码 + 循环播放（UsbipMic 库版）
 * 用 ffmpeg（avformat / avcodec / swresample），与摄像头/本地麦克风那条链路同一份库。
 * 实现与 MicDevice/mic_source.cpp 相同，仅符号加 UsbipMic 前缀 + 日志标签。 */
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libswresample/swresample.h>
#include <libavutil/samplefmt.h>
#include <libavutil/channel_layout.h>
}

#include <vector>
#include <string>

#include "mic_source.h"
#include "../SDK/Include/vcam_log.h"

struct UsbipMicSource {
    AVFormatContext *fmt;
    AVCodecContext  *dec;
    SwrContext      *swr;
    int              streamIdx;
    int              outRate;
    int              outCh;
    std::vector<unsigned char> pcm;
    size_t           pos;
    int              dead;      /* 不可恢复的错误/无法循环：调用方改推静音 */
    int              loops;

    UsbipMicSource() : fmt(NULL), dec(NULL), swr(NULL), streamIdx(-1),
                       outRate(48000), outCh(2), pos(0), dead(0), loops(0) {}
};

static std::string WideToUtf8(const wchar_t *w)
{
    std::string s;
    if (w == NULL) return s;
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (n <= 1) return s;
    s.resize((size_t)(n - 1));
    WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, NULL, NULL);
    return s;
}

/* 回到文件开头（循环播放）。失败返回 0。 */
static int SeekToStart(UsbipMicSource *s)
{
    if (s->fmt == NULL) return 0;
    /* stream_index=-1：时间戳单位为 AV_TIME_BASE，0 = 文件开头 */
    if (avformat_seek_file(s->fmt, -1, INT64_MIN, 0, INT64_MAX, 0) < 0) {
        if (av_seek_frame(s->fmt, -1, 0, AVSEEK_FLAG_BYTE) < 0) return 0;
    }
    if (s->dec != NULL) avcodec_flush_buffers(s->dec);
    s->loops++;
    return 1;
}

UsbipMicSource *UsbipMicSourceOpen(const wchar_t *path, int rate, int channels)
{
    if (path == NULL || path[0] == L'\0') return NULL;

    UsbipMicSource *s = new UsbipMicSource();
    s->outRate = rate > 0 ? rate : 48000;
    s->outCh   = channels > 0 ? channels : 2;

    std::string u8 = WideToUtf8(path);
    if (avformat_open_input(&s->fmt, u8.c_str(), NULL, NULL) != 0) {
        delete s;
        return NULL;
    }
    if (avformat_find_stream_info(s->fmt, NULL) < 0) {
        avformat_close_input(&s->fmt);
        delete s;
        return NULL;
    }
    const AVCodec *codec = NULL;
    s->streamIdx = av_find_best_stream(s->fmt, AVMEDIA_TYPE_AUDIO, -1, -1, &codec, 0);
    if (s->streamIdx < 0 || codec == NULL) {
        avformat_close_input(&s->fmt);
        delete s;
        return NULL;
    }
    s->dec = avcodec_alloc_context3(codec);
    if (s->dec == NULL ||
        avcodec_parameters_to_context(s->dec, s->fmt->streams[s->streamIdx]->codecpar) < 0 ||
        avcodec_open2(s->dec, codec, NULL) < 0) {
        if (s->dec) avcodec_free_context(&s->dec);
        avformat_close_input(&s->fmt);
        delete s;
        return NULL;
    }

    /* 注意：AV_CHANNEL_LAYOUT_STEREO / _MONO 是【花括号初始化宏】，
     * 不能用于三元表达式或赋值；用 av_channel_layout_default 按声道数取。 */
    AVChannelLayout outLayout;
    av_channel_layout_default(&outLayout, s->outCh);   /* 1=单声道，2=立体声 */
    if (swr_alloc_set_opts2(&s->swr,
                            &outLayout, AV_SAMPLE_FMT_S16, s->outRate,
                            &s->dec->ch_layout, s->dec->sample_fmt, s->dec->sample_rate,
                            0, NULL) < 0 || swr_init(s->swr) < 0) {
        if (s->swr) swr_free(&s->swr);
        avcodec_free_context(&s->dec);
        avformat_close_input(&s->fmt);
        delete s;
        return NULL;
    }

    VCamLogLine("[UsbipMic] 音源已打开：%ls → %dHz/%dch S16（源 %dHz/%dch）",
                path, s->outRate, s->outCh, s->dec->sample_rate, s->dec->ch_layout.nb_channels);
    return s;
}

/* 探测音频文件的原始参数：只开容器 + 读流信息，不解码 —— 比 Open 快得多，
 * 也不会因为解码器打不开而误判。 */
int UsbipMicSourceProbe(const wchar_t *path, int *rate, int *ch, int *bits)
{
    if (path == NULL || path[0] == L'\0') return 0;

    std::string u8 = WideToUtf8(path);
    AVFormatContext *fmt = NULL;
    if (avformat_open_input(&fmt, u8.c_str(), NULL, NULL) != 0) return 0;
    if (avformat_find_stream_info(fmt, NULL) < 0) { avformat_close_input(&fmt); return 0; }

    int idx = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    if (idx < 0) { avformat_close_input(&fmt); return 0; }

    const AVCodecParameters *par = fmt->streams[idx]->codecpar;
    if (rate != NULL) *rate = par->sample_rate;
    if (ch   != NULL) *ch   = par->ch_layout.nb_channels;
    if (bits != NULL) {
        int b = av_get_bytes_per_sample((AVSampleFormat)par->format);
        *bits = (b > 0) ? b * 8 : 0;
    }
    avformat_close_input(&fmt);
    return 1;
}

void UsbipMicSourceClose(UsbipMicSource *s)
{
    if (s == NULL) return;
    if (s->swr) swr_free(&s->swr);
    if (s->dec) avcodec_free_context(&s->dec);
    if (s->fmt) avformat_close_input(&s->fmt);
    delete s;
}

/* 解码一帧并追加到 pcm；返回是否拿到数据。到文件尾自动循环。 */
static int DecodeMore(UsbipMicSource *s)
{
    AVPacket *pkt = av_packet_alloc();
    AVFrame  *fr  = av_frame_alloc();
    int got = 0, tries = 0;

    if (pkt == NULL || fr == NULL) {
        if (pkt) av_packet_free(&pkt);
        if (fr)  av_frame_free(&fr);
        s->dead = 1;
        return 0;
    }

    while (!got && tries++ < 64) {
        int r = av_read_frame(s->fmt, pkt);
        if (r < 0) {                       /* EOF → 从头循环 */
            av_packet_unref(pkt);
            if (!SeekToStart(s)) { s->dead = 1; break; }
            continue;
        }
        if (pkt->stream_index != s->streamIdx) { av_packet_unref(pkt); continue; }

        r = avcodec_send_packet(s->dec, pkt);
        av_packet_unref(pkt);
        if (r < 0) continue;

        r = avcodec_receive_frame(s->dec, fr);
        if (r == 0) {
            int outSamples = swr_get_out_samples(s->swr, fr->nb_samples);
            if (outSamples > 0) {
                size_t need = (size_t)outSamples * (size_t)s->outCh * 2u;
                std::vector<unsigned char> tmp(need);
                unsigned char *outPtr[1] = { tmp.data() };
                int n = swr_convert(s->swr, (uint8_t **)outPtr, outSamples,
                                    (const uint8_t **)fr->data, fr->nb_samples);
                if (n > 0)
                    s->pcm.insert(s->pcm.end(), tmp.begin(),
                                  tmp.begin() + (size_t)n * (size_t)s->outCh * 2u);
            }
            got = 1;
        } else if (r != AVERROR(EAGAIN)) {
            /* 解码器到尾/出错：循环 */
            if (!SeekToStart(s)) { s->dead = 1; break; }
        }
    }

    av_packet_free(&pkt);
    av_frame_free(&fr);
    return got;
}

int UsbipMicSourceRead(UsbipMicSource *s, unsigned char *dst, int bytes)
{
    if (s == NULL || dst == NULL || bytes <= 0) return 0;
    if (s->dead) return 0;

    int guard = 0;
    while ((int)(s->pcm.size() - s->pos) < bytes && guard++ < 32) {
        if (!DecodeMore(s)) break;
    }

    size_t avail = s->pcm.size() - s->pos;
    int n = (avail < (size_t)bytes) ? (int)avail : bytes;
    if (n > 0) {
        memcpy(dst, s->pcm.data() + s->pos, (size_t)n);
        s->pos += (size_t)n;
    }
    if (n < bytes) memset(dst + n, 0, (size_t)(bytes - n));   /* 不足补静音 */

    /* 消费掉的大块前缀回收，避免缓冲无限增长 */
    if (s->pos > (1u << 20)) {
        s->pcm.erase(s->pcm.begin(), s->pcm.begin() + (long)s->pos);
        s->pos = 0;
    }
    return s->dead ? 0 : 1;
}
