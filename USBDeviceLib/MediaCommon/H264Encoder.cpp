// H264Encoder.cpp
//
// YUY2 --sws--> YUV420P --libx264--> Annex B H.264 access unit.
//
//（FF_PROFILE_H264_CONSTRAINED_BASELINE 的兼容定义见下方 include 之后）
//
// Key trade-offs (aligned with USBDeviceLib h264_encoder_ff.cpp, which is
// already validated against usbvideo.sys + GraphEdit/VLC4):
//  - preset=ultrafast + tune=zerolatency + max_b_frames=0 + thread_count=1
//    => one frame in, one frame out (no encoding delay, no B-frame reordering),
//    which is what isochronous streaming needs.
//  - AV_CODEC_FLAG_GLOBAL_HEADER is deliberately NOT set: SPS/PPS stay inlined
//    before every IDR so the host can start decoding at any time.

#include "H264Encoder.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

// 旧版 FFmpeg 可能没有 FF_PROFILE_H264_CONSTRAINED_BASELINE 定义，这里补一个。
// 【必须放在包含 avcodec.h 之后】放在前面的话，#ifndef 时 FFmpeg 的 avcodec.h
// 还没被包含、检测不到它的定义，等 avcodec.h 再定义时就报 C4005 宏重定义。
#ifndef FF_PROFILE_H264_CONSTRAINED_BASELINE
#define FF_PROFILE_H264_CONSTRAINED_BASELINE 578
#endif

struct H264Encoder::Impl {
    AVCodecContext* ctx   = nullptr;
    AVFrame*        frame = nullptr;
    SwsContext*     sws   = nullptr;
    AVPacket*       pkt   = nullptr;
    int64_t         pts   = 0;
    const char*     name  = "";   // codec->name; AVCodec objects are static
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

H264Encoder::H264Encoder() = default;

H264Encoder::~H264Encoder()
{
    close();
}

bool H264Encoder::open(int width, int height, int fps, int bitrateBps,
                       int keyInterval, int colourRange, int colourMatrix,
                       int colourPrim, int colourTrc, int crf, int vbvKbps)
{
    close();
    if (width <= 0 || height <= 0) return false;
    if ((width & 1) || (height & 1)) return false;   // YUV420P needs even dims
    if (fps <= 0) fps = 30;

    Impl* e = new (std::nothrow) Impl();
    if (!e) return false;

    // libx264 MUST be selected by name.
    //
    // avcodec_find_encoder(AV_CODEC_ID_H264) returns whichever H.264 encoder
    // comes first in FFmpeg's linked codec list — on Windows that is very
    // often h264_mf (MediaFoundation), not libx264. h264_mf is unusable for
    // isochronous streaming:
    //  * it ignores every low-latency option set further down (preset/tune/vbv
    //    are libx264 private AVOptions; h264_mf has no such options, so
    //    av_opt_set just returns ENOENT and we carry on silently);
    //  * its MFT buffers several frames before emitting the first packet, a
    //    fixed latency that does not scale with resolution — measured through
    //    GraphEdit: 1920x1080 ~307 ms/frame (3.25 fps) vs 320x180 ~260 ms/frame
    //    (3.85 fps). A 36x pixel delta moving the frame time by only 15% rules
    //    out encode cost and points straight at a constant per-frame stall.
    // The resulting output rhythm then bears no relation to the 33 ms ISO
    // frame period, so frames get overwritten mid-send -> garbled picture.
    // MJPEG was unaffected (29.79 fps) because it never touches this encoder.
    const AVCodec* codec = avcodec_find_encoder_by_name("libx264");
    if (!codec) codec = avcodec_find_encoder(AV_CODEC_ID_H264);
    if (!codec) codec = avcodec_find_encoder_by_name("h264_mf");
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
    // UVC H.264 规范 (USB_Video_Payload_H264_1.5 §2.1) 要求 Constrained Baseline：
    // 无 B 帧、无 CABAC，兼容性最高。Main profile 虽设了 max_b_frames=0，
    // 但 SPS 中 profile_idc 仍标 77（Main），部分 UVC 解码器/中间件会按 Main
    // 处理（允许 B 帧和 CABAC），导致直通时偶发花屏。
    // Constrained Baseline = Baseline(66) + constraint_set1_flag=1。
    e->ctx->profile      = FF_PROFILE_H264_CONSTRAINED_BASELINE;
    e->ctx->max_b_frames = 0;              // no B-frames: zero reorder delay
    e->ctx->gop_size     = gop;
    e->ctx->keyint_min   = gop;
    e->ctx->thread_count = 1;              // send one frame -> receive one packet
    e->ctx->flags       |= AV_CODEC_FLAG_LOW_DELAY;
    // 不设 AV_CODEC_FLAG_GLOBAL_HEADER → SPS/PPS 内联在每个 IDR 前（Annex-B 字节流）。
    // UVC D1 要求：IDR frame with SPS and PPS headers。
    e->ctx->flags       &= ~AV_CODEC_FLAG_GLOBAL_HEADER;

    // ---- SPS VUI colour metadata --------------------------------------
    // Host decoders receive a bare Annex-B stream with no container tags, so
    // the SPS VUI is their only colour description. Measured on an
    // UNLABELLED stream: Windows MF reports matrix=bt470bg(601) while
    // primaries=bt709 on the same stream — and a 601-vs-709 mismatch is
    // exactly what shows up as the reported yellow/green tint (R channel
    // inflated -> warm/yellow cast). YUY2 numbers pass through untouched
    // (no RGB round-trip anywhere), so we only have to LABEL them with the
    // matrix family they were coded in. Callers can pass the source video's
    // own metadata (see vcambus_device); 0/UNSPEC falls back to a size-based
    // guess — >=1280 wide or >=720 tall -> BT.709, SD -> BT.601/SMPTE170M —
    // with limited (MPEG/tv) range, matching colourbar.c and most source files.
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

    // libx264 private options. h264_mf does not know them; av_opt_set returns
    // ENOENT which we simply ignore (it does not affect avcodec_open2).
    if (e->ctx->priv_data) {
        av_opt_set(e->ctx->priv_data, "preset", "ultrafast", 0);
        av_opt_set(e->ctx->priv_data, "tune", "zerolatency", 0);
    }

    // ---- rate control ----------------------------------------------
    // 每帧 IDR(gop==1,全 I 帧序列)不能用 ABR:zerolatency 无 lookahead,
    // 平均码率控制把每帧突发预算拍平——I 帧比 P 帧贵数倍,ABR 只能靠
    // 抬高 QP 平摊,动态内容逐帧糊/块状("画质完全不可接受"的元凶)。
    // 全 I 帧流改用 CRF 恒定质量(感知质量恒定,类高质量 MJPEG 序列),
    // 再叠默认帧预算 VBV 防大 I 帧超单帧周期排空(VCamIsoCtxPushFrame
    // 覆盖/截断的旧风险,§11)。显式指定平均码率(bitrateBps>0)或长
    // GOP(gop>1,诊断用)仍走 ABR,与旧行为一致。
    const bool  iOnly = (gop <= 1);
    const int64_t br  = (bitrateBps > 0) ? (int64_t)bitrateBps : 0;

    // CRF / VBV 一律由形参传入（见 H264Encoder.h 的注释），库内不再 getenv：
    //   crf     : 1..51 有效；<=0 = 默认（与 VCAM_SOURCE_DESC.Crf 同契约）
    //   vbvKbps : >=0 用调用方的值（0 = 关闭上限）；<0 = 按分辨率自动
    if (crf > 51) crf = 51;

    char x264Extra[160];
    x264Extra[0] = '\0';

    // ---- rate control ----------------------------------------------
    // 三档：显式 ABR(bitrateBps>0) > 默认质量模式(CRF)。
    // §17 定案：转码须产出与直通素材同域的规范码流，对齐
    // H264Camera\TestVideo_TRANSCODE_SPEC.txt —— GOP 每秒一个 IDR(调用方
    // 已传 gop=fps)，码率"贴源不浪费"= CRF 恒定质量(默认 28，SPEC 同值)。
    // 旧的 auto ABR(0.125bit/pix，1080p30≈7.8Mbps)比 SPEC 源片(2.75Mbps)
    // 高近 3 倍，纯属浪费带宽且把每帧 P 帧码率顶高；质量模式改回 CRF 后
    // 码率由内容自适应，动态画面同样有保障(嫌糊可调低 crf)。
    // 每帧 IDR(gop==1，诊断对照用)不能用 ABR：zerolatency 无 lookahead 时
    // ABR 把每帧突发预算拍平，I 帧比 P 帧贵数倍只能靠抬 QP 平摊 → 逐帧糊；
    // 因此 iOnly 也走 CRF，默认 q=19(类高质量 MJPEG 序列)。长 GOP 默认 q=28
    // 与 SPEC 一致。两档都叠帧预算 VBV 防大 IDR 超单帧周期排空
    // (VCamIsoCtxPushFrame 覆盖/截断旧风险，§11)。
    if (br > 0) {
        // 显式平均码率(bitrateBps>0)：严格按给定值，可选自定义 VBV。
        e->ctx->bit_rate       = br;
        e->ctx->rc_max_rate    = br;
        e->ctx->rc_buffer_size = static_cast<int>(br);   // 单位 bit,≈1s
        if (vbvKbps > 0) {
            const int perFrame = vbvKbps / fps;   // 单帧位预算 => x264 压帧峰值
            snprintf(x264Extra, sizeof(x264Extra),
                     "vbv-maxrate=%d:vbv-bufsize=%d", vbvKbps, perFrame);
            e->ctx->rc_max_rate    = (int64_t)vbvKbps * 1000;
            e->ctx->rc_buffer_size = perFrame * 1000;
        }
    } else {
        // 默认质量模式：CRF 恒定质量 + 按分辨率缩放的帧预算 VBV。
        // 长 GOP 每秒一个 IDR；每帧 IDR 只是诊断对照(§17 已判不可作生产)。
        e->ctx->bit_rate       = 0;
        e->ctx->rc_max_rate    = 0;
        e->ctx->rc_buffer_size = 0;
        // 每帧 IDR 的位需求随像素线性增长——旧默认 vbv-maxrate=24000 /
        // vbv-bufsize=24000/fps 把 4K 也锁死在 1080p 的 ~24Mbps 天花板:
        // 4K@30/4K@60 每帧被迫超高 QP,帧间 QP 剧烈波动,表现为逐帧闪烁
        // (VLC 显示 1K 与 4K@30 同为 ~20Mbps 就是撞同一顶的铁证)。
        // 基准 0.40 bit/px/帧(1080p30→~104KB/帧预算即 vbv-maxrate≈25Mbps),
        // 按 width*height 线性外推: 4K@30 → ~416KB/帧 / maxrate≈100Mbps。
        // vbvKbps: >0 用固定值(不缩放), 0 = 完全关闭(帧无上限), <0 = 按分辨率自动。
        // crf <= 0 一律走默认（x264 的 crf=0 是数学无损，不作为"最清晰"使用）。
        const int q = (crf > 0) ? crf : (iOnly ? 19 : 28);
        if (vbvKbps == 0) {
            snprintf(x264Extra, sizeof(x264Extra), "crf=%d", q);
        } else {
            int kb = 0, perFrame = 0;
            if (vbvKbps > 0) {
                perFrame = vbvKbps / fps;
                if (perFrame < 64) perFrame = 64;
                kb = vbvKbps;
            } else {
                perFrame = (int)((double)width * (double)height * 0.40 / 1000.0);
                if (perFrame < 96)    perFrame = 96;     // 下限 12KB/帧
                if (perFrame > 8192)  perFrame = 8192;   // 上限 1MB/帧
                kb = perFrame * fps;
            }
            snprintf(x264Extra, sizeof(x264Extra),
                     "crf=%d:vbv-maxrate=%d:vbv-bufsize=%d", q, kb, perFrame);
        }
        // 长 GOP 严格周期 IDR(对齐 SPEC "-sc_threshold 0")：关闭 x264 场景
        // 剪切，避免场景突变把 IDR 提前/打乱 GOP 节奏——UVC H.264 规范不
        // 要求每帧 IDR，但要求接收方可预期地从每个 IDR 起播，周期应稳定。
        if (!iOnly)
            snprintf(x264Extra + strlen(x264Extra),
                     sizeof(x264Extra) - strlen(x264Extra),
                     ":sc_threshold=0");
    }
    // UVC D1 要求每个 IDR 前注入 SPS/PPS。libx264 在未设 GLOBAL_HEADER 时
    // 默认 repeat_headers=1（内联），但显式设置以防某些 FFmpeg 版本默认值不同。
    if (x264Extra[0]) {
        snprintf(x264Extra + strlen(x264Extra),
                 sizeof(x264Extra) - strlen(x264Extra),
                 ":repeat_headers=1");
    } else {
        snprintf(x264Extra, sizeof(x264Extra), "repeat_headers=1");
    }
    if (e->ctx->priv_data)
        av_opt_set(e->ctx->priv_data, "x264-params", x264Extra, 0);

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

void H264Encoder::close()
{
    delete m_pimpl;
    m_pimpl = nullptr;
}

const char* H264Encoder::codecName() const
{
    return (m_pimpl && m_pimpl->name) ? m_pimpl->name : "";
}

size_t H264Encoder::encode(const uint8_t* yuy2, uint8_t* out, size_t outCap, bool forceKey)
{
    Impl* e = m_pimpl;
    if (!e || !e->ctx || !e->frame || !e->sws || !e->pkt) return 0;
    if (!yuy2 || !out || outCap == 0) return 0;
    if ((size_t)e->W * (size_t)e->H * 2u == 0) return 0;

    const uint8_t* srcData[1]  = { yuy2 };
    const int      srcLines[1] = { e->W * 2 };
    sws_scale(e->sws, srcData, srcLines, 0, e->H,
              e->frame->data, e->frame->linesize);

    e->frame->pts = e->pts++;
    if (forceKey) {
        e->frame->pict_type = AV_PICTURE_TYPE_I;   // libx264 emits an IDR
#ifdef AV_FRAME_FLAG_KEY
        e->frame->flags |= AV_FRAME_FLAG_KEY;
#endif
    } else {
        e->frame->pict_type = AV_PICTURE_TYPE_NONE;
        // e->frame is REUSED across calls, so the key flag has to be cleared
        // explicitly. Leaving it set makes every frame after the first forced
        // IDR an IDR too — and the first frame is always forced (see
        // vcambus_device.cpp: first frame counts as a format change). Every
        // access unit then becomes a full I-frame, an order of magnitude
        // larger than the P-frames the ISO pipe is sized for, so frames stop
        // fitting in one frame period and get overwritten mid-send -> the
        // garbled picture.
#ifdef AV_FRAME_FLAG_KEY
        e->frame->flags &= ~AV_FRAME_FLAG_KEY;
#endif
    }

    // Do NOT pre-allocate: avcodec_receive_packet() unrefs avpkt and attaches
    // its own output buffer, so av_new_packet(outCap) here would only allocate
    // and zero outCap bytes (up to W*H, 2 MB at 1080p) that get thrown away on
    // the very next line, every single frame.
    av_packet_unref(e->pkt);

    if (avcodec_send_frame(e->ctx, e->frame) < 0) return 0;
    if (avcodec_receive_packet(e->ctx, e->pkt) < 0) return 0;

    if (e->pkt->size <= 0) return 0;
    if ((size_t)e->pkt->size > outCap) return 0;
    std::memcpy(out, e->pkt->data, (size_t)e->pkt->size);
    return (size_t)e->pkt->size;
}
