/*
 * MjpegEncoder.cpp - FFmpeg SDK MJPEG encoder (replaces hand-rolled JPEG).
 */
#include "MjpegEncoder.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/error.h>
#include <libswscale/swscale.h>
}

#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <cstdarg>
#include <ctime>
#include <chrono>

struct MjpegEncoder::Impl {
    const AVCodec*  codec = nullptr;
    AVCodecContext* ctx   = nullptr;
    AVFrame*        frame = nullptr;
    SwsContext*     sws   = nullptr;
    AVPacket*       pkt   = nullptr;  // reused to avoid per-frame allocation
    int64_t         pts   = 0;        // monotonically increasing timestamps

    int width  = 0;
    int height = 0;

    void freeAll() {
        if (pkt)   { av_packet_free(&pkt);   pkt = nullptr; }
        if (sws)   { sws_freeContext(sws);   sws = nullptr; }
        if (frame) { av_frame_free(&frame); frame = nullptr; }
        if (ctx)   { avcodec_free_context(&ctx); ctx = nullptr; }
        codec = nullptr;
        pts = 0;
    }
};

MjpegEncoder::MjpegEncoder() : m_pimpl(new Impl()) {}

MjpegEncoder::~MjpegEncoder()
{
    if (m_pimpl) {
        m_pimpl->freeAll();
        delete m_pimpl;
        m_pimpl = nullptr;
    }
}

bool MjpegEncoder::open(int width, int height, int quality)
{
    if (!m_pimpl)
        return false;
    if (width <= 0 || height <= 0)
        return false;

    Impl& im = *m_pimpl;
    im.freeAll();
    m_ready = false;   // open() 中途失败保持未打开，isOpen() 不再误报

    im.codec = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
    if (!im.codec)
        return false;

    im.ctx = avcodec_alloc_context3(im.codec);
    if (!im.ctx)
        return false;

    im.ctx->width  = width;
    im.ctx->height = height;
    im.ctx->time_base.num = 1;
    im.ctx->time_base.den = 30;
    // YUV420P + JPEG range (AVCOL_RANGE_JPEG). AV_PIX_FMT_YUVJ420P is
    // deprecated in FFmpeg 7.x; range is now carried by color_range.
    im.ctx->pix_fmt    = AV_PIX_FMT_YUV420P;
    im.ctx->color_range = AVCOL_RANGE_JPEG;

    // JPEG 质量：0..100 → 恒定量化值 qmin=qmax=n（越小越清晰）。
    // 【这个 FFmpeg build 只认 qmin/qmax】：priv_data 的 "q"、global_quality、
    // "qscale" 改了都不影响输出（实测过，只有 qmin/qmax 会变）。
    // 映射覆盖 JPEG 量化表的整个 1..31：Q=100→1、85→5、60→13、0→31。
    // 全工程共用这一个口径（参数清单见 MjpegEncoder.h；复合库也用它，不再自备一份）。
    int q = 1 + (100 - quality) * 30 / 100;
    if (q < 1)  q = 1;
    if (q > 31) q = 31;
    im.ctx->qmin = q;
    im.ctx->qmax = q;

    if (avcodec_open2(im.ctx, im.codec, nullptr) < 0) {
        im.freeAll();
        return false;
    }

    im.width  = width;
    im.height = height;

    // Allocate the AVFrame used as the swscale destination.
    im.frame = av_frame_alloc();
    if (!im.frame) {
        im.freeAll();
        return false;
    }
    im.frame->format = im.ctx->pix_fmt;
    im.frame->width  = width;
    im.frame->height = height;
    if (av_frame_get_buffer(im.frame, 32) < 0) {
        im.freeAll();
        return false;
    }

    // YUYV422 -> YUV420P converter (JPEG range is signalled via color_range).
    im.sws = sws_getContext(width, height, AV_PIX_FMT_YUYV422,
                            width, height, AV_PIX_FMT_YUV420P,
                            SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!im.sws) {
        im.freeAll();
        return false;
    }

    // Reused output packet (av_new_packet each frame is wasteful).
    im.pkt = av_packet_alloc();
    if (!im.pkt) {
        im.freeAll();
        return false;
    }

    m_ready = true;
    return true;
}

void MjpegEncoder::close()
{
    if (m_pimpl) {
        m_pimpl->freeAll();
        m_ready = false;
    }
}

size_t MjpegEncoder::encode(const uint8_t* yuy2, uint8_t* out, size_t outCap)
{
    if (!m_ready || !m_pimpl || !m_pimpl->ctx || !m_pimpl->frame ||
        !m_pimpl->sws || !m_pimpl->pkt)
        return 0;
    if (!yuy2 || !out || outCap == 0)
        return 0;

    Impl& im = *m_pimpl;

    // Convert YUYV422 -> YUV420P into im.frame.
    const uint8_t* srcData[1] = { yuy2 };
    const int      srcLines[1] = { im.width * 2 };
    sws_scale(im.sws, srcData, srcLines, 0, im.height,
              im.frame->data, im.frame->linesize);

    im.frame->pts = im.pts++;   // strictly increasing timestamps

    // 复用同一个 AVPacket，但【不要】每帧 av_new_packet(outCap)：
    // 那是按调用方给的容量（4K 下十几 MB）每帧白分配一次，输出根本用不到那么大。
    // unref 后交给 avcodec_receive_packet，由 libavcodec 按实际大小分配。
    av_packet_unref(im.pkt);

    int sendRet = avcodec_send_frame(im.ctx, im.frame);
    size_t len = 0;
    if (sendRet < 0) {
        char err[AV_ERROR_MAX_STRING_SIZE] = {0};
        av_strerror(sendRet, err, sizeof(err));
        //mjpegLog("send_frame: %s", err);
    } else {
        int recRet = avcodec_receive_packet(im.ctx, im.pkt);
        if (recRet < 0) {
            char err[AV_ERROR_MAX_STRING_SIZE] = {0};
            av_strerror(recRet, err, sizeof(err));
            //mjpegLog("receive_packet: %s", err);
        } else {
            if ((size_t)im.pkt->size <= outCap) {
                std::memcpy(out, im.pkt->data, (size_t)im.pkt->size);
                len = (size_t)im.pkt->size;
            }
        }
    }

    return len;
}
