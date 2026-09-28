/* h264_encoder_ff.cpp —— FFmpeg libavcodec H.264 编码器实现
 *
 * 与 mjpeg_encoder_ff.cpp 同构（同样的句柄式 C 接口 / 同样的异常安全写法）：
 *   YUY2 --sws--> YUV420P --libx264--> Annex B H.264 访问单元
 *
 * 关键取舍：
 *  - preset=ultrafast + tune=zerolatency + max_b_frames=0 + thread_count=1
 *    → 一帧进一帧出（无编码延迟、无 B 帧重排），适合等时实时推流，
 *      也保证 H264EncoderEncode 不会因编码器缓冲而返回 0。
 *  - 不设置 AV_CODEC_FLAG_GLOBAL_HEADER → SPS/PPS 随每个 IDR 内联输出，
 *    主机端任意时刻起播都能立即解码（UVC 摄像头会反复被打开/关闭）。
 */
#include "h264_encoder_ff.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/error.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

#include <cstdio>
#include <cstring>
#include <new>

struct H264Enc {
    AVCodecContext *ctx   = nullptr;
    AVFrame        *frame = nullptr;
    SwsContext     *sws   = nullptr;
    AVPacket       *pkt   = nullptr;
    long long       pts   = 0;
    unsigned long   W = 0, H = 0;
};

static void H264EncFreeAll(H264Enc &e)
{
    if (e.pkt)   { av_packet_free(&e.pkt);     e.pkt = nullptr; }
    if (e.sws)   { sws_freeContext(e.sws);     e.sws = nullptr; }
    if (e.frame) { av_frame_free(&e.frame);    e.frame = nullptr; }
    if (e.ctx)   { avcodec_free_context(&e.ctx); e.ctx = nullptr; }
    e.pts = 0;
}

/* 自动码率：~0.125 bit/像素，钳到 [512kbps, 50Mbps]（与 uvc_tables.h 里
 * 帧描述符 dwMin/dwMaxBitRate 的估算口径保持一致）。 */
static unsigned long H264DefaultBitrate(unsigned long W, unsigned long H,
                                        unsigned long fps)
{
    unsigned long long br =
        (unsigned long long)W * (unsigned long long)H * (unsigned long long)fps / 8ULL;
    if (br < 512000ULL)   br = 512000ULL;
    if (br > 50000000ULL) br = 50000000ULL;
    return (unsigned long)br;
}

extern "C" void *H264EncoderOpen(unsigned long W, unsigned long H, unsigned long fps,
                                 unsigned long bitrateBps, unsigned long keyInterval,
                                 int quality)
{
    if (W == 0 || H == 0) return nullptr;
    if (fps == 0) fps = 30;

    H264Enc *e = new (std::nothrow) H264Enc();
    if (!e) return nullptr;

    /* H.264 编码器优先级：libx264（首选，Annex B + 低延迟可调）→ h264_mf
     * （Windows 自带 MediaFoundation 编码器，无第三方依赖时的兜底）。
     * 注意：绝不设置 AV_CODEC_FLAG_GLOBAL_HEADER，否则 SPS/PPS 只进
     * extradata，码流变成裸 slice，主机端拿到后无法起解码。 */
    const AVCodec *codec = avcodec_find_encoder(AV_CODEC_ID_H264);
    if (!codec) codec = avcodec_find_encoder_by_name("libx264");
    if (!codec) codec = avcodec_find_encoder_by_name("h264_mf");
    if (!codec) { delete e; return nullptr; }

    e->ctx = avcodec_alloc_context3(codec);
    if (!e->ctx) { delete e; return nullptr; }

    e->ctx->width  = (int)W;
    e->ctx->height = (int)H;
    e->ctx->time_base   = AVRational{ 1, (int)fps };
    e->ctx->framerate   = AVRational{ (int)fps, 1 };
    e->ctx->pix_fmt     = AV_PIX_FMT_YUV420P;
    e->ctx->profile     = FF_PROFILE_H264_MAIN;
    e->ctx->max_b_frames = 0;                  /* 无 B 帧：零重排延迟 */
    e->ctx->gop_size     = (int)((keyInterval != 0) ? keyInterval : (fps * 2));
    e->ctx->keyint_min   = (int)((keyInterval != 0) ? keyInterval : (fps * 2));
    e->ctx->thread_count = 1;                  /* 保证 send 一帧即可 receive 一帧 */
    e->ctx->flags       |= AV_CODEC_FLAG_LOW_DELAY;

    unsigned long br = (bitrateBps != 0) ? bitrateBps
                                         : H264DefaultBitrate(W, H, fps);
    e->ctx->bit_rate       = (int64_t)br;
    e->ctx->rc_max_rate    = (int64_t)br;
    e->ctx->rc_buffer_size = (int64_t)br;

    /* libx264 私有参数：低延迟 + 瞬时输出。对 h264_mf 这些选项不存在，
     * av_opt_set 会返回 ENOENT，忽略即可（不影响后续 open）。 */
    if (e->ctx->priv_data) {
        av_opt_set(e->ctx->priv_data, "preset", "ultrafast", 0);
        av_opt_set(e->ctx->priv_data, "tune", "zerolatency", 0);
        if (quality > 0) {
            char crf[16];
            if (quality > 51) quality = 51;
            _snprintf_s(crf, sizeof(crf), _TRUNCATE, "%d", quality);
            av_opt_set(e->ctx->priv_data, "crf", crf, 0);
        }
    }

    if (avcodec_open2(e->ctx, codec, nullptr) < 0) {
        H264EncFreeAll(*e); delete e; return nullptr;
    }
    e->W = W; e->H = H;

    e->frame = av_frame_alloc();
    if (!e->frame) { H264EncFreeAll(*e); delete e; return nullptr; }
    e->frame->format = e->ctx->pix_fmt;
    e->frame->width  = (int)W;
    e->frame->height = (int)H;
    if (av_frame_get_buffer(e->frame, 32) < 0) {
        H264EncFreeAll(*e); delete e; return nullptr;
    }

    /* YUYV422(YUY2) → YUV420P */
    e->sws = sws_getContext((int)W, (int)H, AV_PIX_FMT_YUYV422,
                            (int)W, (int)H, AV_PIX_FMT_YUV420P,
                            SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!e->sws) { H264EncFreeAll(*e); delete e; return nullptr; }

    e->pkt = av_packet_alloc();
    if (!e->pkt) { H264EncFreeAll(*e); delete e; return nullptr; }

    return e;
}

extern "C" unsigned long H264EncoderEncode(void *enc, const unsigned char *yuy2,
                                           unsigned long yuy2Bytes,
                                           unsigned char *out, unsigned long outCap,
                                           int forceKey)
{
    H264Enc *e = (H264Enc *)enc;
    if (!e || !e->ctx || !e->frame || !e->sws || !e->pkt) return 0;
    if (!yuy2 || !out || outCap == 0) return 0;
    if ((unsigned long long)yuy2Bytes < (unsigned long long)e->W * e->H * 2ULL) return 0;

    /* YUYV422 → YUV420P 写入 frame */
    const unsigned char *srcData[1]  = { yuy2 };
    const int            srcLines[1] = { (int)(e->W * 2) };
    sws_scale(e->sws, srcData, srcLines, 0, (int)e->H,
              e->frame->data, e->frame->linesize);

    e->frame->pts = e->pts++;
    if (forceKey) {
        e->frame->pict_type = AV_PICTURE_TYPE_I;   /* libx264 据此输出 IDR */
#ifdef AV_FRAME_FLAG_KEY
        e->frame->flags |= AV_FRAME_FLAG_KEY;
#endif
    } else {
        e->frame->pict_type = AV_PICTURE_TYPE_NONE;
    }

    av_packet_unref(e->pkt);
    if (av_new_packet(e->pkt, (int)outCap) < 0) return 0;

    if (avcodec_send_frame(e->ctx, e->frame) < 0) return 0;
    if (avcodec_receive_packet(e->ctx, e->pkt) < 0) return 0;

    if (e->pkt->size <= 0) return 0;
    if ((unsigned long)e->pkt->size > outCap) return 0;
    std::memcpy(out, e->pkt->data, (size_t)e->pkt->size);
    return (unsigned long)e->pkt->size;
}

extern "C" void H264EncoderClose(void *enc)
{
    H264Enc *e = (H264Enc *)enc;
    if (!e) return;
    H264EncFreeAll(*e);
    delete e;
}
