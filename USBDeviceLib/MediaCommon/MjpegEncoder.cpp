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

    // JPEG "quality": map 0..100 to a constant quantizer scale (lower =
    // better). This FFmpeg build IGNORES priv_data "q", global_quality and
    // "qscale" options (verified with qtest.cpp) -- the ONLY thing that
    // actually changes MJPEG output is qmin/qmax. Setting qmin=qmax=N forces
    // a constant JPEG quantizer in 1..31.
    //
    // BUG FIX: 原算式 2 + (100-quality)*9/100 实际只能产出 2..11
    // （quality=0 时 q=2+9=11），与注释声明的 1..31 不符 —— 等于把
    // "quality=85" 映射成 q=3（近无损）。1080p 下 q=3 的单帧可达几百 KB，
    // 而 UVC 的 dwMaxPayloadTransferSize 只有 3072 字节，一帧要切上百个
    // ISO 包；在一个帧周期（33ms）内排不完，就会被下一帧覆盖，主机永远
    // 组不出一个完整帧 → 虚拟摄像头黑屏。
    // 这也是"单格式 MJPEG 正常、双格式 MJPEG 黑屏"的原因：单格式走
    // frame_source 直出（实测 53~81 KB），双格式才走本编码器重编码。
    // 现按注释声明的真实范围映射：quality=100->q1, 85->q5, 60->q13, 0->q31。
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

    av_packet_unref(im.pkt);
    if (av_new_packet(im.pkt, (int)outCap) < 0)
        return 0;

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
