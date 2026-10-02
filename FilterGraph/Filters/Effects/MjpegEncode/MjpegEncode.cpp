/* MjpegEncode.cpp —— 视频效果插件实现（声明见 MjpegEncode.h） */
#include "MjpegEncode.h"
#include <tchar.h>
#include <cstring>
#include <cstdlib>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
}

CMjpegEncode::CMjpegEncode()
{
    m_w = 0; m_h = 0; m_iQuality = FG_JPEG_DEFAULT_QUALITY; m_iPts = 0;
    m_bDirty = false;
    ctx = nullptr; frame = nullptr; pkt = nullptr; sws = nullptr;
}

void CMjpegEncode::Destroy() { delete this; }

int CMjpegEncode::SetBitmapInfo(const FgVideoHeader &h)
{
    if (h.iWidth != m_w || h.iHeight != m_h) FreeCtx();
    m_w = h.iWidth; m_h = h.iHeight;
    return 1;
}

int CMjpegEncode::MakeEffect(BYTE *pBuffer, int &iBufferLen, FgVideoHeader &header)
{
    if (header.eFormat != FgVF_YUY2) return 0;     /* 只吃 YUY2 */
    if (m_bDirty || ctx == nullptr) {
        FreeCtx();
        if (!OpenCtx(header)) { iBufferLen = 0; return 0; }
        m_bDirty = false;
    }

    frame->pts = ++m_iPts;
    int srcLine = m_w * 2;
    sws_scale(sws, &pBuffer, &srcLine, 0, m_h, frame->data, frame->linesize);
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

void CMjpegEncode::FreeCtx()
{
    if (ctx) { avcodec_free_context(&ctx); ctx = nullptr; }
    if (frame) { av_frame_free(&frame); frame = nullptr; }
    if (pkt) { av_packet_free(&pkt); pkt = nullptr; }
    if (sws) { sws_freeContext(sws); sws = nullptr; }
}

bool CMjpegEncode::OpenCtx(const FgVideoHeader &h)
{
    const AVCodec *c = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
    if (c == nullptr) return false;
    ctx = avcodec_alloc_context3(c);
    if (ctx == nullptr) return false;
    ctx->width = h.iWidth; ctx->height = h.iHeight;
    ctx->time_base = { 1, FG_JPEG_TIMEBASE };
    ctx->pix_fmt = AV_PIX_FMT_YUVJ422P;
    ctx->qmin = ctx->qmax = 1 + (100 - m_iQuality) * FG_JPEG_QRANGE / 100;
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

/* ---- 插件导出 ---- */
static const GUID MjpegEncodeID =
{ 0xa3f7c612, 0x41b8, 0x4e2d, { 0x9c, 0x55, 0x6a, 0x7b, 0x8c, 0x9d, 0xae, 0xbf } };

extern "C" __declspec(dllexport) IFgPluginBase* FgCreateInstance()
{ return new CMjpegEncode(); }

extern "C" __declspec(dllexport) int FgGetPluginBaseInfo(CFgPluginInfo &info)
{
    memset(&info, 0, sizeof(info));
    info.m_PluginID  = MjpegEncodeID;
    info.m_eMainType = Fg_VE;
    wcscpy_s(info.m_strName, _T("MJPEG编码"));
    wcscpy_s(info.m_strICON, _T(""));
    return 1;
}
