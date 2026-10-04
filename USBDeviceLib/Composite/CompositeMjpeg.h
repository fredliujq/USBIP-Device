/* CompositeMjpeg.h —— MJPEG 编码模块：YUY2 → JPEG
 *
 * 【整段照搬 FilterGraph\Filters\Effects\MjpegEncode\MjpegEncode.h/.cpp】
 * 只去掉插件外壳（IVideoEffectPlugin / 插件导出），MakeEffect 语义不变。
 *
 * FilterGraph 里 MJPEG 不是源出的，而是这个滤镜从 YUY2 编出来的（源 → 滤镜 →
 * 渲染器）。本库没有滤镜链，但保留同样的模块划分，便于两边对照。
 */
#pragma once
#include "CompositeInternal.h"

struct AVCodecContext;
struct AVFrame;
struct AVPacket;
struct SwsContext;

/* ---- 常量（照搬 MjpegEncode.h）---- */
static const int FG_JPEG_DEFAULT_QUALITY = 75;      /* 默认质量档 */
static const int FG_JPEG_QRANGE          = 30;      /* 质量→qmin/qmax 的映射跨度 */
static const int FG_JPEG_TIMEBASE        = 1000000; /* 编码器 time_base */

class CCompositeMjpeg
{
public:
    CCompositeMjpeg();
    ~CCompositeMjpeg();

    int  SetBitmapInfo(const FgVideoHeader &h);
    int  MakeEffect(BYTE *pBuffer, int &iBufferLen, FgVideoHeader &header);
    void FreeCtx();

private:
    bool OpenCtx(const FgVideoHeader &h);

    int  m_w = 0, m_h = 0, m_iQuality = FG_JPEG_DEFAULT_QUALITY, m_iPts = 0;
    bool m_bDirty = false;
    AVCodecContext *ctx = nullptr;
    AVFrame  *frame = nullptr;
    AVPacket *pkt = nullptr;
    SwsContext *sws = nullptr;
};
