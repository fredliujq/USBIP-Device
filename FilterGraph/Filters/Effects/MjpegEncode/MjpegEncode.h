/* MjpegEncode.h —— 视频效果插件：YUY2 → MJPEG（缓冲整体替换）
 * 用于"摄像头要 MJPEG、而视频源输出 YUY2"的链路。
 * param/属性：quality（2..100，ini 持久化）。
 */
#pragma once
#include "vcam_fg.h"

struct AVCodecContext;
struct AVFrame;
struct AVPacket;
struct SwsContext;

/* ---- 常量 ---- */
static const int FG_JPEG_DEFAULT_QUALITY = 75;      /* 默认质量档 */
static const int FG_JPEG_QRANGE          = 30;      /* 质量→qmin/qmax 的映射跨度 */
static const int FG_JPEG_TIMEBASE        = 1000000; /* 编码器 time_base */

class CMjpegEncode : public IVideoEffectPlugin
{
public:
    CMjpegEncode();

    void Destroy() override;
    int  SetBitmapInfo(const FgVideoHeader &h) override;
    int  MakeEffect(BYTE *pBuffer, int &iBufferLen, FgVideoHeader &header) override;

private:
    void FreeCtx();
    bool OpenCtx(const FgVideoHeader &h);

    int  m_w, m_h, m_iQuality, m_iPts;
    bool m_bDirty;
    AVCodecContext *ctx;
    AVFrame  *frame;
    AVPacket *pkt;
    SwsContext *sws;
};
