// H265Encoder.cpp
//
// YUY2 --sws--> YUV420P --libx265--> Annex B H.265/HEVC access unit.
//
// 与 H264Encoder.cpp 同一套取舍（UVC 等时推流要求"一帧进一帧出"）：
//   preset=ultrafast + tune=zerolatency + max_b_frames=0 + thread_count=1
//   => 无编码延迟、无 B 帧重排。
//   repeat-headers=1 => VPS/SPS/PPS 内联在每个 IRAP 前（主机随时起播可解码）。
//   log-level=none   => 关掉 x265 往 stderr 的逐帧输出（否则日志被刷爆）。
//
// 与 H.264 的差别只在编码器与参数名：
//   * 必须显式选 "libx265"：avcodec_find_encoder(AV_CODEC_ID_HEVC) 在 Windows
//     上常拿到 hevc_mf（MediaFoundation）—— 它不认 preset/tune、启动要缓冲
//     几十帧，等时流下会整段错位。
//   * HEVC 的私有参数走 "x265-params"（CRF / keyint / repeat-headers 都在里面），
//     没有 x264 那种独立 AVOption。
//   * profile 用 Main（AV_PROFILE_HEVC_MAIN）：无 B 帧的常见兼容档。

#include "H265Encoder.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

#include <cstdio>
#include <cstring>
#include <new>

// 旧版 FFmpeg 可能没有 AV_PROFILE_HEVC_MAIN（放在 avcodec.h 之后：
// 放在前面会在 avcodec 自己定义时触发 C4005 宏重定义）。
#ifndef AV_PROFILE_HEVC_MAIN
#define AV_PROFILE_HEVC_MAIN 1
#endif

struct H265Encoder::Impl {
    AVCodecContext* ctx   = nullptr;
    AVFrame*        frame = nullptr;
    SwsContext*     sws   = nullptr;
    AVPacket*       pkt   = nullptr;
    int64_t         pts   = 0;
    const char*     name  = "";   // codec->name；AVCodec 对象是静态的
    int             W     = 0;
    int             H     = 0;

    ~Impl() { release(); }

    void release()
    {
        if (pkt)   { av_packet_free(&pkt);       pkt = nullptr; }
        if (sws)   { sws_freeContext(sws);       sws = nullptr; }
        if (frame) { av_frame_free(&frame);      frame = nullptr; }
        if (ctx)   { avcodec_free_context(&ctx); ctx = nullptr; }
        pts = 0;
    }
};

H265Encoder::H265Encoder() = default;

H265Encoder::~H265Encoder()
{
    close();
}

bool H265Encoder::open(int width, int height, int fps, int bitrateBps,
                       int keyInterval, int colourRange, int colourMatrix,
                       int colourPrim, int colourTrc, int crf, int vbvKbps)
{
    close();
    if (width <= 0 || height <= 0) return false;
    if ((width & 1) || (height & 1)) return false;   // YUV420P 要求偶数尺寸
    if (fps <= 0) fps = 30;

    Impl* e = new (std::nothrow) Impl();
    if (!e) return false;

    // 只认 libx265：hevc_mf / hevc_amf 等在等时流下要么加固定延迟、
    // 要么忽略低延迟参数（理由同 H264Encoder.cpp 里对 h264_mf 的说明）。
    const AVCodec* codec = avcodec_find_encoder_by_name("libx265");
    if (!codec) codec = avcodec_find_encoder(AV_CODEC_ID_HEVC);
    if (!codec) { delete e; return false; }
    e->name = codec->name ? codec->name : "";

    e->ctx = avcodec_alloc_context3(codec);
    if (!e->ctx) { delete e; return false; }

    const int gop = (keyInterval > 0) ? keyInterval : (fps * 2);

    e->ctx->width        = width;
    e->ctx->height       = height;
    e->ctx->time_base    = AVRational{ 1, fps };
    e->ctx->framerate    = AVRational{ fps, 1 };
    e->ctx->pix_fmt      = AV_PIX_FMT_YUV420P;
    e->ctx->profile      = AV_PROFILE_HEVC_MAIN;
    e->ctx->max_b_frames = 0;              // 无 B 帧：零重排延迟
    e->ctx->gop_size     = gop;
    e->ctx->keyint_min   = gop;
    e->ctx->thread_count = 1;              // 一帧进 → 一包出
    e->ctx->flags       |= AV_CODEC_FLAG_LOW_DELAY;
    // 不设 AV_CODEC_FLAG_GLOBAL_HEADER → 参数集内联在 IRAP 前（Annex B 字节流），
    // 由 x265-params 的 repeat-headers=1 保证每个关键帧都重发。
    e->ctx->flags       &= ~AV_CODEC_FLAG_GLOBAL_HEADER;

    // ---- VUI 色彩元数据（与 H264Encoder 同一套推断规则）----
    // 主机拿到的是裸 Annex-B，没有容器标签，SPS VUI 是唯一的色彩描述；
    // 不标注的话 Windows MF 会自选矩阵，601/709 弄反就是常见的"发黄/发绿"。
    int range  = colourRange;
    int matrix = colourMatrix;
    int prim   = colourPrim;
    int trc    = colourTrc;
    if (range == 0)  range = AVCOL_RANGE_MPEG;
    const bool hd = (width >= 1280) || (height >= 720);
    if (matrix == 0 || matrix == AVCOL_SPC_UNSPECIFIED)
        matrix = hd ? AVCOL_SPC_BT709 : AVCOL_SPC_SMPTE170M;
    const bool bt709Family = (matrix == AVCOL_SPC_BT709);
    if (prim == 0 || prim == AVCOL_PRI_UNSPECIFIED)
        prim = bt709Family ? AVCOL_PRI_BT709 : AVCOL_PRI_SMPTE170M;
    if (trc == 0 || trc == AVCOL_TRC_UNSPECIFIED)
        trc  = bt709Family ? AVCOL_TRC_BT709 : AVCOL_TRC_SMPTE170M;
    e->ctx->color_range     = (AVColorRange)range;
    e->ctx->colorspace      = (AVColorSpace)matrix;
    e->ctx->color_primaries = (AVColorPrimaries)prim;
    e->ctx->color_trc       = (AVColorTransferCharacteristic)trc;

    const int64_t br = (bitrateBps > 0) ? (int64_t)bitrateBps : 0;
    if (br > 0) {
        e->ctx->bit_rate       = br;
        e->ctx->rc_max_rate    = br;
        e->ctx->rc_buffer_size = (int)br;
    } else {
        e->ctx->bit_rate       = 0;
        e->ctx->rc_max_rate    = 0;
        e->ctx->rc_buffer_size = 0;
    }
    if (crf > 51) crf = 51;

    // ---- x265 私有参数 ----
    // keyint/min-keyint 固定 GOP 节奏；scenecut=0 关掉场景切割（否则 IDR 会被
    // 场景变化提前/打乱，主机侧起播点不可预期）；repeat-headers=1 参数集内联；
    // log-level=none 静音 x265 的 stderr。
    char extra[256];
    int n = snprintf(extra, sizeof(extra),
                     "keyint=%d:min-keyint=%d:scenecut=0:repeat-headers=1:log-level=none",
                     gop, gop);
    if (n < 0) n = 0;
    if ((size_t)n < sizeof(extra) && br == 0) {
        const int q = (crf > 0) ? crf : 28;
        n += snprintf(extra + n, sizeof(extra) - (size_t)n, ":crf=%d", q);
        if (vbvKbps > 0 && (size_t)n < sizeof(extra))
            n += snprintf(extra + n, sizeof(extra) - (size_t)n,
                          ":vbv-maxrate=%d:vbv-bufsize=%d", vbvKbps, vbvKbps);
    } else if ((size_t)n < sizeof(extra) && vbvKbps > 0) {
        n += snprintf(extra + n, sizeof(extra) - (size_t)n,
                      ":vbv-maxrate=%d:vbv-bufsize=%d", vbvKbps, vbvKbps);
    }
    (void)n;

    if (e->ctx->priv_data) {
        av_opt_set(e->ctx->priv_data, "preset", "ultrafast", 0);
        av_opt_set(e->ctx->priv_data, "tune", "zerolatency", 0);
        av_opt_set(e->ctx->priv_data, "x265-params", extra, 0);
    }

    if (avcodec_open2(e->ctx, codec, nullptr) < 0) { delete e; return false; }

    e->frame = av_frame_alloc();
    if (!e->frame) { delete e; return false; }
    e->frame->format = AV_PIX_FMT_YUV420P;
    e->frame->width  = width;
    e->frame->height = height;
    if (av_frame_get_buffer(e->frame, 32) < 0) { delete e; return false; }

    // YUYV422 (YUY2) -> YUV420P
    e->sws = sws_getContext(width, height, AV_PIX_FMT_YUYV422,
                            width, height, AV_PIX_FMT_YUV420P,
                            SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!e->sws) { delete e; return false; }

    e->pkt = av_packet_alloc();
    if (!e->pkt) { delete e; return false; }

    e->W = width;
    e->H = height;
    m_pimpl = e;
    return true;
}

void H265Encoder::close()
{
    delete m_pimpl;
    m_pimpl = nullptr;
}

const char* H265Encoder::codecName() const
{
    return (m_pimpl && m_pimpl->name) ? m_pimpl->name : "";
}

size_t H265Encoder::encode(const uint8_t* yuy2, uint8_t* out, size_t outCap,
                           bool forceKey)
{
    Impl* e = m_pimpl;
    if (!e || !e->ctx || !e->frame || !e->sws || !e->pkt) return 0;
    if (!yuy2 || !out || outCap == 0) return 0;

    const uint8_t* srcData[1]  = { yuy2 };
    const int      srcLines[1] = { e->W * 2 };
    sws_scale(e->sws, srcData, srcLines, 0, e->H,
              e->frame->data, e->frame->linesize);

    e->frame->pts = e->pts++;
    if (forceKey) {
        e->frame->pict_type = AV_PICTURE_TYPE_I;
#ifdef AV_FRAME_FLAG_KEY
        e->frame->flags |= AV_FRAME_FLAG_KEY;
#endif
    } else {
        e->frame->pict_type = AV_PICTURE_TYPE_NONE;
        // e->frame 跨调用复用：关键帧标志必须显式清掉，否则第一个强制 IRAP
        // 之后的每一帧都会被当成关键帧 —— 全 I 帧序列比 P 帧大一个量级，
        // 帧长超出等时带宽后会在发送途中被覆盖 → 花屏。
#ifdef AV_FRAME_FLAG_KEY
        e->frame->flags &= ~AV_FRAME_FLAG_KEY;
#endif
    }

    // 不预分配：avcodec_receive_packet 会 unref 并挂上它自己的缓冲，
    // 这里 new 出来的 outCap 字节会被立刻丢弃（每帧最多 W*H，纯浪费）。
    av_packet_unref(e->pkt);

    if (avcodec_send_frame(e->ctx, e->frame) < 0) return 0;
    if (avcodec_receive_packet(e->ctx, e->pkt) < 0) return 0;

    if (e->pkt->size <= 0) return 0;
    if ((size_t)e->pkt->size > outCap) return 0;
    std::memcpy(out, e->pkt->data, (size_t)e->pkt->size);
    return (size_t)e->pkt->size;
}
