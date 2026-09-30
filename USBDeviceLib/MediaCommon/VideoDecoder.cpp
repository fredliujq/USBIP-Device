/*
 * VideoDecoder.cpp - FFmpeg SDK video file decoder (-> YUY2 frames).
 */
#include "VideoDecoder.h"
#include "frame_source.h"   // VCAM_VIDEO_INFO / VCAM_API（视频文件探测的 C 接口）

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/imgutils.h>
#include <libavutil/error.h>
#include <libswscale/swscale.h>
}

#include <cstring>
#include <vector>

struct VideoDecoder::Impl {
    AVFormatContext* fmt   = nullptr;
    AVCodecContext*  codecCtx = nullptr;
    const AVCodec*   codec = nullptr;
    AVFrame*         frame = nullptr;
    AVPacket*       pkt   = nullptr;
    SwsContext*      sws   = nullptr;

    int streamIdx = -1;
    int width  = 0;
    int height = 0;
    double fps  = 0.0;
    std::string codecName;

    // 播放列表支持（见 VideoDecoder.h 的 setFileLoop / takeEof）：
    //   fileLoop = true （默认）—— 单文件循环：读到末尾自己 seek 回 0，行为与以前一致；
    //   fileLoop = false        —— 交给上层：读到末尾返回 0 并置起 eof 标记，
    //                              由 MediaPipeline 切到播放列表的下一个文件。
    bool fileLoop = true;
    bool eof      = false;

    // sws destination (YUYV422 == YUY2 byte layout).
    std::vector<uint8_t> dst;
    std::vector<uint8_t> dstData;
    uint8_t* dstPtrs[4] = { nullptr, nullptr, nullptr, nullptr };
    int      dstLines[4] = { 0, 0, 0, 0 };

    // NV12 输出（UVC NV12 格式用）：与上面的 YUY2 输出并存，open() 里按需建立。
    SwsContext* swsNv12     = nullptr;
    uint8_t*    nv12Ptrs[4] = { nullptr, nullptr, nullptr, nullptr };
    int         nv12Lines[4] = { 0, 0, 0, 0 };

    // For UVC H.264/HEVC passthrough: parameter sets (VPS/SPS/PPS) in Annex-B
    // form, extracted from codecpar->extradata, injected before keyframes.
    std::vector<uint8_t> paramSets;
    std::vector<uint8_t> annexB;   // reusable output buffer
    // 解复用出来的包是 AVCC（4 字节长度前缀）还是 Annex-B（起始码）：
    // avcC 形式的 extradata（mp4/mov 等）为 true；裸 .h264 / TS 等为 false。见 open()。
    bool pktIsAvcc = false;

    void freeAll() {
        if (sws)       { sws_freeContext(sws);       sws = nullptr; }
        if (frame)     { av_frame_free(&frame);      frame = nullptr; }
        if (pkt)       { av_packet_free(&pkt);       pkt = nullptr; }
        if (codecCtx)  { avcodec_free_context(&codecCtx); codecCtx = nullptr; }
        if (fmt)       { avformat_close_input(&fmt); fmt = nullptr; }
        codec = nullptr;
        streamIdx = -1; width = 0; height = 0; fps = 0.0;
        codecName.clear();
        dst.clear(); dstData.clear();
        paramSets.clear(); annexB.clear();
        pktIsAvcc = false;
        if (dstPtrs[0]) {
            av_freep(&dstPtrs[0]);
            for (int i = 0; i < 4; i++) { dstPtrs[i] = nullptr; dstLines[i] = 0; }
        }
        if (swsNv12) { sws_freeContext(swsNv12); swsNv12 = nullptr; }
        if (nv12Ptrs[0]) {
            av_freep(&nv12Ptrs[0]);
            for (int i = 0; i < 4; i++) { nv12Ptrs[i] = nullptr; nv12Lines[i] = 0; }
        }
    }
};

// Append a 4-byte Annex-B start code (00 00 00 01).
static void pushStartCode(std::vector<uint8_t>& v)
{
    v.push_back(0); v.push_back(0); v.push_back(0); v.push_back(1);
}

// AVCC (4-byte length prefix) -> Annex-B (start code). Appends to `out`.
//   avcc=true ：调用方已知输入是 AVCC（长度前缀），此时【不做】"是否已是 Annex-B"
//               的启发式判断。该判断按"头 4 字节像不像起始码"猜测，会误伤首 NAL
//               长度恰为 256..511（前缀 00 00 01 XX）的 AVCC 包 —— 它被当 Annex-B
//               原样输出，凭空多出低位字节、整帧错位（UVC 直通报错的根因）。
//   avcc=false：TS / 裸 .h264 等起始码容器才保留该启发式。
static void avccToAnnexB(const uint8_t* in, size_t inLen, std::vector<uint8_t>& out,
                         bool avcc)
{
    // 已经是 Annex-B（00 00 01 / 00 00 00 01 起始码，如 TS、裸 .h264）则原样拷贝，
    // 再按 AVCC 长度前缀解析会把整包当成垃圾丢弃。
    if (!avcc && inLen >= 4 && in[0] == 0 && in[1] == 0 &&
        (in[2] == 1 || (in[2] == 0 && in[3] == 1))) {
        out.insert(out.end(), in, in + inLen);
        return;
    }
    size_t off = 0;
    while (off + 4 <= inLen) {
        uint32_t n = ((uint32_t)in[off] << 24) | ((uint32_t)in[off+1] << 16)
                   | ((uint32_t)in[off+2] << 8) | in[off+3];
        off += 4;
        if (n == 0 || off + n > inLen)
            break;
        pushStartCode(out);
        out.insert(out.end(), in + off, in + off + n);
        off += n;
    }
}

// Extract VPS/SPS/PPS (H.264/HEVC) from codecpar->extradata into Annex-B form.
static bool extractParameterSets(const AVCodecParameters* par,
                                 std::vector<uint8_t>& out)
{
    out.clear();
    const uint8_t* e = par->extradata;
    int elen = par->extradata_size;
    if (!e || elen <= 6) return false;

    if (par->codec_id == AV_CODEC_ID_H264) {
        int sps_count = e[5] & 0x1F;
        int off = 6;
        for (int i = 0; i < sps_count && off + 2 <= elen; i++) {
            int len = (e[off] << 8) | e[off+1]; off += 2;
            if (off + len > elen) break;
            pushStartCode(out);
            out.insert(out.end(), e + off, e + off + len);
            off += len;
        }
        if (off + 1 <= elen) {
            int pps_count = e[off]; off += 1;
            for (int i = 0; i < pps_count && off + 2 <= elen; i++) {
                int len = (e[off] << 8) | e[off+1]; off += 2;
                if (off + len > elen) break;
                pushStartCode(out);
                out.insert(out.end(), e + off, e + off + len);
                off += len;
            }
        }
        return !out.empty();
    }
    else if (par->codec_id == AV_CODEC_ID_HEVC) {
        if (elen < 23) return false;
        int numArrays = e[22];
        int off = 23;
        for (int a = 0; a < numArrays && off + 3 <= elen; a++) {
            int numNalus = (e[off+1] << 8) | e[off+2];
            off += 3;
            for (int i = 0; i < numNalus && off + 2 <= elen; i++) {
                int len = (e[off] << 8) | e[off+1]; off += 2;
                if (off + len > elen) break;
                pushStartCode(out);
                out.insert(out.end(), e + off, e + off + len);
                off += len;
            }
        }
        return !out.empty();
    }
    return false;
}

// Fallback: extract H.264 SPS(7)/PPS(8) NAL units from an Annex-B stream.
// Used when codecpar->extradata is missing (e.g. raw .h264 / TS containers)
// so that parameter sets can still be injected before every frame.
static bool extractParamSetsFromAnnexB(const uint8_t* d, size_t len,
                                       std::vector<uint8_t>& out)
{
    out.clear();
    size_t i = 0;
    while (i + 3 < len) {
        if (!(d[i] == 0 && d[i+1] == 0 && d[i+2] == 1)) { ++i; continue; }
        size_t s = i + 3;
        if (s >= len) break;
        size_t e = s;
        while (e + 2 < len && !(d[e] == 0 && d[e+1] == 0 && d[e+2] == 1)) ++e;
        int type = d[s] & 0x1F;
        if (type == 7 || type == 8) {
            pushStartCode(out);
            out.insert(out.end(), d + s, d + e);
        }
        i = e;
    }
    return !out.empty();
}

VideoDecoder::VideoDecoder() : m_pimpl(new Impl()) {}

VideoDecoder::~VideoDecoder()
{
    if (m_pimpl) {
        m_pimpl->freeAll();
        delete m_pimpl;
        m_pimpl = nullptr;
    }
}

bool VideoDecoder::open(const std::string& path)
{
    if (!m_pimpl || path.empty())
        return false;

    Impl& im = *m_pimpl;
    im.freeAll();

    // Open input.
    if (avformat_open_input(&im.fmt, path.c_str(), nullptr, nullptr) < 0)
        return false;
    if (avformat_find_stream_info(im.fmt, nullptr) < 0) {
        im.freeAll();
        return false;
    }

    // Find the first video stream.
    for (unsigned i = 0; i < im.fmt->nb_streams; i++) {
        AVStream* st = im.fmt->streams[i];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            im.streamIdx = (int)i;
            break;
        }
    }
    if (im.streamIdx < 0) {
        im.freeAll();
        return false;
    }

    AVStream* st = im.fmt->streams[im.streamIdx];
    im.codec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!im.codec) {
        im.freeAll();
        return false;
    }
    im.codecName = im.codec->name ? im.codec->name : "";
    im.codecCtx = avcodec_alloc_context3(im.codec);
    if (!im.codecCtx) {
        im.freeAll();
        return false;
    }
    if (avcodec_parameters_to_context(im.codecCtx, st->codecpar) < 0) {
        im.freeAll();
        return false;
    }
    if (avcodec_open2(im.codecCtx, im.codec, nullptr) < 0) {
        im.freeAll();
        return false;
    }

    // For UVC H.264/HEVC passthrough: pre-extract the parameter sets so we can
    // inject them before every keyframe without re-parsing each time.
    extractParameterSets(st->codecpar, im.paramSets);

    // 判定解复用出来的包是 AVCC（4 字节长度前缀）还是 Annex-B（起始码），供
    // avccToAnnexB 决定要不要跑"是否已是 Annex-B"的启发式：avcC 形式的 extradata
    // 首字节是 configurationVersion(=1)（mp4/mov/mkv 的长度前缀包）；裸 .h264 / TS
    // 的 extradata 是 Annex-B（以 00 00 01 开头）。判别依据与 H264Camera.cpp 一致。
    const uint8_t* ext = st->codecpar->extradata;
    im.pktIsAvcc = (ext != nullptr && st->codecpar->extradata_size >= 7 && ext[0] == 1);

    im.width  = im.codecCtx->width;
    im.height = im.codecCtx->height;
    if (im.width <= 0 || im.height <= 0) {
        im.freeAll();
        return false;
    }
    // FPS from stream time_base or guess.
    if (st->avg_frame_rate.num > 0 && st->avg_frame_rate.den > 0)
        im.fps = (double)st->avg_frame_rate.num / st->avg_frame_rate.den;
    else if (im.codecCtx->framerate.num > 0 && im.codecCtx->framerate.den > 0)
        im.fps = (double)im.codecCtx->framerate.num / im.codecCtx->framerate.den;

    im.frame = av_frame_alloc();
    im.pkt   = av_packet_alloc();
    if (!im.frame || !im.pkt) {
        im.freeAll();
        return false;
    }

    // sws: decode output -> YUYV422 (YUY2 layout).
    im.sws = sws_getContext(im.width, im.height, im.codecCtx->pix_fmt,
                            im.width, im.height, AV_PIX_FMT_YUYV422,
                            SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!im.sws) {
        im.freeAll();
        return false;
    }
    // Allocate the YUYV422 output using FFmpeg's real (possibly padded)
    // linesize. Using width*2 blindly would misalign rows for widths whose
    // aligned stride differs from width*2 (e.g. 1440 wide), causing a visual
    // row offset. av_image_alloc fills dstLines with the correct stride.
    if (av_image_alloc(im.dstPtrs, im.dstLines, im.width, im.height,
                       AV_PIX_FMT_YUYV422, 32) < 0) {
        im.freeAll();
        return false;
    }

    // NV12 输出通道（UVC NV12 格式）：同样把行对齐交给 av_image_alloc。
    im.swsNv12 = sws_getContext(im.width, im.height, im.codecCtx->pix_fmt,
                                im.width, im.height, AV_PIX_FMT_NV12,
                                SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!im.swsNv12) {
        im.freeAll();
        return false;
    }
    if (av_image_alloc(im.nv12Ptrs, im.nv12Lines, im.width, im.height,
                       AV_PIX_FMT_NV12, 32) < 0) {
        im.freeAll();
        return false;
    }

    return true;
}

void VideoDecoder::close()
{
    if (m_pimpl)
        m_pimpl->freeAll();
}

int VideoDecoder::width() const
{
    return m_pimpl ? m_pimpl->width : 0;
}
int VideoDecoder::height() const
{
    return m_pimpl ? m_pimpl->height : 0;
}
double VideoDecoder::fps() const
{
    return m_pimpl ? m_pimpl->fps : 0.0;
}
std::string VideoDecoder::codecName() const
{
    return m_pimpl ? m_pimpl->codecName : std::string();
}

int VideoDecoder::colorRange() const
{
    if (!m_pimpl || !m_pimpl->codecCtx) return -1;
    const int v = m_pimpl->codecCtx->color_range;
    return (v == AVCOL_RANGE_UNSPECIFIED) ? -1 : v;
}
int VideoDecoder::colorSpace() const
{
    if (!m_pimpl || !m_pimpl->codecCtx) return -1;
    const int v = m_pimpl->codecCtx->colorspace;
    return (v == AVCOL_SPC_UNSPECIFIED) ? -1 : v;
}
int VideoDecoder::colorPrimaries() const
{
    if (!m_pimpl || !m_pimpl->codecCtx) return -1;
    const int v = m_pimpl->codecCtx->color_primaries;
    return (v == AVCOL_PRI_UNSPECIFIED) ? -1 : v;
}
int VideoDecoder::colorTrc() const
{
    if (!m_pimpl || !m_pimpl->codecCtx) return -1;
    const int v = m_pimpl->codecCtx->color_trc;
    return (v == AVCOL_TRC_UNSPECIFIED) ? -1 : v;
}

// 检查 packet 数据是否包含关键帧 NAL。
//   H.264：IDR slice = NAL type 5，类型在 b0 & 0x1F
//   HEVC ：IRAP（BLA_W_LP=16 / BLA_W_DLP=17 / BLA_N_LP=18 / IDR_W_DLP=19 /
//          IDR_N_LP=20 / CRA_NUT=21），类型在 (b0 >> 1) & 0x3F
// 用于裸流（.h264 / .h265）：容器不一定为每个关键帧设置 AV_PKT_FLAG_KEY。
// 缺了这个兜底会有两处后果：
//   · keyframeIntervalSec() 误判 GOP 无穷大 → 直通被拒；
//   · readCompressedFrame 把关键帧判成非关键帧 → 直通路径"首帧必须是 IRAP"
//     一直丢帧，主机要等到源片的下一个 IRAP 才出图（4K@60 的片实测约 5~6 秒，
//     与 H.264 直通的"即时出图"形成对比 —— 差别就在 H.264 走的是
//     vcam_source.cpp 的 IDR hold 重复推，而 H.265 原先被排除在外）。
// 这里扫描 Annex-B 起始码（00 00 00 01 / 00 00 01）—— AVCC 容器（mp4）没有
// 起始码，靠的是 AV_PKT_FLAG_KEY，本函数只作裸流兜底。
static bool packetHasKeyNal(const uint8_t* data, int size, bool hevc)
{
    if (!data || size < 5) return false;
    for (int i = 0; i + 4 < size; i++) {
        if (data[i] == 0 && data[i + 1] == 0) {
            int nalStart = -1;
            if (data[i + 2] == 0 && data[i + 3] == 1)
                nalStart = i + 4;           // 4-byte start code
            else if (data[i + 2] == 1)
                nalStart = i + 3;           // 3-byte start code
            if (nalStart >= 0 && nalStart < size) {
                if (hevc) {
                    const int t = (data[nalStart] >> 1) & 0x3F;
                    if (t >= 16 && t <= 21)          // IRAP
                        return true;
                } else if ((data[nalStart] & 0x1F) == 5) {   // H.264 IDR slice
                    return true;
                }
            }
        }
    }
    return false;
}

double VideoDecoder::keyframeIntervalSec(int maxPackets)
{
    if (!m_pimpl || !m_pimpl->fmt || !m_pimpl->pkt || maxPackets <= 0)
        return 0.0;
    Impl& im = *m_pimpl;

    // avformat_find_stream_info() 可能让文件指针不在开头；先回绕。
    av_seek_frame(im.fmt, im.streamIdx, 0, AVSEEK_FLAG_BACKWARD);
    if (im.codecCtx)
        avcodec_flush_buffers(im.codecCtx);

    // HEVC 的 IRAP NAL 类型与 H.264 的 IDR 不同，兜底扫描必须区分（见 packetHasKeyNal）
    const bool hevc = (im.codecCtx != nullptr &&
                       im.codecCtx->codec_id == AV_CODEC_ID_HEVC);

    int packets = 0, keys = 0;
    for (int i = 0; i < maxPackets; i++) {
        if (av_read_frame(im.fmt, im.pkt) < 0)
            break;
        if (im.pkt->stream_index == im.streamIdx) {
            packets++;
            // 容器（MP4/MKV）会正确设置 AV_PKT_FLAG_KEY；裸流可能不设，
            // 回退到扫描关键帧 NAL（H.264 = IDR 5 / HEVC = IRAP 16..21）。
            bool isKey = (im.pkt->flags & AV_PKT_FLAG_KEY) != 0;
            if (!isKey)
                isKey = packetHasKeyNal(im.pkt->data, im.pkt->size, hevc);
            if (isKey) keys++;
        }
        av_packet_unref(im.pkt);
    }
    // 采样完毕回到文件头，后续 readFrame / readCompressedFrame 从 0 开始。
    av_seek_frame(im.fmt, im.streamIdx, 0, AVSEEK_FLAG_BACKWARD);
    if (im.codecCtx)
        avcodec_flush_buffers(im.codecCtx);

    if (packets <= 0 || keys <= 0)
        return 0.0;             // 无法判定（采样里没有关键帧 = GOP 极大）
    double f = fps();
    if (f <= 0.0) f = 30.0;
    return (double)packets / (double)keys / f;
}

bool VideoDecoder::rewind()
{
    if (!m_pimpl || !m_pimpl->fmt || !m_pimpl->codecCtx)
        return false;
    Impl& im = *m_pimpl;
    avcodec_flush_buffers(im.codecCtx);
    int r = av_seek_frame(im.fmt, im.streamIdx, 0, AVSEEK_FLAG_BACKWARD);
    avcodec_flush_buffers(im.codecCtx);
    im.eof = false;
    return r >= 0;
}

void VideoDecoder::setFileLoop(bool on)
{
    if (m_pimpl)
        m_pimpl->fileLoop = on;
}

bool VideoDecoder::takeEof()
{
    if (!m_pimpl)
        return false;
    const bool v = m_pimpl->eof;
    m_pimpl->eof = false;
    return v;
}

// 取帧的共用实现：nv12=false 输出 YUY2(W*H*2)；nv12=true 输出 NV12(W*H*3/2)。
size_t VideoDecoder::readFrameTo(uint8_t* out, size_t cap, bool nv12)
{
    if (!m_pimpl || !m_pimpl->codecCtx || !m_pimpl->frame || !m_pimpl->pkt)
        return 0;
    Impl& im = *m_pimpl;
    const size_t need = nv12 ? ((size_t)im.width * im.height * 3 / 2)
                             : ((size_t)im.width * im.height * 2);
    if (!out || cap < need)
        return 0;
    SwsContext* swsCtx = nv12 ? im.swsNv12 : im.sws;
    if (!swsCtx) return 0;

    while (true) {
        // 1) Drain any frames already sitting in the decoder (HEVC reorders
        //    B-frames, so one packet can produce 0..N output frames and the
        //    input buffer can fill up). If we only receive once and then read
        //    the next packet, avcodec_send_packet returns EAGAIN forever and
        //    we spin until av_read_frame hits EOF -> rewind -> looping a few
        //    frames. So: receive first, and send only when the decoder wants
        //    more input.
        int rec = avcodec_receive_frame(im.codecCtx, im.frame);
        if (rec >= 0) {
            if (nv12) {
                sws_scale(swsCtx, im.frame->data, im.frame->linesize, 0, im.height,
                          im.nv12Ptrs, im.nv12Lines);
                // 平面 0 = Y（每行 width 字节，height 行）
                // 平面 1 = 交织 UV（每行 width 字节，height/2 行）
                const int yBytes  = im.width;
                const int uvBytes = im.width;
                for (int y = 0; y < im.height; y++)
                    std::memcpy(out + (size_t)y * yBytes,
                                im.nv12Ptrs[0] + (size_t)y * im.nv12Lines[0], (size_t)yBytes);
                uint8_t* uv = out + (size_t)im.width * im.height;
                for (int y = 0; y < im.height / 2; y++)
                    std::memcpy(uv + (size_t)y * uvBytes,
                                im.nv12Ptrs[1] + (size_t)y * im.nv12Lines[1], (size_t)uvBytes);
            } else {
                sws_scale(swsCtx, im.frame->data, im.frame->linesize, 0, im.height,
                          im.dstPtrs, im.dstLines);
                const uint8_t* src = im.dstPtrs[0];
                const int rowBytes = im.width * 2;
                for (int y = 0; y < im.height; y++) {
                    std::memcpy(out + (size_t)y * rowBytes, src, (size_t)rowBytes);
                    src += im.dstLines[0];
                }
            }
            av_frame_unref(im.frame);
            return need;
        }
        if (rec != AVERROR(EAGAIN)) {
            // A real decode error (not "need more input"). Flush to recover.
            avcodec_flush_buffers(im.codecCtx);
            return 0;
        }

        // 2) Decoder wants more input: read the next packet.
        int r = av_read_frame(im.fmt, im.pkt);
        if (r < 0) {
            if (r == AVERROR_EOF) {
                if (!im.fileLoop) {
                    // 播放列表模式：本文件播完，不回绕，把 EOF 交给上层去换下一个文件
                    im.eof = true;
                    return 0;
                }
                // EOF: rewind and keep looping.
                avcodec_flush_buffers(im.codecCtx);
                av_seek_frame(im.fmt, im.streamIdx, 0, AVSEEK_FLAG_BACKWARD);
                avcodec_flush_buffers(im.codecCtx);
            } else {
                return 0;
            }
        } else if (im.pkt->stream_index == im.streamIdx) {
            int send = avcodec_send_packet(im.codecCtx, im.pkt);
            (void)send; // EAGAIN can't happen here since we just drained
        }
        av_packet_unref(im.pkt);
        // Loop back: try receive again (now either a buffered frame or EAGAIN
        // -> read the next packet, etc.)
    }
}

size_t VideoDecoder::readFrame(uint8_t* yuy2, size_t cap)
{
    return readFrameTo(yuy2, cap, false);
}

size_t VideoDecoder::readFrameNV12(uint8_t* nv12, size_t cap)
{
    return readFrameTo(nv12, cap, true);
}

size_t VideoDecoder::readCompressedFrame(uint8_t* out, size_t cap, bool* outIsKey)
{
    if (!m_pimpl || !m_pimpl->fmt || !m_pimpl->pkt)
        return 0;
    Impl& im = *m_pimpl;

    while (true) {
        im.annexB.clear();
        int r = av_read_frame(im.fmt, im.pkt);
        if (r < 0) {
            if (r == AVERROR_EOF && !im.fileLoop) {
                // 播放列表模式：本文件播完，不回绕，交给上层切下一个文件
                im.eof = true;
                return 0;
            }
            // EOF: rewind to the start and keep looping.
            av_seek_frame(im.fmt, im.streamIdx, 0, AVSEEK_FLAG_BACKWARD);
            avcodec_flush_buffers(im.codecCtx);
            r = av_read_frame(im.fmt, im.pkt);
            if (r < 0)
                return 0;
        }
        if (im.pkt->stream_index != im.streamIdx) {
            av_packet_unref(im.pkt);
            continue;
        }

        bool key = (im.pkt->flags & AV_PKT_FLAG_KEY) != 0;
        if (!key)
            key = packetHasKeyNal(im.pkt->data, im.pkt->size,
                                  im.codecCtx != nullptr &&
                                  im.codecCtx->codec_id == AV_CODEC_ID_HEVC);   // 裸流兜底

        // SPS/PPS 只在【关键帧】前内联，不再每帧注入。
        // 每帧注入会让 VLC 的 packetizer 每帧完整重解析一遍 SPS —— 实测
        // "Decoding VUI" 从 1.15 次/秒 涨到 30.3 次/秒，周期性触发解码侧
        // 重新配置，表现就是"画面跳一下"。
        // 参数集缺失时的兜底由摄像头源引擎（vcam_source.cpp BuildH264Au）
        // 统一负责：它保证开流首帧必为 IDR，因而参数集一定跟得上。
        // 若 codecpar->extradata 未提供参数集（裸 .h264 / TS），从本帧
        // Annex-B 数据中兜底提取。
        if (key && im.paramSets.empty()) {
            std::vector<uint8_t> tmp;
            avccToAnnexB(im.pkt->data, (size_t)im.pkt->size, tmp, im.pktIsAvcc);
            extractParamSetsFromAnnexB(tmp.data(), tmp.size(), im.paramSets);
        }
        if (key && !im.paramSets.empty())
            im.annexB.insert(im.annexB.end(), im.paramSets.begin(), im.paramSets.end());
        avccToAnnexB(im.pkt->data, (size_t)im.pkt->size, im.annexB, im.pktIsAvcc);
        av_packet_unref(im.pkt);

        if (im.annexB.empty())
            continue;
        if (im.annexB.size() > cap) {
            if (out && cap > 0)
                std::memcpy(out, im.annexB.data(), cap);
            if (outIsKey) *outIsKey = key;
            return cap;   // truncated, but caller can detect (rare)
        }
        if (out)
            std::memcpy(out, im.annexB.data(), im.annexB.size());
        if (outIsKey) *outIsKey = key;
        return im.annexB.size();
    }
}

// ---------------------------------------------------------------------------
// 视频文件探测（C 接口，见 frame_source.h 的说明）
//
// 为什么必须有这层：调用方（VNewCamBackend.exe）以前直接 `VideoDecoder dec;`
// 自己构造/析构这个 DLL 导出的 C++ 类，而本工程用静态 CRT（Debug /MTd、
// Release /MT）——每个模块各一套堆，跨模块的 C++ 对象/STL 成员释放会命中
// debug_heap.cpp:996 `_acrt_first_block == header`（Debug 必炸，Release 只是
// 因为都落在同一个进程堆才没暴露）。
// 现在把解码器的构造/析构留在库内，调用方只拿 POD 结果，彻底消除跨模块对象。
// ---------------------------------------------------------------------------
extern "C" VCAM_API int frame_source_probe_video(const char* utf8Path, VCAM_VIDEO_INFO* out)
{
    if (utf8Path == nullptr || out == nullptr)
        return 0;
    std::memset(out, 0, sizeof(*out));

    if (utf8Path[0] == '\0')
        return 0;

    VideoDecoder dec;                       // 构造/析构都在本模块内
    if (!dec.open(std::string(utf8Path)))
        return 0;

    const int w = dec.width();
    const int h = dec.height();
    if (w <= 0 || h <= 0)
        return 0;

    out->width  = w;
    out->height = h;
    out->fps    = dec.fps();
    const std::string name = dec.codecName();
    std::strncpy(out->codec, name.c_str(), sizeof(out->codec) - 1);
    out->codec[sizeof(out->codec) - 1] = '\0';
    return 1;
}
