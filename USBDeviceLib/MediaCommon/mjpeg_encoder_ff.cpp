/* mjpeg_encoder_ff.cpp —— FFmpeg libavcodec MJPEG 编码器实现
 * 移植自 VNewCam backend/src/engine/shared/MjpegEncoder.cpp（实测出图版） */
#include "mjpeg_encoder_ff.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/error.h>
#include <libswscale/swscale.h>
}

#include <cstring>
#include <cstdio>
#include <new>

struct Enc {
    AVCodecContext *ctx   = nullptr;
    AVFrame        *frame = nullptr;
    SwsContext     *sws   = nullptr;
    AVPacket       *pkt   = nullptr;   /* 复用避免逐帧分配 */
    long long       pts   = 0;
    unsigned long   W = 0, H = 0;
};

static void EncFreeAll(Enc &e)
{
    if (e.pkt)   { av_packet_free(&e.pkt);     e.pkt = nullptr; }
    if (e.sws)   { sws_freeContext(e.sws);     e.sws = nullptr; }
    if (e.frame) { av_frame_free(&e.frame);    e.frame = nullptr; }
    if (e.ctx)   { avcodec_free_context(&e.ctx); e.ctx = nullptr; }
    e.pts = 0;
}

extern "C" void *MjpegEncoderOpen(unsigned long W, unsigned long H, int quality)
{
    if (W == 0 || H == 0) return nullptr;

    Enc *e = new (std::nothrow) Enc();
    if (!e) return nullptr;

    const AVCodec *codec = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
    if (!codec) { delete e; return nullptr; }

    e->ctx = avcodec_alloc_context3(codec);
    if (!e->ctx) { delete e; return nullptr; }

    e->ctx->width  = (int)W;
    e->ctx->height = (int)H;
    e->ctx->time_base.num = 1;
    e->ctx->time_base.den = 30;
    /* FFmpeg 7.x：AV_PIX_FMT_YUVJ420P 已弃用，range 由 color_range 携带 */
    e->ctx->pix_fmt     = AV_PIX_FMT_YUV420P;
    e->ctx->color_range = AVCOL_RANGE_JPEG;

    /* quality 0..100 → 恒定量化 2..31（qmin=qmax；quality=95→q2） */
    int q = 2 + (100 - quality) * 9 / 100;
    if (q < 2)  q = 2;
    if (q > 31) q = 31;
    e->ctx->qmin = q;
    e->ctx->qmax = q;

    if (avcodec_open2(e->ctx, codec, nullptr) < 0) { EncFreeAll(*e); delete e; return nullptr; }
    e->W = W; e->H = H;

    e->frame = av_frame_alloc();
    if (!e->frame) { EncFreeAll(*e); delete e; return nullptr; }
    e->frame->format = e->ctx->pix_fmt;
    e->frame->width  = (int)W;
    e->frame->height = (int)H;
    if (av_frame_get_buffer(e->frame, 32) < 0) { EncFreeAll(*e); delete e; return nullptr; }

    /* YUYV422 → YUV420P（JPEG range 经 color_range 传递） */
    e->sws = sws_getContext((int)W, (int)H, AV_PIX_FMT_YUYV422,
                            (int)W, (int)H, AV_PIX_FMT_YUV420P,
                            SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!e->sws) { EncFreeAll(*e); delete e; return nullptr; }

    e->pkt = av_packet_alloc();
    if (!e->pkt) { EncFreeAll(*e); delete e; return nullptr; }

    return e;
}

extern "C" unsigned long MjpegEncoderEncode(void *enc, const unsigned char *yuy2,
                                            unsigned long yuy2Bytes,
                                            unsigned char *out, unsigned long outCap)
{
    Enc *e = (Enc *)enc;
    if (!e || !e->ctx || !e->frame || !e->sws || !e->pkt) return 0;
    if (!yuy2 || !out || outCap == 0) return 0;
    if ((unsigned long long)yuy2Bytes < (unsigned long long)e->W * e->H * 2ULL) return 0;

    /* YUYV422 → YUV420P 写入 frame */
    const unsigned char *srcData[1] = { yuy2 };
    const int            srcLines[1] = { (int)(e->W * 2) };
    sws_scale(e->sws, srcData, srcLines, 0, (int)e->H,
              e->frame->data, e->frame->linesize);

    e->frame->pts = e->pts++;

    av_packet_unref(e->pkt);
    if (av_new_packet(e->pkt, (int)outCap) < 0) return 0;

    if (avcodec_send_frame(e->ctx, e->frame) < 0) return 0;
    if (avcodec_receive_packet(e->ctx, e->pkt) < 0) return 0;

    if ((unsigned long)e->pkt->size > outCap) return 0;
    std::memcpy(out, e->pkt->data, (size_t)e->pkt->size);
    return (unsigned long)e->pkt->size;
}

extern "C" void MjpegEncoderClose(void *enc)
{
    Enc *e = (Enc *)enc;
    if (!e) return;
    EncFreeAll(*e);
    delete e;
}
