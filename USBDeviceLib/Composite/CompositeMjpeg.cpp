/* CompositeMjpeg.cpp —— MJPEG 编码模块实现
 * 照搬 FilterGraph\Filters\Effects\MjpegEncode\MjpegEncode.cpp（只去掉插件外壳）。 */
#include "CompositeMjpeg.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
}

CCompositeMjpeg::CCompositeMjpeg()
{
    m_w = 0; m_h = 0; m_iQuality = FG_JPEG_DEFAULT_QUALITY; m_iPts = 0;
    m_bDirty = false;
    ctx = nullptr; frame = nullptr; pkt = nullptr; sws = nullptr;
}

CCompositeMjpeg::~CCompositeMjpeg()
{ FreeCtx(); }

int CCompositeMjpeg::SetBitmapInfo(const FgVideoHeader &h)
{
    if (h.iWidth != m_w || h.iHeight != m_h) FreeCtx();
    m_w = h.iWidth; m_h = h.iHeight;
    return 1;
}

/* 质量只在 open 时定下（qmin=qmax），所以要改就整块重开：FreeCtx 后下次
 * MakeEffect 会用新质量重新 OpenCtx。 */
void CCompositeMjpeg::SetQuality(int q)
{
    if (q <= 0 || q > 100 || q == m_iQuality) return;
    m_iQuality = q;
    FreeCtx();
}

int CCompositeMjpeg::MakeEffect(BYTE *pBuffer, int &iBufferLen, FgVideoHeader &header)
{
    if (header.eFormat != FgVF_YUY2) return 0;     /* 只吃 YUY2 */
    if (m_bDirty || ctx == nullptr) {
        FreeCtx();
        if (!OpenCtx(header)) { iBufferLen = 0; return 0; }
        m_bDirty = false;
    }

    frame->pts = ++m_iPts;
    int srcLine = m_w * 2;
    uint8_t *src[1] = { pBuffer };
    sws_scale(sws, src, &srcLine, 0, m_h, frame->data, frame->linesize);
    if (avcodec_send_frame(ctx, frame) < 0) { iBufferLen = 0; return 0; }
    if (avcodec_receive_packet(ctx, pkt) < 0) { iBufferLen = 0; return 0; }
    if ((int)pkt->size > iBufferLen) {             /* 缓冲不够：截断兜底 */
        memcpy(pBuffer, pkt->data, (size_t)iBufferLen);
        iBufferLen = (int)iBufferLen;
    } else {
        memcpy(pBuffer, pkt->data, (size_t)pkt->size);
        iBufferLen = pkt->size;
    }
    header.eFormat = FgVF_MJPEG;
    header.iBitCount = 0;
    return 1;
}

void CCompositeMjpeg::FreeCtx()
{
    if (ctx)   { avcodec_free_context(&ctx); ctx = nullptr; }
    if (frame) { av_frame_free(&frame);      frame = nullptr; }
    if (pkt)   { av_packet_free(&pkt);       pkt = nullptr; }
    if (sws)   { sws_freeContext(sws);       sws = nullptr; }
}

bool CCompositeMjpeg::OpenCtx(const FgVideoHeader &h)
{
    const AVCodec *c = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
    if (c == nullptr) return false;
    ctx = avcodec_alloc_context3(c);
    if (ctx == nullptr) return false;
    ctx->width = h.iWidth; ctx->height = h.iHeight;
    ctx->time_base = { 1, FG_JPEG_TIMEBASE };
    ctx->pix_fmt = AV_PIX_FMT_YUVJ422P;
    /* 量化值口径与 camera 库完全一致：q = 2 + (100-Q)*9/100，clamp [2,31]。
     * （滤镜那份是 1 + (100-Q)*30/100，同一个 Q 会明显更糊，见头文件说明。） */
    int q = FG_JPEG_Q_BASE + (100 - m_iQuality) * FG_JPEG_QRANGE / 100;
    if (q < FG_JPEG_Q_MIN) q = FG_JPEG_Q_MIN;
    if (q > FG_JPEG_Q_MAX) q = FG_JPEG_Q_MAX;
    ctx->qmin = ctx->qmax = q;
    if (avcodec_open2(ctx, c, nullptr) < 0) return false;
    frame = av_frame_alloc();
    if (frame == nullptr) return false;
    frame->format = AV_PIX_FMT_YUVJ422P;
    frame->width = h.iWidth; frame->height = h.iHeight;
    if (av_frame_get_buffer(frame, 0) < 0) return false;
    pkt = av_packet_alloc();
    sws = sws_getContext(h.iWidth, h.iHeight, AV_PIX_FMT_YUYV422,
                         h.iWidth, h.iHeight, AV_PIX_FMT_YUVJ422P,
                         SWS_POINT, nullptr, nullptr, nullptr);
    m_w = h.iWidth; m_h = h.iHeight;
    return sws != nullptr && pkt != nullptr;
}
