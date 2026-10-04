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

/* ---- 常量 ----
 * 【质量口径与 camera 库一致，不再沿用滤镜那份】
 *   camera 库（MediaCommon\mjpeg_encoder_ff.cpp）：q = 2 + (100-Q)*9/100，clamp[2,31]
 *   滤镜那份（FilterGraph\Filters\Effects\MjpegEncode）：q = 1 + (100-Q)*30/100
 * 同一个 Q 在两条路径上必须落成同一个 qmin/qmax —— 否则同一份配置切到复合后端
 * 画质会变（Q=28 时一边 q=8、一边 q=22，明显更糊）。 */
static const int FG_JPEG_DEFAULT_QUALITY = 95;      /* 默认质量档（camera 库同为 95） */
static const int FG_JPEG_Q_BASE          = 2;       /* 映射基准（= camera 库） */
static const int FG_JPEG_QRANGE          = 9;       /* 质量→qmin/qmax 的映射跨度（= camera 库） */
static const int FG_JPEG_Q_MIN           = 2;       /* 量化下限（越小越清晰） */
static const int FG_JPEG_Q_MAX           = 31;      /* 量化上限 */
static const int FG_JPEG_TIMEBASE        = 1000000; /* 编码器 time_base */

class CCompositeMjpeg
{
public:
    CCompositeMjpeg();
    ~CCompositeMjpeg();

    int  SetBitmapInfo(const FgVideoHeader &h);
    /* 质量 1..100（<=0 忽略，保持当前值）。改了要重开编码器才生效 ——
     * qmin/qmax 是 open 时定下的，运行中不会变。 */
    void SetQuality(int q);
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
