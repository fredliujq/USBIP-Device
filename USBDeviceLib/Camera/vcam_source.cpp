// vcam_source.cpp —— 摄像头源引擎（见 SDK\Include\vcam_source.h）
//
// 把原先散在 VNewCam backend（vcambus_device.cpp）里的推流逻辑整体下沉到库内：
// 播放状态机 / 节拍 / 视频文件读取 / 解码转码 / H.264 访问单元组装 / 背压重试。
//
// 同时固化 2026-09-08 在测试程序 H264Camera 上验证通过的一套策略
// （实测 ffplay 115.4s / 3457 帧，零解码错误）：
//   AUD 注入 / SPS-PPS 仅 IDR 前 / 首帧必须 IDR / 开流 IDR hold / 背压 1ms。
//
// 2026-09-13 变更：视频路径不再回退彩条。彩条只在"未配视频文件"（显式彩条源）
// 时推送；配了视频文件但取不到帧（源未就绪 / 解码失败 / 文件打不开）时本轮不推帧，
// 主机保持黑屏。同时"开流 IDR hold"收缩为仅"有视频文件 + 有效格式为 H.264"才启用。

#include "vcam_source.h"

#include "vcam_camera.h"
#include "vcam_log.h"
#include "colorbar.h"
#include "frame_source.h"
#include "H264Encoder.h"
#include "H265Encoder.h"
#include "MjpegEncoder.h"

// 音频管（可选）：解码【同一视频文件】的音轨，供虚拟麦克风取用，
// 与视频共用同一播放头 —— 这是音视频同步的唯一保证。
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libswresample/swresample.h>
#include <libavutil/samplefmt.h>
#include <libavutil/channel_layout.h>
#include <libavutil/avutil.h>
#include <libavutil/mathematics.h>
#include <libavutil/error.h>
}

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

/* 库内订阅接口（由 vcam_camera.c 实现，不对外导出、不走 .def）：
 * 源引擎靠它拿到主机 SET_INTERFACE 开/关流事件 —— 这是判断"主机已停止播放"
 * 的唯一可靠依据，理由见 vcam_camera.c 里 VCamSlotWatchState 的注释。
 * 不能改成看 VCamCameraGetStreamCfg().Streaming：驱动那个位是粘滞的。 */
extern "C" void VCamSlotWatchState(ULONG port,
                                   void (CALLBACK *fn)(ULONG Port, LONG State, void *Ctx),
                                   void *ctx);

const int kDefaultIdrHoldMs    = 300;   // 开流后重复推首帧 IDR 的时长
const int kDefaultCrf          = 28;
const int kDefaultMjpegQuality = 95;

// 开流后"按墙钟强制 IDR"的持续窗口。
//
// 播放器打开后的接入窗口内必须能拿到 IDR，而按帧数算的 GOP 在这个窗口里不可靠 ——
// 转码跟不上时（4K 转码实测 16fps，标称 60fps）60 帧的 GOP 要等 3.75 秒，
// 更慢时十几秒，短窗口抓流甚至全程没有 IDR（参数集只跟 IDR 走）。
//
// 但也不能一直每秒插一个 IDR：IDR 是全帧内编码，码率是 P 帧的好几倍，长期下去
// 纯属浪费。过了接入窗口播放器已经在连续解码，不再需要密集 IDR，交回 x264 的
// gop_size 即可（等价于"跟随源的 GOP 节奏"）。
//
// 由 VCAM_SOURCE_DESC.IdrBurstMs 覆盖（backend 的"设置 → 编解码参数"）。
// 0 = 关闭密集 IDR。参数一律显式传入，不经环境变量。
const DWORD kDefaultIdrBurstMs = 3000;

// desc.IdrBurstMs -> 窗口长度。<0 = 默认；>=0 直接用（0 = 关闭）。
DWORD IdrBurstMsFromDesc(int descVal)
{
    return (descVal < 0) ? kDefaultIdrBurstMs : (DWORD)descVal;
}

// SDK desc.Format → VCAM_FMT_*
//   0=YUY2 1=MJPEG 2=H.264 4=NV12 5=H.265
//   3=旧双格式(MJPEG+H.264) / 6=H.264+MJPEG / 7=H.265+MJPEG
// 双格式返回的是【idx1】的格式 —— 与描述符里 bFormatIndex=1 那一腿一致
// （新双格式 idx1 = 压缩格式，旧双格式 idx1 = MJPEG）。
// 主机实际选定哪一路由 UVC COMMIT 决定（运行期查 sc.Format），不能拿这个
// 返回值当"当前该推什么"。
int SdkFmtToStreamFmt(int sdkFmt)
{
    switch (sdkFmt) {
    case 0:  return VCAM_FMT_YUY2;
    case 2:  return VCAM_FMT_H264;
    case 4:  return VCAM_FMT_NV12;
    case 5:  return VCAM_FMT_H265;
    case 6:  return VCAM_FMT_H264;  // 新双格式：idx1 = H.264（默认腿）
    case 7:  return VCAM_FMT_H265;  // 新双格式：idx1 = H.265（默认腿）
    case 3:  return VCAM_FMT_MJPEG;  // 旧双格式：idx1 = MJPEG
    case 1:
    default: return VCAM_FMT_MJPEG;
    }
}

// 双格式槽位（描述符声明了两路格式，主机 COMMIT 决定用哪一路）：
// 3 = 旧 MJPEG+H.264 / 6 = MJPEG+H.264 / 7 = MJPEG+H.265
bool IsDualFmtDesc(int sdkFmt)
{
    return sdkFmt == 3 || sdkFmt == 6 || sdkFmt == 7;
}

// 主机当前选定的格式：双格式按 COMMIT 结果，单格式就是 desc.Format 对应的格式。
// 【双格式摄像头选定一路之后，行为与该格式的单格式摄像头完全一致】—— 上层据此
// 只开这一条源（见 OpenSources），不为没连的那条腿保留解码链。
int HostSelectedFmt(ULONG port, int descFormat, ULONG* outIdx)
{
    if (outIdx != nullptr) *outIdx = 0;
    int f = SdkFmtToStreamFmt(descFormat);
    if (IsDualFmtDesc(descFormat)) {
        VCAM_STREAM_CFG sc;
        std::memset(&sc, 0, sizeof(sc));
        if (VCamCameraGetStreamCfg(port, &sc) == 0 && sc.Format != 0)
            f = (int)sc.Format;
        if (outIdx != nullptr) *outIdx = sc.FormatIndex;
    }
    return f;
}

// VCAM_FMT_* → 帧源 / 媒体层的格式串（见 frame_source.h）
const char* StreamFmtName(int f)
{
    switch (f) {
    case VCAM_FMT_YUY2:  return "yuy2";
    case VCAM_FMT_H264:  return "h264";
    case VCAM_FMT_H265:  return "h265";
    case VCAM_FMT_NV12:  return "nv12";
    case VCAM_FMT_MJPEG: return "mjpeg";
    default:             return "?";
    }
}

void PushStartCode(std::vector<uint8_t>& v)
{
    v.push_back(0); v.push_back(0); v.push_back(0); v.push_back(1);
}

// 从 Annex-B 访问单元【开头】提取 SPS(7)/PPS(8) NAL（连起始码一起）。
// 只取开头的连续参数集，遇到第一个非参数集 NAL 即停。
void ExtractParamSets(const uint8_t* d, size_t n, std::vector<uint8_t>& out)
{
    out.clear();
    size_t i = 0;
    while (i + 4 < n) {
        size_t sc;
        if      (d[i] == 0 && d[i+1] == 0 && d[i+2] == 0 && d[i+3] == 1) sc = 4;
        else if (d[i] == 0 && d[i+1] == 0 && d[i+2] == 1)                sc = 3;
        else break;
        const size_t nalStart = i + sc;
        if (nalStart >= n) break;
        const uint8_t t = d[nalStart] & 0x1F;
        if (t != 7 && t != 8) break;
        size_t j = nalStart + 1;
        while (j + 2 < n) {
            if (d[j] == 0 && d[j+1] == 0 &&
                (d[j+2] == 1 || (j + 3 < n && d[j+2] == 0 && d[j+3] == 1)))
                break;
            ++j;
        }
        if (j + 2 >= n) j = n;
        out.insert(out.end(), d + i, d + j);
        i = j;
    }
}

std::string WideToUtf8(const wchar_t* w)
{
    if (w == nullptr || w[0] == L'\0') return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string s((size_t)(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
    return s;
}

// ---- 音频管：解码同一视频文件的音轨（供虚拟麦克风取用）----
// 与视频共用同一个播放头（Source::playUs）：视频线程按墙钟推进播放头，
// 麦克风取数时把音频位置对齐到播放头 —— 音视频内容始终同步。
struct SourceAudio {
    AVFormatContext* fmt = nullptr;
    AVCodecContext*  dec = nullptr;
    SwrContext*      swr = nullptr;
    int              streamIdx = -1;
    int              outRate = 48000;
    int              outCh   = 2;
    std::vector<unsigned char> pcm;   // 已解码待取的 PCM（S16 交错）
    size_t           pos = 0;
    long long        posUs = 0;       // 已产出的音频媒体时间（微秒）
    // 播放列表：音频必须与视频【同一份列表、同样顺序】，并在各文件到尾时一并切
    // 到下一个 —— 否则视频播到第 2 个文件、音频还在循环第 1 个（旧 bug）。
    std::vector<std::string> paths;
    int              idx = 0;         // 当前正在播的文件下标
    bool             aligned = false; // 是否已做过一次"对齐到播放头"
    bool             dead = false;    // 列表全部打不开（不再尝试解码）
};

void AudioSeekToStart(SourceAudio* a)
{
    if (a->fmt == nullptr) return;
    if (avformat_seek_file(a->fmt, -1, INT64_MIN, 0, INT64_MAX, 0) < 0) {
        if (av_seek_frame(a->fmt, -1, 0, AVSEEK_FLAG_BYTE) < 0) return;
    }
    if (a->dec != nullptr) avcodec_flush_buffers(a->dec);
}

// 把音频位置 seek 到媒体时间 us（微秒）。us<=0 直接回到文件开头。
void AudioSeekToUs(SourceAudio* a, long long us)
{
    if (a->fmt == nullptr || a->streamIdx < 0) return;
    if (us <= 0) {
        AudioSeekToStart(a);
    } else {
        AVStream* st = a->fmt->streams[a->streamIdx];
        const int64_t ts = av_rescale_q(us, AV_TIME_BASE_Q, st->time_base);
        if (av_seek_frame(a->fmt, a->streamIdx, ts, AVSEEK_FLAG_BACKWARD) < 0)
            AudioSeekToStart(a);
    }
    if (a->dec != nullptr) avcodec_flush_buffers(a->dec);
    a->pcm.clear();
    a->pos = 0;
}

// 只关掉当前文件的解码链（保留 paths / 输出格式 / 索引）
void SourceAudioCloseCurrent(SourceAudio* a)
{
    if (a->swr) { swr_free(&a->swr); a->swr = nullptr; }
    if (a->dec) { avcodec_free_context(&a->dec); a->dec = nullptr; }
    if (a->fmt) { avformat_close_input(&a->fmt); a->fmt = nullptr; }
    a->streamIdx = -1;
    a->pcm.clear();
    a->pos = 0;
}

// 打开 paths[idx] 的解码链（重采样到 outRate/outCh）。成功返回 true。
bool SourceAudioOpenIndex(SourceAudio* a, int idx)
{
    SourceAudioCloseCurrent(a);
    if (idx < 0 || idx >= (int)a->paths.size())
        return false;
    a->idx = idx;
    const std::string& path = a->paths[idx];

    if (avformat_open_input(&a->fmt, path.c_str(), nullptr, nullptr) != 0)
        return false;
    if (avformat_find_stream_info(a->fmt, nullptr) < 0) {
        SourceAudioCloseCurrent(a);
        return false;
    }
    const AVCodec* codec = nullptr;
    a->streamIdx = av_find_best_stream(a->fmt, AVMEDIA_TYPE_AUDIO, -1, -1, &codec, 0);
    if (a->streamIdx < 0 || codec == nullptr) {   // 该文件没有音轨
        SourceAudioCloseCurrent(a);
        return false;
    }
    a->dec = avcodec_alloc_context3(codec);
    if (a->dec == nullptr ||
        avcodec_parameters_to_context(a->dec, a->fmt->streams[a->streamIdx]->codecpar) < 0 ||
        avcodec_open2(a->dec, codec, nullptr) < 0) {
        SourceAudioCloseCurrent(a);
        return false;
    }
    AVChannelLayout outLayout;
    av_channel_layout_default(&outLayout, a->outCh);
    if (swr_alloc_set_opts2(&a->swr, &outLayout, AV_SAMPLE_FMT_S16, a->outRate,
                            &a->dec->ch_layout, a->dec->sample_fmt, a->dec->sample_rate,
                            0, nullptr) < 0 || swr_init(a->swr) < 0) {
        SourceAudioCloseCurrent(a);
        return false;
    }
    return true;
}

// 切到播放列表里的下一个文件（与视频同序，循环）。全部打不开则标记 dead。
void SourceAudioNextFile(SourceAudio* a)
{
    const int n = (int)a->paths.size();
    if (n <= 0) { a->dead = true; return; }
    for (int k = 1; k <= n; ++k) {
        if (SourceAudioOpenIndex(a, (a->idx + k) % n))
            return;
    }
    a->dead = true;
}

SourceAudio* SourceAudioOpen(const std::vector<std::string>& paths, int rate, int ch)
{
    if (paths.empty()) return nullptr;
    SourceAudio* a = new SourceAudio();
    a->outRate = rate > 0 ? rate : 48000;
    a->outCh   = ch > 0 ? ch : 2;
    a->paths   = paths;

    // 从第 1 个文件起；若它没有音轨就顺次试后面的（与视频列表同序）。
    for (int i = 0; i < (int)a->paths.size(); ++i) {
        if (SourceAudioOpenIndex(a, i))
            return a;
    }
    delete a;
    return nullptr;
}

void SourceAudioClose(SourceAudio* a)
{
    if (a == nullptr) return;
    if (a->swr) swr_free(&a->swr);
    if (a->dec) avcodec_free_context(&a->dec);
    if (a->fmt) avformat_close_input(&a->fmt);
    delete a;
}

// 解码一帧并追加到 pcm；到文件尾自动循环。返回是否拿到数据。
int SourceAudioDecodeMore(SourceAudio* a)
{
    if (a->dead || a->fmt == nullptr)
        return 0;
    AVPacket* pkt = av_packet_alloc();
    AVFrame*  fr  = av_frame_alloc();
    int got = 0, tries = 0;
    if (pkt == nullptr || fr == nullptr) {
        if (pkt) av_packet_free(&pkt);
        if (fr)  av_frame_free(&fr);
        return 0;
    }
    while (!got && tries++ < 64) {
        int r = av_read_frame(a->fmt, pkt);
        if (r < 0) {                       // 本文件到尾 → 切到列表下一个（与视频同序）
            av_packet_unref(pkt);
            SourceAudioNextFile(a);
            if (a->dead) break;
            continue;
        }
        if (pkt->stream_index != a->streamIdx) { av_packet_unref(pkt); continue; }
        r = avcodec_send_packet(a->dec, pkt);
        av_packet_unref(pkt);
        if (r < 0) continue;
        r = avcodec_receive_frame(a->dec, fr);
        if (r == 0) {
            int outSamples = swr_get_out_samples(a->swr, fr->nb_samples);
            if (outSamples > 0) {
                size_t need = (size_t)outSamples * (size_t)a->outCh * 2u;
                std::vector<unsigned char> tmp(need);
                unsigned char* outPtr[1] = { tmp.data() };
                int n = swr_convert(a->swr, (uint8_t**)outPtr, outSamples,
                                    (const uint8_t**)fr->data, fr->nb_samples);
                if (n > 0)
                    a->pcm.insert(a->pcm.end(), tmp.begin(),
                                  tmp.begin() + (size_t)n * (size_t)a->outCh * 2u);
            }
            got = 1;
        } else if (r != AVERROR(EAGAIN)) {
            SourceAudioNextFile(a);        // 解码到尾/出错：切下一个文件
            if (a->dead) break;
        }
    }
    av_packet_free(&pkt);
    av_frame_free(&fr);
    return got;
}

void SourceAudioRead(SourceAudio* a, unsigned char* dst, int bytes)
{
    int guard = 0;
    while ((int)(a->pcm.size() - a->pos) < bytes && guard++ < 32) {
        if (!SourceAudioDecodeMore(a)) break;
    }
    size_t avail = a->pcm.size() - a->pos;
    int n = (avail < (size_t)bytes) ? (int)avail : bytes;
    if (n > 0) {
        memcpy(dst, a->pcm.data() + a->pos, (size_t)n);
        a->pos += (size_t)n;
    }
    if (n < bytes) memset(dst + n, 0, (size_t)(bytes - n));   // 不足补静音
    if (a->pos > (1u << 20)) {                                // 回收已消费前缀
        a->pcm.erase(a->pcm.begin(), a->pcm.begin() + (long)a->pos);
        a->pos = 0;
    }
}

// 把音频内容位置【解码并丢弃】到 targetUs（微秒）。不 seek —— seek 在播放列表 /
// 循环边界容易落到文件外而弹回开头（旧 bug）。posUs 随之更新。
void SkipAudioTo(SourceAudio* a, long long targetUs)
{
    const int bps = a->outRate * a->outCh * 2;
    if (bps <= 0) return;
    unsigned char junk[4096];
    int guard = 0;
    while (a->posUs < targetUs && !a->dead && guard++ < 200000) {
        const long long remain = targetUs - a->posUs;
        int want = (int)(remain * bps / 1000000LL);
        if (want <= 0) break;
        if (want > (int)sizeof(junk)) want = (int)sizeof(junk);
        SourceAudioRead(a, junk, want);
        a->posUs += (long long)want * 1000000LL / bps;
    }
}

// ---- 引擎实例 ----
struct Source {
    ULONG                       port = 0;
    VCAM_SOURCE_DESC            d;
    std::atomic<bool>           run{false};
    std::atomic<bool>           playing{false};
    // 主机开/关流（由 VCamSlotWatchState 回调写入，事件驱动，唯一可靠依据）
    std::atomic<int>            hostOpen{0};   // 1 = SET_INTERFACE alt>=1
    std::atomic<int>            evtSeen{0};    // 已收到过至少一次 SET_INTERFACE
    std::thread                 th;

    // 播放列表（UTF-8 路径，按顺序循环播放）。
    //   mx   : 保护 paths；推流线程在开流时读，VCamCameraSetSourcePlaylist 从
    //          IPC 线程写（并顺带替换已开帧源的列表）。
    //   pathCount : 单独用原子量，给 HasVideo() 做无锁判断。
    std::mutex                  mx;
    std::vector<std::string>    paths;
    std::atomic<int>            pathCount{0};

    // 帧源（仅播放期间非空）
    frame_source_t*             srcRaw  = nullptr;   // yuy2 / nv12 / mjpeg / h264 转码回退
    frame_source_t*             srcH264 = nullptr;   // h264 直通
    frame_source_t*             srcH265 = nullptr;   // h265 直通
    H264Encoder                 h264Enc;
    H265Encoder                 h265Enc;  // 仅 H.265 彩条用（未配视频文件时现场编码）
    MjpegEncoder                mjpegEnc;
    // srcRaw 实际产出的是什么格式（VCAM_FMT_*）。各取帧分支靠它判断能不能用：
    // 把 NV12 字节当 YUY2 喂给编码器会编出"上部彩点、下部绿块"的废帧。
    int                         rawFmt = 0;
    // 当前【已打开】的源是为哪个格式开的（VCAM_FMT_*，0=未开）。双格式摄像头
    // 选定一路后就只开那一路的源；主机换腿时关掉旧的、按新格式重开。
    int                         openFmt = 0;

    // 缓冲
    std::vector<uint8_t>        buf;      // 源帧
    std::vector<uint8_t>        encBuf;   // 编码输出
    std::vector<uint8_t>        au;       // 最终要推的访问单元
    std::vector<uint8_t>        cbYuy2;   // 彩条 YUY2（每帧现生成，见 TakeColorbar）
    std::vector<uint8_t>        cbNv12;   // NV12 彩条（由 YUY2 转换得到）
    std::vector<uint8_t>        cbJpeg;   // MJPEG 彩条的编码缓冲 / 结果
    // 动态彩条的帧序号（每帧 +1）：驱动游标位置与底部计数带的底色
    uint64_t                    barIdx = 0;
    std::vector<uint8_t>        paramSets;// SPS/PPS（首帧 IDR 提取后复用）
    std::vector<uint8_t>        paramSets265; // HEVC 的 VPS/SPS/PPS（首帧提取后复用）
    std::vector<uint8_t>        firstIdr; // 开流首个 IDR（用于 hold 期间重复推）
    /* 开流接入窗口（等首帧 / IDR hold 重复推首帧期间）= true：
     * 麦克风在此期间送【静音】、播放头不动 —— 音频内容从 0 与视频同一起点
     * 开始，天然同步；否则接入窗口里音频先播了几百毫秒，之后永远差一截，
     * 视频只能丢帧追赶（丢帧又会切断 H.264 参考链导致花屏）。 */
    std::atomic<bool>           audioHold{false};
    ULONGLONG                   playStartMs = 0;   // 播放头归零时的墙钟（时钟对账用）

    // 状态
    bool                        firstFrame = true;
    unsigned                    dropUntilKey = 0;  // 诊断：开流后因"首帧必须 IRAP"丢弃的帧数
    int                         lastFmt = 0;
    int                         lastSrc = 0;   // 0=无 1=彩条 2=视频文件
    LONG                        pushErr = 0;
    FILE*                       dump = nullptr;
    // 目标 IDR 间隔（墙钟 ms；0 = 不按时间强制）与上次产出关键帧的时刻。
    // x264 的 gop_size 只能按"帧数"限制 IDR，转码跟不上时实际帧率远低于标称
    // 帧率，光靠它会把 IDR 的真实间隔拉长好几倍。
    DWORD                       keyIntervalMs = 0;
    ULONGLONG                   lastKeyMs = 0;
    ULONGLONG                   idrBurstEndMs = 0;   // 墙钟强制 IDR 的截止时刻
    DWORD                       idrBurstMs = kDefaultIdrBurstMs;   // 窗口长度，0 = 关闭
    // 当前是否已按"有视频文件"打开了帧源。运行期播放列表可能从空变成有文件
    // （挂载时没配、之后在界面上加了），靠它发现这种变化并补开帧源。
    bool                        hasVideoOpen = false;

    // ---- PULL 模式（VCAM_SOURCE_DESC.IsoMode == 1）----
    // 产帧线程不主动推帧，只把"最新一帧"放进 latestAu；驱动按 URB 到达时
    // 经 VCamSourceFetchFrame 取走。两边因此解耦：编码跟不上时主机重复拿
    // 上一帧，而不是被背压阻塞住产帧线程（PUSH 模式下的那段重试逻辑不再走）。
    bool                        pullMode = false;
    std::mutex                  fetchMx;      // 保护下面三个成员
    std::vector<uint8_t>        latestAu;     // 产帧线程写入的最新一帧
    bool                        latestTaken = true;  // 最新帧是否已被取走
    std::condition_variable     fetchCv;      // 取走后唤醒被背压的产帧线程
    std::atomic<unsigned long>  pullProd{0};  // 产帧次数（诊断用）
    std::atomic<unsigned long>  pullMiss{0};  // 取帧失败次数（诊断用）
    std::atomic<unsigned long>  pushFail{0};  // 推帧失败次数（含背压放弃，诊断用）
    std::vector<uint8_t>        fetchBuf;     // 取帧时拷贝到这里交付（防改写）
    // 诊断：PULL 取帧速率与命中率（每秒打印一次）。用来验证"URB 周转率远高于
    // 产帧率"这个前提 —— 取帧次数远大于命中数就说明驱动在空转（CPU 高的来源）。
    std::atomic<unsigned long>  pullFetch{0};
    std::atomic<unsigned long>  pullHit{0};
    unsigned long               pullStatMs = 0;
    /* 统计窗口内累计的【实际播放】时长(ms) 与上一拍 tick。
     * 帧数只在"主机在播"时累加，分母就必须同样是播放时长 —— 用墙钟会把关流
     * 空档算进分母、把均值稀释成"帧率不准"（见 SourceThread 里的统计块）。 */
    unsigned long               pullStatPlayMs = 0;
    unsigned long               pullStatLastMs = 0;

    // ---- 音频（可选）+ 统一播放头（音视频同步）----
    //   audio    : 非空 = 已打开音频管（与视频同一文件）；
    //   audioMx  : 保护 audio 指针与取数（推流线程开/关，麦克风线程取数）；
    //   playUs   : 媒体播放头（微秒）。视频线程按墙钟推进；麦克风取数时把音频
    //              位置对齐到它 —— 两边看同一个头，因此内容始终同步。
    SourceAudio*                audio = nullptr;
    std::mutex                  audioMx;
    std::atomic<long long>      playUs{0};
    ULONGLONG                   playTickMs = 0;   // 播放头上一次的墙钟基准
    // 最近一次音频取数时刻（ms）。音频在流时播放头由音频推进，墙钟不再推。
    std::atomic<unsigned long long> lastAudioReadMs{0};
};

Source* g_src[17] = { nullptr };   // port 1..16

Source* FindSrc(ULONG port)
{
    if (port == 0 || port > 16) return nullptr;
    return g_src[port];
}

// 主机开/关流回调（运行在库内 EvtThread，只写两个原子量，必须尽快返回）
void CALLBACK OnHostState(ULONG port, LONG state, void* ctx)
{
    (void)port;
    Source* s = static_cast<Source*>(ctx);
    if (s == nullptr) return;
    s->hostOpen.store(state == (LONG)VCAM_CAM_STATE_OPENED ? 1 : 0);
    s->evtSeen.store(1);
}

// 主机是否在播放：
//   收到过 SET_INTERFACE 事件 → 以事件为准（hostOpen）；
//   一次事件都没收到过（老驱动 / 边缘路径）→ 退回 sc.Streaming 起步。
// sc.Streaming 已被库按事件修正过（vcam_camera.c GetStreamCfg 末尾），但事件
// 直达更快也更准：它在 EvtThread 里就已经翻转，不必等下一次查询。
bool HostPlaying(const Source& s, const VCAM_STREAM_CFG& sc)
{
    if (s.evtSeen.load() != 0)
        return s.hostOpen.load() != 0;
    return sc.Streaming != 0;
}

// ---- H.264 访问单元组装（核心：AUD + SPS/PPS 策略）----
//   auIn : 一个完整访问单元（Annex-B，可能已自带 SPS/PPS）
//   key  : 是否关键帧
// 输出：AUD + （条件）SPS/PPS + auIn
void BuildH264Au(Source& s, const uint8_t* auIn, size_t n, bool key,
                 std::vector<uint8_t>& paramSetsOut)
{
    if (s.paramSets.empty())
        ExtractParamSets(auIn, n, s.paramSets);

    s.au.clear();

    // ① AUD（nal 9）：每个 AU 一个。
    //    primary_pic_type 占高 3 位：0=I(0x10)，1=I/P(0x30)。
    PushStartCode(s.au);
    s.au.push_back(0x09);
    s.au.push_back(key ? 0x10 : 0x30);

    // ② SPS/PPS：只在 IDR 前 / 本轮首帧 内联。
    //    每帧注入会让 VLC 的 packetizer 每帧重解析 SPS（实测 "Decoding VUI"
    //    从 1.15 次/秒 涨到 30.3 次/秒），周期性触发解码侧重配置 = "画面跳一下"。
    //    首帧必为 IDR（见 TakeFrame 的 firstFrame 保护），所以参数集一定跟得上。
    // 若上游（直通路径的 VideoDecoder）已经在关键帧前内联过参数集，就不要
    // 再重复插一份（重复参数集合法但纯属浪费）。
    bool alreadyHasParam = false;
    {
        size_t i = 0;
        while (i + 4 < n) {
            size_t sc;
            if      (auIn[i] == 0 && auIn[i+1] == 0 && auIn[i+2] == 0 && auIn[i+3] == 1) sc = 4;
            else if (auIn[i] == 0 && auIn[i+1] == 0 && auIn[i+2] == 1)                   sc = 3;
            else break;
            if (i + sc >= n) break;
            const uint8_t t = auIn[i + sc] & 0x1F;
            if (t != 7 && t != 8) break;
            alreadyHasParam = true;
            break;
        }
    }

    const bool needParam = (key || s.firstFrame) && !alreadyHasParam;
    if (needParam && !s.paramSets.empty())
        s.au.insert(s.au.end(), s.paramSets.begin(), s.paramSets.end());

    s.au.insert(s.au.end(), auIn, auIn + n);
    paramSetsOut = s.paramSets;
}

// ---- H.265 / HEVC 访问单元组装 ----
// 与 H.264 的差异（必须分开处理，不能复用 BuildH264Au）：
//   · NAL 头 2 字节，nal_unit_type 在 byte0 的高 6 位：(b0 >> 1) & 0x3F
//     （H.264 是 1 字节头、低 5 位 b0 & 0x1F）
//   · 参数集：32=VPS / 33=SPS / 34=PPS（H.264 是 7=SPS / 8=PPS）
//   · AUD：nal 35 → byte0 = (35<<1) = 0x46，byte1 = nuh_layer_id(0)<<3 | tid_plus1(1) = 0x01
// HEVC 关键帧判定在媒体层用 AV_PKT_FLAG_KEY（见 VideoDecoder::readCompressedFrame）。
void ExtractParamSets265(const uint8_t* d, size_t n, std::vector<uint8_t>& out)
{
    out.clear();
    size_t i = 0;
    while (i + 4 < n) {
        size_t sc;
        if      (d[i] == 0 && d[i+1] == 0 && d[i+2] == 0 && d[i+3] == 1) sc = 4;
        else if (d[i] == 0 && d[i+1] == 0 && d[i+2] == 1)                sc = 3;
        else break;
        const size_t nalStart = i + sc;
        if (nalStart >= n) break;
        const uint8_t t = (uint8_t)((d[nalStart] >> 1) & 0x3F);
        if (t != 32 && t != 33 && t != 34) break;   // VPS / SPS / PPS
        size_t j = nalStart + 2;
        while (j + 2 < n) {
            if (d[j] == 0 && d[j+1] == 0 &&
                (d[j+2] == 1 || (j + 3 < n && d[j+2] == 0 && d[j+3] == 1)))
                break;
            ++j;
        }
        if (j + 2 >= n) j = n;
        out.insert(out.end(), d + i, d + j);
        i = j;
    }
}

void BuildH265Au(Source& s, const uint8_t* auIn, size_t n, bool key)
{
    if (s.paramSets265.empty())
        ExtractParamSets265(auIn, n, s.paramSets265);

    s.au.clear();

    // ① AUD（nal 35）：与 H.264 同为"每 AU 一个"，供 VLC 的 packetizer 切 AU。
    PushStartCode(s.au);
    s.au.push_back(0x46);                       // (35<<1) | nuh_layer_id 高位
    s.au.push_back(0x01);                       // nuh_layer_id(0)<<3 | nuh_temporal_id_plus1(1)
    s.au.push_back(key ? 0x10 : 0x30);          // pic_type：0=I(0x10) / 1=I,P(0x30)

    // ② VPS/SPS/PPS：只在 IDR / 本轮首帧内联（与 H.264 同策略，避免每帧重解析参数集）
    bool alreadyHasParam = false;
    {
        size_t i = 0;
        while (i + 4 < n) {
            size_t sc;
            if      (auIn[i] == 0 && auIn[i+1] == 0 && auIn[i+2] == 0 && auIn[i+3] == 1) sc = 4;
            else if (auIn[i] == 0 && auIn[i+1] == 0 && auIn[i+2] == 1)                   sc = 3;
            else break;
            if (i + sc >= n) break;
            const uint8_t t = (uint8_t)((auIn[i + sc] >> 1) & 0x3F);
            if (t != 32 && t != 33 && t != 34) break;
            alreadyHasParam = true;
            break;
        }
    }

    const bool needParam = (key || s.firstFrame) && !alreadyHasParam;
    if (needParam && !s.paramSets265.empty())
        s.au.insert(s.au.end(), s.paramSets265.begin(), s.paramSets265.end());

    s.au.insert(s.au.end(), auIn, auIn + n);
}

// 推一帧（含背压重试）。
void PushFrame(Source& s, const uint8_t* p, size_t n, int wantFmt)
{
    // 尺寸上界按格式区分：YUY2 是原始帧，一帧 W*H*2 字节；NV12 是 W*H*3/2；
    // MJPEG/H.264/H.265 是压缩帧，以 W*H 为上界（与 vcam_camera.c 的
    // VCamCameraPushFrame 一致）。不能统一用 W*H：YUY2 帧恒大于 W*H，
    // 会被整帧丢弃 → 主机侧完全无画面。
    const size_t maxFrame = (wantFmt == VCAM_FMT_YUY2)
                                ? (size_t)s.d.Width * (size_t)s.d.Height * 2
                            : (wantFmt == VCAM_FMT_NV12)
                                ? (size_t)s.d.Width * (size_t)s.d.Height * 3 / 2
                                : (size_t)s.d.Width * (size_t)s.d.Height;
    if (n == 0 || n > maxFrame) return;
    s.pullProd.fetch_add(1, std::memory_order_relaxed);   // 两种模式共用的产帧计数
    /* 统计从【主机真正打开流之后】才起算。
     *
     * 不能从"上层第一次推帧"起算：未收到 SET_INTERFACE 时 HostPlaying 默认
     * 认为在播，上层于是开始推帧，但那段时间主机并没有消费、源也刚启动，
     * 产帧天然慢 —— 这段被算进首窗口，把它拉到 53（之后稳定 60）。
     * 等 hostOpen 置位（= 主机 SET_INTERFACE alt>=1）再起算，窗口里才都是
     * 有效的播放时间。0 = 尚未起算，统计块据此跳过。 */
    if (s.pullStatMs == 0 && s.evtSeen.load() != 0 && s.hostOpen.load() != 0) {
        s.pullStatMs = (unsigned long)GetTickCount64();
    }

    // PULL 模式：不主动推，把最新一帧放槽里等驱动来取（见 VCamSourceFetchFrame）。
    // 这里【不能】保留下面的背压重试：PULL 下驱动不会因为本线程没推而积压，
    // 本线程一旦在这里等待就成了纯粹的阻塞（产帧停止 → 主机永远拿旧帧）。
    if (s.pullMode) {
        /* 【不要再自增一次 pullProd】函数开头已经计过（两种模式共用），
         * 这里再计一次会让 PULL 模式的"产帧"恒为真实值的 2 倍，
         * 于是每分钟那行统计里"产帧"与"命中"的比值（同步率）完全失真，
         * 排查时会得出"产帧远超命中/驱动在空转"这类错误结论。 */
        std::unique_lock<std::mutex> lk(s.fetchMx);
        /* 【背压】上一帧还没被驱动取走就等 —— 绝不能直接覆盖：H.264 丢一帧
         * 必然花屏（P 帧参考链断裂）。旧版本就是直接 assign，60fps 源下每秒
         * 丢十几帧，画面花掉。
         * 等"被取走"（FetchFrame 里 notify）或退出信号；500ms 只是兜底，
         * 避免主机异常不再取帧时把产帧线程永久卡住。 */
        s.fetchCv.wait_for(lk, std::chrono::milliseconds(500), [&s] {
            return s.latestTaken || !s.run.load() || !s.playing.load();
        });
        if (!s.run.load()) return;
        s.latestAu.assign(p, p + n);
        s.latestTaken = false;   // 新帧就位，等驱动来取（取走后置回 true）
        return;
    }

    // 背压重试必须有退出条件：主机关流后驱动的 pending 缓冲再无人消费，
    // PushFrame 会一直返回 ERROR_BUSY。无条件重试的话本线程永远回不到主循环
    // 的状态检查点 —— 既不会停止推流，也会让 CloseSource 的 join 卡死
    // （表现就是"关了播放器还显示推流中" + "摄像头卸不掉"）。
    const auto giveUpAt = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(1000);

    for (;;) {
        if (!s.run.load()) return;                                   // 正在关闭
        if (s.evtSeen.load() != 0 && s.hostOpen.load() == 0) return; // 主机已停
        LONG r = VCamCameraPushFrame(s.port, p, (ULONG)n);
        if (r == 0) {
            if (s.pushErr != 0)
                VCamLogLine("[VCamSrc] port=%u 推帧恢复正常", s.port);
            s.pushErr = 0;

            if (s.dump != nullptr && wantFmt == VCAM_FMT_H264) {
                fwrite(p, 1, n, s.dump);
                fflush(s.dump);
            }
            return;
        }
        /* 推帧失败（含下文的 ERROR_BUSY 背压）：计数，用来区分"源产不出帧"
         * 与"帧产出来了但推不进驱动"。 */
        s.pushFail.fetch_add(1, std::memory_order_relaxed);
        if (r == 170) {   // ERROR_BUSY：驱动 PendingBuffer 满
            if (std::chrono::steady_clock::now() >= giveUpAt) {
                VCamLogLine("[VCamSrc] port=%u 推帧背压超过 1s，放弃本帧", s.port);
                return;
            }
            // 用 1ms 而不是 0：sleep(0) 只让给同优先级线程，会退化成占核忙等，
            // 反而拖慢驱动的工作线程；1ms 对 33ms 的帧周期完全无感。
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        if (r != s.pushErr) {
            VCamLogLine("[VCamSrc] port=%u PushFrame 失败 rc=0x%08lX len=%zu",
                        s.port, (ULONG)r, n);
            s.pushErr = r;
        }
        return;
    }
}

void CloseSources(Source& s)
{
    if (s.srcRaw)  { frame_source_close(s.srcRaw);  s.srcRaw  = nullptr; }
    if (s.srcH264) { frame_source_close(s.srcH264); s.srcH264 = nullptr; }
    if (s.srcH265) { frame_source_close(s.srcH265); s.srcH265 = nullptr; }
    s.rawFmt  = 0;   // 源已关：格式标记必须复位，否则下次开流前 TakeFrame 会误判
    s.openFmt = 0;   // 同上：下次开流要按当时的选定格式重新开
}

// 是否配置了视频文件（未配置 = 彩条源）。
// 播放列表非空即为"配了视频文件"；单文件（VideoPath）在开流时也会被收进列表，
// 所以这里只看列表个数。
bool HasVideo(const Source& s)
{
    return s.pathCount.load() > 0;
}

std::vector<std::string> SnapshotPaths(Source& s);   // 前向声明（定义见本文件后面）

// ---- 音频管开/关（与视频源同生共死，取播放列表首个文件）----
// 【注意】OpenAudio 内部会取 s.mx（SnapshotPaths），调用处不得持 s.mx。
void OpenAudio(Source& s)
{
    // 【已废弃】音频已改为与视频【同一个解码】产出（frame_source_read_audio），
    // 不再单独打开第二份文件 —— 两条读取链正是之前音视频不同步的根源。
    // 本函数保留空实现以免改动调用点；后续可整体删除。
    (void)s;
    return;
    if (!s.d.AudioEnabled)
        return;
    std::vector<std::string> paths = SnapshotPaths(s);
    if (paths.empty())
        return;
    const int rate = s.d.AudioRate > 0 ? s.d.AudioRate : 48000;
    const int ch   = s.d.AudioChannels > 0 ? s.d.AudioChannels : 2;
    SourceAudio* nu = SourceAudioOpen(paths, rate, ch);   // 传整张列表，音频跟随视频同序切换
    {
        std::lock_guard<std::mutex> lk(s.audioMx);
        if (s.audio) { SourceAudioClose(s.audio); s.audio = nullptr; }
        s.audio = nu;
    }
    if (nu)
        VCamLogLine("[VCamSrc] port=%u 音频已打开：%dHz/%dch（源 %s）",
                    s.port, rate, ch, paths.front().c_str());
    else
        VCamLogLine("[VCamSrc] port=%u 音频未打开（文件无音轨 / 打不开）", s.port);
}

void CloseAudio(Source& s)
{
    std::lock_guard<std::mutex> lk(s.audioMx);
    if (s.audio) { SourceAudioClose(s.audio); s.audio = nullptr; }
}

// 取一份当前播放列表的拷贝（UTF-8）。调用方负责之后按它开帧源。
std::vector<std::string> SnapshotPaths(Source& s)
{
    std::lock_guard<std::mutex> lk(s.mx);
    return s.paths;
}

// 取一帧。返回 false 表示本轮无帧 —— 可能是源还没就绪、解码失败，或本来就没配
// 视频文件；由调用方决定后续动作：有文件时保持黑屏（不推帧），无文件时才用彩条。
bool TakeFrame(Source& s, int wantFmt, bool fmtChanged)
{
    const bool hasVideo = HasVideo(s);

    // ---- H.264 直通：源本身就是 H.264 且分辨率一致 ----
    if (hasVideo && s.srcH264 != nullptr && wantFmt == VCAM_FMT_H264) {
        int keyFlag = 0;
        const size_t n = frame_source_read_next(s.srcH264, s.buf.data(),
                                               (int)s.buf.size(), &keyFlag);
        const bool key = (keyFlag != 0);
        // 开流首帧必须是 IDR：否则主机从 P 帧接入，既无 SPS/PPS 也无参考帧，
        // 会持续 "non-existing PPS 0 referenced" 直到下一个 IDR。
        if (n == 0) return false;
        if (s.firstFrame && !key) return false;      // 丢掉，继续等到 IDR

        BuildH264Au(s, s.buf.data(), n, key, s.paramSets);
        s.firstFrame = false;
        s.lastSrc = 2;
        return true;
    }

    // ---- H.265 直通：源本身就是 HEVC 且分辨率一致 ----
    // 本库不提供 HEVC 编码器，所以 H.265 只有直通一条路；非 HEVC 源文件在
    // MediaPipeline::openFileSource 的直通判定处就会被拒，表现为无帧（黑屏），
    // 不会误把 HEVC 当别的格式推出去。
    if (hasVideo && s.srcH265 != nullptr && wantFmt == VCAM_FMT_H265) {
        int keyFlag = 0;
        const size_t n = frame_source_read_next(s.srcH265, s.buf.data(),
                                               (int)s.buf.size(), &keyFlag);
        const bool key = (keyFlag != 0);
        if (n == 0) return false;
        if (s.firstFrame && !key) {
            /* 诊断：开流后还没拿到 IRAP。这里丢掉的每一帧，就是"主机迟迟不
             * 出图"的那段时间 —— 一直丢到本文件的下一个 IRAP 为止（GOP 越大
             * 等越久）。丢第一帧时打一句，可与日志里"播放状态 = OPENED"的
             * 时间戳相减，直接算出等待时长。 */
            if (s.dropUntilKey++ == 0)
                VCamLogLine("[VCamSrc] port=%u H.265 开流：首帧非 IRAP，"
                            "开始等待下一个关键帧（期间产帧被丢弃）", s.port);
            return false;
        }

        BuildH265Au(s, s.buf.data(), n, key);
        if (s.firstFrame) {
            VCamLogLine("[VCamSrc] port=%u H.265 首帧推出：key=%d "
                        "参数集(VPS/SPS/PPS)=%zu 字节，开流后丢弃 %u 帧",
                        s.port, key ? 1 : 0, s.paramSets265.size(), s.dropUntilKey);
        }
        s.firstFrame = false;
        s.lastSrc = 2;
        return true;
    }

    // ---- MJPEG 单格式：帧源即压缩帧（JPEG），直接转发 ----
    // 这里不能把 JPEG 字节当 YUY2 再走下方 mjpegEnc 重编码：那会把压缩数据当
    // 像素喂给编码器，编出的帧"上部是彩点、下部是绿块"（帧尾是未填过的 0 缓冲，
    // YUY2 全 0 转 RGB 恰为绿色）。JPEG 帧互相独立、无 H.264 参考链顾虑，
    // 用最新覆盖帧语义直通即可。
    if (hasVideo && s.rawFmt == VCAM_FMT_MJPEG && s.srcRaw != nullptr &&
        wantFmt == VCAM_FMT_MJPEG) {
        const size_t n = frame_source_get(s.srcRaw, s.buf.data(), (int)s.buf.size());
        if (n == 0) return false;
        s.au.assign(s.buf.begin(), s.buf.begin() + (ptrdiff_t)n);
        s.firstFrame = false;
        s.lastSrc = 2;
        return true;
    }

    // ---- 需要本库编码：H.264 单格式，或旧双格式（MJPEG+H.264）的 idx2 腿 ----
    // 【必须限定 rawFmt == YUY2】：新双格式（NV12 + H.264/H.265）的 srcRaw 是
    // 按 NV12 打开的，把 NV12 字节当 YUY2 送进编码器只会编出废帧。
    if (hasVideo && s.srcRaw != nullptr && s.rawFmt == VCAM_FMT_YUY2 &&
        (wantFmt == VCAM_FMT_H264 || wantFmt == VCAM_FMT_MJPEG)) {
        const size_t n = frame_source_get(s.srcRaw, s.buf.data(), (int)s.buf.size());
        if (n == 0) return false;

        if (wantFmt == VCAM_FMT_H264) {
            // 彩条与视频共用一个编码器实例：刚从彩条切到视频那一帧必须强制
            // IDR，否则视频首帧被编成 P 帧去参考彩条 IDR，主机拿不到正确
            // 参考帧 → 开头几十帧全废。
            //
            // 再叠一个【墙钟】上限：x264 的 gop_size 也是按帧数算的，只有实时跟得
            // 上时才等价于"每秒一个 IDR"。转码跟不上时（4K60 HEVC 软解 + 4K x264
            // 编码，实测只有个位数 fps），60 帧的 GOP 意味着 IDR 的真实间隔被拉到
            // 十几秒 —— 播放器要等这么久才出图，短窗口抓流则全程拿不到 SPS/PPS
            //（参数集只跟着 IDR 走，见 H264Encoder.cpp 的 repeat_headers）。
            const bool byTime = s.keyIntervalMs > 0 &&
                                GetTickCount64() < s.idrBurstEndMs &&
                                (GetTickCount64() - s.lastKeyMs) >= s.keyIntervalMs;
            const bool needKey = fmtChanged || (s.lastSrc != 2) || s.firstFrame || byTime;
            const size_t en = s.h264Enc.encode(s.buf.data(), s.encBuf.data(),
                                               s.encBuf.size(), needKey);
            if (en == 0) return false;
            BuildH264Au(s, s.encBuf.data(), en, needKey, s.paramSets);
            if (needKey)
                s.lastKeyMs = GetTickCount64();
            s.firstFrame = false;
            s.lastSrc = 2;
            return true;
        }

        const size_t en = s.mjpegEnc.encode(s.buf.data(), s.encBuf.data(),
                                            s.encBuf.size());
        if (en == 0) return false;
        s.au.assign(s.encBuf.begin(), s.encBuf.begin() + (ptrdiff_t)en);
        s.firstFrame = false;
        s.lastSrc = 2;
        return true;
    }

    // ---- YUY2 单格式：帧源输出即目标格式 ----
    if (hasVideo && s.srcRaw != nullptr && s.rawFmt == VCAM_FMT_YUY2 &&
        wantFmt == VCAM_FMT_YUY2) {
        const size_t n = frame_source_get(s.srcRaw, s.buf.data(), (int)s.buf.size());
        if (n == 0) return false;
        s.au.assign(s.buf.begin(), s.buf.begin() + (ptrdiff_t)n);
        s.firstFrame = false;
        s.lastSrc = 2;
        return true;
    }

    // ---- NV12（单格式，或新双格式的 idx1 腿）：帧源输出即目标格式
    //      （半平面 4:2:0，W*H*3/2）----
    if (hasVideo && s.srcRaw != nullptr && s.rawFmt == VCAM_FMT_NV12 &&
        wantFmt == VCAM_FMT_NV12) {
        const size_t n = frame_source_get(s.srcRaw, s.buf.data(), (int)s.buf.size());
        if (n == 0) return false;
        s.au.assign(s.buf.begin(), s.buf.begin() + (ptrdiff_t)n);
        s.firstFrame = false;
        s.lastSrc = 2;
        return true;
    }

    return false;   // 本轮无帧（见函数头注释）
}

// 彩条源：仅当【未配置视频文件】时由 SourceThread 调用。
// 视频路径永远不走这里 —— 取不到帧就保持黑屏，绝不合成假画面。
//
// 彩条是【动态】的：每帧当场重新生成（横向扫描游标 + 底部帧计数带，见 colorbar.h
// 的 colorbar_fill_dynamic），所以不再像以前那样"先渲染一张静态图、之后反复推它"。
// 三种格式都用【当前这一帧】：
//   · YUY2 ：直接推刚生成的 YUY2；
//   · H.264：现编码，每秒重新来一个 IDR（其余为 P 帧）—— 静态彩条时那套"只推一张
//             固定 IDR"的做法在动态彩条下不成立，全 IDR 又会凭空放大码流；
//   · MJPEG：现编码（每帧本来就独立，天然支持动态）。
bool TakeColorbar(Source& s, int wantFmt)
{
    // 生成"当前这一帧"动态彩条：三种格式都要，先统一生成
    {
        colorbar_t cb;
        colorbar_init(&cb, (uint16_t)s.d.Width, (uint16_t)s.d.Height);
        colorbar_fill_dynamic(&cb, s.cbYuy2.data(), s.barIdx);
    }
    s.barIdx++;

    if (wantFmt == VCAM_FMT_YUY2) {
        s.au.assign(s.cbYuy2.begin(), s.cbYuy2.end());
        s.lastSrc = 1;
        return true;
    }
    if (wantFmt == VCAM_FMT_NV12) {
        // NV12 未压缩，没有"NV12 编码器"可谈：由 YUY2 彩条现场转半平面 4:2:0
        // （Y 直搬、色度按 2x2 平均，见 colorbar_yuy2_to_nv12）。
        colorbar_t cb;
        colorbar_init(&cb, (uint16_t)s.d.Width, (uint16_t)s.d.Height);
        const size_t need = (size_t)s.d.Width * (size_t)s.d.Height * 3u / 2u;
        if (s.cbNv12.size() < need)
            s.cbNv12.assign(need, 0);
        const uint32_t nv = colorbar_yuy2_to_nv12(&cb, s.cbYuy2.data(),
                                                  s.cbNv12.data());
        if (nv == 0) return false;
        s.au.assign(s.cbNv12.begin(), s.cbNv12.begin() + (ptrdiff_t)nv);
        s.firstFrame = false;
        s.lastSrc = 1;
        return true;
    }
    if (wantFmt == VCAM_FMT_H264) {
        if (!s.h264Enc.isOpen()) {
            if (!s.h264Enc.open(s.d.Width, s.d.Height, s.d.Fps, 0, 0,
                                0, 0, 0, 0, s.d.Crf, s.d.VbvKbps))
                return false;
            VCamLogLine("[VCamSrc] port=%u H.264 编码器 = %s (期望 libx264)",
                        s.port, s.h264Enc.codecName());
        }
        // 每秒第一个 IDR：客户端在任何时刻接入都能立刻拿到完整画面；
        // 中间的帧用 P 帧（每帧都 IDR 会让码流大几倍，纯属浪费）。
        const uint64_t fps = (uint64_t)(s.d.Fps > 0 ? s.d.Fps : 30);
        const bool needKey = ((s.barIdx - 1) % fps) == 0;
        const size_t hn = s.h264Enc.encode(s.cbYuy2.data(), s.encBuf.data(),
                                           s.encBuf.size(), needKey);
        if (hn == 0) return false;
        BuildH264Au(s, s.encBuf.data(), hn, needKey, s.paramSets);
        if (needKey)
            s.lastKeyMs = GetTickCount64();
        s.firstFrame = false;
        s.lastSrc = 1;
        return true;
    }
    if (wantFmt == VCAM_FMT_H265) {
        // H.265 彩条：源文件是 HEVC 时走直通，只有"未配视频文件"（彩条源）才
        // 需要现场编码 —— 所以这里用 libx265 编一份（每秒第一个 IRAP）。
        if (!s.h265Enc.isOpen()) {
            if (!s.h265Enc.open(s.d.Width, s.d.Height, s.d.Fps, 0, 0,
                                0, 0, 0, 0, s.d.Crf, s.d.VbvKbps))
                return false;
            VCamLogLine("[VCamSrc] port=%u H.265 编码器 = %s (期望 libx265)",
                        s.port, s.h265Enc.codecName());
        }
        const uint64_t fps265 = (uint64_t)(s.d.Fps > 0 ? s.d.Fps : 30);
        const bool needKey265 = ((s.barIdx - 1) % fps265) == 0;
        const size_t hn = s.h265Enc.encode(s.cbYuy2.data(), s.encBuf.data(),
                                           s.encBuf.size(), needKey265);
        if (hn == 0) return false;
        // 复用 H.265 直通的 AU 组装（含 AUD + 参数集去重：x265 已经内联了
        // VPS/SPS/PPS，BuildH265Au 会识别出来不再重复插入）。
        BuildH265Au(s, s.encBuf.data(), hn, needKey265);
        if (needKey265)
            s.lastKeyMs = GetTickCount64();
        s.firstFrame = false;
        s.lastSrc = 1;
        return true;
    }
    // MJPEG：每帧独立编码。编码输出缓冲复用 cbJpeg（按需扩容），避免每帧新分配
    if (!s.mjpegEnc.isOpen()) {
        if (!s.mjpegEnc.open(s.d.Width, s.d.Height,
                             s.d.MjpegQuality > 0 ? s.d.MjpegQuality
                                                   : kDefaultMjpegQuality))
            return false;
    }
    const size_t cap = (size_t)s.d.Width * s.d.Height * 2u + 1024u;
    if (s.cbJpeg.size() < cap)
        s.cbJpeg.assign(cap, 0);
    const size_t jn = s.mjpegEnc.encode(s.cbYuy2.data(), s.cbJpeg.data(),
                                        s.cbJpeg.size());
    if (jn == 0) return false;
    s.au.assign(s.cbJpeg.begin(), s.cbJpeg.begin() + (ptrdiff_t)jn);
    s.firstFrame = false;
    s.lastSrc = 1;
    return true;
}

// ---- 按当前播放列表打开帧源与编码器 ----
//
// 开流时调用；运行期播放列表"从空变成有文件"时也调用（见 SourceThread 里的
// 变化检测）—— 否则会一直出彩条：源线程原来只在开流那一刻判断一次"有没有视频
// 文件"，挂载时没配文件、之后界面上双击加了文件，那次判断早已落地，帧源从来
// 没被打开过。
//
// 返回是否打开了视频帧源（false = 列表为空，调用方走彩条）。
// 开帧源 + 编码器。
// 【双格式不做专用分支】主机 COMMIT 选定其中一路之后，本摄像头就按【该格式的
// 单格式摄像头】来开：只开一条源、必要时一个编码器。双格式与单格式共用这一套
// 代码，顺带解决"没被选中的那条腿照样解码空转"的 CPU 浪费
// （265+NV12 比 265 多出来的那 3% 就是没连的那条腿在解 HEVC）。
// wantFmt = 主机当前选定的格式（单格式即 desc.Format 对应的格式）。
bool OpenSources(Source& s, int fps, int wantFmt)
{
    bool hasVideo = false;
    {
        // 持 s.mx：与 VCamCameraSetSourcePlaylist 互斥，否则它可能正好插在
        // srcH264 / srcRaw 两次 open 之间，让两条腿用上不同的播放列表。
        std::lock_guard<std::mutex> lkPaths(s.mx);
        std::vector<const char*> pptr;
        pptr.reserve(s.paths.size());
        for (const auto& p : s.paths)
            pptr.push_back(p.c_str());
        hasVideo = !pptr.empty();

        if (hasVideo) {
            const char* const* paths = pptr.data();
            const int pathCnt = (int)pptr.size();
            const std::string firstPath = s.paths.front();

            // H.265 直通：源为 HEVC、分辨率一致才成立（库内不做 HEVC 转码，
            // 非 HEVC 源就没有帧；彩条源才走 h265Enc 现场编码）
            if (wantFmt == VCAM_FMT_H265) {
                s.srcH265 = frame_source_open_playlist_audio(paths, pathCnt, s.d.Width,
                                                       s.d.Height, fps, "h265",
                                                       s.d.MjpegQuality,
                                                       s.d.AudioEnabled ? s.d.AudioRate : 0,
                                                       s.d.AudioEnabled ? s.d.AudioChannels : 0);
                if (s.srcH265) {
                    VCamLogLine("[VCamSrc] port=%u H.265 源直通（免转码，无损）"
                                "：不经过编码器，CRF/码率/GOP 均不生效", s.port);
                } else {
                    VCamLogLine("[VCamSrc] port=%u H.265 直通源打开失败"
                                "（源不是 HEVC 或分辨率不一致）→ 该格式无帧输出", s.port);
                }
            }
            // H.264 直通：源为 H.264、分辨率一致才成立（否则走转码回退，见下）
            if (wantFmt == VCAM_FMT_H264) {
                s.srcH264 = frame_source_open_playlist_audio(paths, pathCnt, s.d.Width,
                                                       s.d.Height, fps, "h264",
                                                       s.d.MjpegQuality,
                                                       s.d.AudioEnabled ? s.d.AudioRate : 0,
                                                       s.d.AudioEnabled ? s.d.AudioChannels : 0);
                if (s.srcH264) {
                    VCamLogLine("[VCamSrc] port=%u H.264 源直通（免转码，无损）"
                                "：此时不经过编码器，CRF / 平均码率 / GOP 等编码参数"
                                "全部不生效，码流就是源片本身的码率", s.port);
                } else {
                    VCamLogLine("[VCamSrc] port=%u 不满足直通条件，H.264 回退转码"
                                "（编码参数此时才生效）", s.port);
                }
            }
            // 原始帧源：YUY2/NV12/MJPEG 腿需要；H.264 直通不可用时转码回退也要它。
            // H.265（Format=5）不需要它 —— 只有直通一条路，没有 HEVC 编码器可回退。
            // 需要原始帧源：选定格式就是 MJPEG / YUY2 / NV12（源按该格式直接出帧），
            // 或者选定 H.264 但没有直通源（要 YUY2 喂 x264 转码）。
            // 选定 H.265 时不需要 —— 库内没有 HEVC 编码器，只有直通一条路。
            const bool openRaw = (wantFmt == VCAM_FMT_MJPEG || wantFmt == VCAM_FMT_YUY2 ||
                                  wantFmt == VCAM_FMT_NV12 ||
                                  (wantFmt == VCAM_FMT_H264 && s.srcH264 == nullptr));
            if (openRaw) {
                // 源按选定格式出帧 —— 与同格式的【单格式摄像头】完全一致
                // （MJPEG 由 MediaPipeline 内部编码，本库不用再编一次）。
                const char* srcFmt = (wantFmt == VCAM_FMT_MJPEG) ? "mjpeg"
                                   : (wantFmt == VCAM_FMT_NV12)  ? "nv12"
                                                                 : "yuy2";
                s.srcRaw = frame_source_open_playlist_audio(paths, pathCnt, s.d.Width,
                                                      s.d.Height, fps, srcFmt,
                                                      s.d.MjpegQuality,
                                                      s.d.AudioEnabled ? s.d.AudioRate : 0,
                                                      s.d.AudioEnabled ? s.d.AudioChannels : 0);
                // 记下这条源真实产出的格式：TakeFrame 各分支据此判断能否使用
                // （把 NV12 字节当 YUY2 送进编码器会编出废帧）。
                s.rawFmt = (wantFmt == VCAM_FMT_MJPEG) ? VCAM_FMT_MJPEG
                         : (wantFmt == VCAM_FMT_NV12)  ? VCAM_FMT_NV12
                                                       : VCAM_FMT_YUY2;
                if (!s.srcRaw)
                    VCamLogLine("[VCamSrc] port=%u 视频文件打开失败: %s",
                                s.port, firstPath.c_str());
                else if (pathCnt > 1)
                    VCamLogLine("[VCamSrc] port=%u 开始播放 %d 个文件（按顺序循环），"
                                "首个: %s", s.port, pathCnt, firstPath.c_str());
                else
                    VCamLogLine("[VCamSrc] port=%u 开始播放: %s",
                                s.port, firstPath.c_str());
            }
        }
    }

    if (!hasVideo)
        return false;

    // 编码器：只有"选定 H.264 且没有直通源"才需要 x264（与单格式 H.264 一致）。
    // MJPEG / YUY2 / NV12 都由帧源直接出帧（MJPEG 在 MediaPipeline 内部编码），
    // H.265 库内没有编码器，只有直通一条路。
    if (wantFmt == VCAM_FMT_H264 && s.srcH264 == nullptr && !s.h264Enc.isOpen()) {
        int hk = s.d.KeyInterval > 0 ? s.d.KeyInterval : fps;   // 每秒一个 IDR
        int brBps = s.d.BitrateKbps > 0 ? s.d.BitrateKbps * 1000 : 0;
        int cR = s.d.ColourRange, cM = s.d.ColourMatrix;
        int cP = s.d.ColourPrim,   cT = s.d.ColourTrc;
        if (s.srcRaw != nullptr && (cR < 0 || cM < 0 || cP < 0 || cT < 0))
            frame_source_colorinfo(s.srcRaw, &cR, &cM, &cP, &cT);
        s.h264Enc.open(s.d.Width, s.d.Height, fps, brBps, hk,
                       cR < 0 ? 0 : cR, cM < 0 ? 0 : cM,
                       cP < 0 ? 0 : cP, cT < 0 ? 0 : cT,
                       s.d.Crf, s.d.VbvKbps);
        if (s.h264Enc.isOpen())
            VCamLogLine("[VCamSrc] port=%u H.264 编码器 = %s GOP=%d CRF=%d VBV=%d",
                        s.port, s.h264Enc.codecName(), hk,
                        s.d.Crf, s.d.VbvKbps);
    }
    return true;
}

// ---- 推流线程 ----
void SourceThread(Source* ps)
{
    Source& s = *ps;
    // 注意：这里【不能】缓存 hasVideo —— 播放列表能在运行期从空变成有文件
    // （界面上双击修改），每轮循环都要重新判断（见循环里的变化检测）。

    const int fps = s.d.Fps > 0 ? s.d.Fps : 30;
    int pushPct = s.d.PushPeriodPct > 0 ? s.d.PushPeriodPct : 100;
    if (pushPct < 50)  pushPct = 50;
    if (pushPct > 400) pushPct = 400;
    const auto period = std::chrono::microseconds(
        (long long)(1000000 / fps) * pushPct / 100);
    auto next = std::chrono::steady_clock::now();
    // 帧周期微秒数（与 period 一致）：供"音频为主时钟"时的播放头节拍用（见循环内）。
    const long long periodUs = (long long)(1000000 / fps) * pushPct / 100;
    // 已产出的内容帧数（内容时间 = prodIdx * periodUs）。音频为主时钟时视频
    // 必须追播放头时间轴而不是墙钟，否则音频链路的每次卡顿都会变成永久性的
    // "声音迟后"（详见循环内产帧节拍块）。
    long long prodIdx = 0;
    // 追赶期间丢弃过帧（见产帧节拍块）：恢复推送必须从关键帧开始 —— 被丢弃的
    // 帧是后续 P 帧的参考帧，直接推 P 帧主机解不出（花屏）。
    bool audioSkip = false;

    const DWORD idrHoldMs = (s.d.IdrHoldMs < 0) ? (DWORD)kDefaultIdrHoldMs
                                                : (DWORD)s.d.IdrHoldMs;

    while (s.run.load()) {
        // PULL 诊断：每秒打印一次"驱动索取次数 / 命中新帧次数"。
        // 索取次数远大于命中数 = 驱动在空转（URB 完成即提下一个，周转率远高于
        // 产帧率）。PUSH 模式下没有这个现象，因为"没数据等 20ms"压住了周转率。
#if defined(_DEBUG)
        /* 统计：一分钟输出一次，且仅 Debug 版本带（Release 静默）。
         * 打印的是窗口内的【均值/秒】，方便直接对标目标帧率。 */
        {
            const unsigned long nowMs = (unsigned long)GetTickCount64();
            if (s.pullStatMs != 0 && nowMs - s.pullStatMs >= 60000) {
                const unsigned long f  = s.pullFetch.exchange(0);
                const unsigned long h  = s.pullHit.exchange(0);
                const unsigned long pd = s.pullProd.exchange(0);
                const unsigned long ms = s.pullMiss.exchange(0);
                const unsigned long pf = s.pushFail.exchange(0);
                /* 分母必须是【本窗口内的实际播放时长】，不能是墙钟经过时间：
                 * 帧数只在播放时累加，若用墙钟，窗口里夹的任何一段关流
                 * （播放器重连 / 切格式 / 切分辨率都会先 CLOSE 再 OPEN）都会
                 * 把时间算进分母、把帧数排除在分子外 —— 均值被稀释，表现为
                 * "首分钟帧率统计不准，后面都准"（首窗口最常夹着开流后那次
                 * CLOSE/OPEN 空档）。播放时长由下面的 tick 累计维护。 */
                unsigned long playMs = s.pullStatPlayMs;
                s.pullStatPlayMs = 0;
                unsigned long secs = (playMs + 500) / 1000;   /* 四舍五入 */
                if (secs == 0) secs = 1;   /* 整个窗口都没在播：避免除零 */
                /* 口径要说清，免得把"产帧"当成实际帧率：
                 *   源产帧 = 源侧产出了多少帧（不受主机消费能力影响）；
                 *   驱动索取 = URB 到达次数（周转率远高于帧率，正常）；
                 *   取走新帧 = 其中真正拿到新帧的次数 —— 只有这个才对应画面更新。
                 * 原来只写"命中"，4K@60 卡顿排查时被当成 60fps 已送达。 */
                VCamLogLine("[VCamSrc] port=%u %s：本窗口播放 %lu 秒，均值/秒 —— "
                            "源产帧 %lu（不等于实际帧率），驱动索取 %lu，取到新帧 %lu，"
                            "取帧失败 %lu，推帧失败 %lu",
                            s.port, s.pullMode ? "PULL" : "PUSH", secs,
                            pd / secs, f / secs, h / secs, ms / secs, pf / secs);
                // 时钟对账：播放头（音频消费推进）vs 墙钟。两者差值就是音画
                // 漂移的直接度量 —— 播放头慢多少，声音就落后多少。
                if (s.playStartMs != 0 && nowMs > s.playStartMs)
                    VCamLogLine("[VCamSrc] port=%u 时钟对账: 播放头 %.3f 秒 / 墙钟 %.3f 秒",
                                s.port, s.playUs.load() / 1000000.0,
                                (nowMs - s.playStartMs) / 1000.0);
                s.pullStatMs = nowMs;
            }
        }
#endif

        // 每轮取一次：运行期播放列表可能被改（空 <-> 有文件）
        const bool hasVideo = HasVideo(s);

        // ---- 播放状态：以 SET_INTERFACE 事件为准（见 HostPlaying 注释）----
        // 这里仍查一次 GetStreamCfg：双格式要用它的 Format 决定本帧编码。
        VCAM_STREAM_CFG sc;
        std::memset(&sc, 0, sizeof(sc));
        VCamCameraGetStreamCfg(s.port, &sc);
        const bool streaming = HostPlaying(s, sc);

        /* 播放时长累计：只在 streaming 为真时把"距上一拍"的时间累加进本窗口，
         * 关流期间只更新基准、不累加。这样统计的分母与分子（帧数）口径一致。
         * 注意每轮循环都要走一次（无论播不播），否则重新开流时会把关流那段
         * 时间一次性补进来。 */
        {
            const unsigned long tickMs = (unsigned long)GetTickCount64();
            if (s.pullStatLastMs == 0) s.pullStatLastMs = tickMs;
            if (streaming && tickMs > s.pullStatLastMs)
                s.pullStatPlayMs += (tickMs - s.pullStatLastMs);
            s.pullStatLastMs = tickMs;
        }

        if (!streaming) {
            if (s.playing.exchange(false)) {
                {
                    // 持锁：与 VCamCameraSetSourcePlaylist 互斥，避免它正好在用
                    // 即将被释放的帧源指针（frame_source_close 之后指针就悬垂了）
                    std::lock_guard<std::mutex> lk(s.mx);
                    CloseSources(s);
                }
                CloseAudio(s);                 // 停播：一并关音频管
                VCamLogLine("[VCamSrc] port=%u 外部应用停止播放，已停止推流", s.port);
            }
            s.playTickMs = 0;                  // 关流期间播放头不推进
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            next = std::chrono::steady_clock::now();
            continue;
        }

        // ---- 统一播放头 ----
        // 【以音频为准】：麦克风在流（300ms 内有取数）时，播放头由音频消费推进
        // （见 VCamCameraAudioRead），这里不推；否则墙钟兜底（纯视频照常播）。
        // audioClock 供下面的"产帧节拍"块使用。
        bool audioClock = false;
        {
            const ULONGLONG nowMs = GetTickCount64();
            audioClock =
                s.lastAudioReadMs.load() != 0 &&
                nowMs - s.lastAudioReadMs.load() < 300;
            if (!audioClock && s.playTickMs != 0 && nowMs > s.playTickMs)
                s.playUs.fetch_add((long long)(nowMs - s.playTickMs) * 1000);
            s.playTickMs = nowMs;
        }

        // ---- 主机当前选定的格式（双格式按 COMMIT；单格式固定）----
        // 双格式摄像头选定一路后就按该格式的单格式摄像头处理：只开这一条源。
        ULONG hostFmtIdx = 0;
        int   wantFmt    = HostSelectedFmt(s.port, s.d.Format, &hostFmtIdx);

        // ---- 开始播放 ----
        if (!s.playing.load()) {
            // 开帧源 + 编码器（与"运行期播放列表从空变成有文件"走同一套）。
            // 只开【主机当前选定】的那一条 —— 双格式不再两条腿都开。
            // 接入窗口开始：等首帧 + IDR hold 期间音频送静音（见 audioHold 注释）。
            s.audioHold = true;
            if (hasVideo)
                OpenSources(s, fps, wantFmt);
            s.openFmt = wantFmt;
            s.hasVideoOpen = hasVideo;
            if (hasVideo)
                OpenAudio(s);            // 音视频同源：同步打开音频管

            // 播放头归零（与视频源一起从头开始）；音频位置也随之对齐。
            s.playUs.store(0);
            prodIdx = 0;               // 内容时间轴同步归零（见产帧节拍块）
            s.playStartMs = GetTickCount64();
            s.playTickMs = GetTickCount64();

            s.firstFrame = true;     // 首帧必须 IDR
            s.dropUntilKey = 0;
            s.lastFmt    = 0;
            s.lastSrc    = 0;
            s.pushErr    = 0;
            s.firstIdr.clear();
            // 目标 IDR 间隔：KeyInterval 是"帧数"，按标称帧率换算成墙钟时间，
            // 作为 TakeFrame 里 needKey 的时间兜底（理由见那里的注释）。
            {
                const int keyFrames = s.d.KeyInterval > 0 ? s.d.KeyInterval : fps;
                s.keyIntervalMs = (DWORD)((long long)keyFrames * 1000 / fps);
            }
            s.lastKeyMs = GetTickCount64();
            // 开流后 idrBurstMs 内按 keyIntervalMs 强制 IDR（覆盖接入窗口），
            // 之后交回 x264 的 gop_size，不再每秒插一个 IDR。窗口长度来自
            // desc.IdrBurstMs（设置 → 编解码参数），0 = 关闭。
            s.idrBurstMs    = IdrBurstMsFromDesc(s.d.IdrBurstMs);
            s.idrBurstEndMs = s.lastKeyMs + s.idrBurstMs;
            s.playing.store(true);
            next = std::chrono::steady_clock::now();

            // ---- 开流首帧策略 ----
            // H.264 / H.265 这类帧间压缩格式都需要"重复推首个关键帧"来覆盖
            // 播放器接入窗口：从非关键帧接入时既无参数集也无参考帧，窗口内
            // 任意时刻接入都必须能拿到完整 IDR / IRAP；关键帧会重置 DPB，
            // 所以只能【连续重复】，不能插在两个 P/B 帧之间。
            // MJPEG / YUY2 / NV12 每帧独立，任何时刻接入都能立刻出完整画面，
            // 不需要这个窗口。
            //
            // 彩条只在"未配视频文件"时才会出现。配了文件时首帧没就绪就【不推帧】，
            // 主机保持黑屏 —— 绝不拿彩条去顶，否则播放器开流头几百毫秒看到的是
            // 假画面（见 docs/03-开流彩条根因分析与待办.md）。
            // 复用本轮开头查到的 sc（双格式要按其选定的编码决定是否需要 hold）
            int holdFmt = SdkFmtToStreamFmt(s.d.Format);
            if (IsDualFmtDesc(s.d.Format) && sc.Format != 0)
                holdFmt = (int)sc.Format;
            // H.265 直通同样需要这个接入窗口：主机若在我们推出首个 IRAP 之后
            // 才接入，就只能等源文件的下一个 IRAP 才出图（4K@60 的片实测约
            // 5~6 秒），与 H.264 直通"即时出图"的差别就在这里。
            if (idrHoldMs > 0 && hasVideo &&
                (holdFmt == VCAM_FMT_H264 || holdFmt == VCAM_FMT_H265)) {
                // ① 先把首帧等出来，不限时。
                //    首帧要等多久取决于解码 + 编码速度（4K60 转码实测要几百毫秒到
                //    数秒），所以【不能】用"开流后固定 300ms"去套：慢的时候整个
                //    窗口里一帧都没产出，等于根本没做接入窗口保护——而恰恰是慢的
                //    时候最需要它。
                while (s.run.load() && s.firstIdr.empty()) {
                    // 主机中途关流（SET_INTERFACE alt=0）：立刻停手。
                    // 不能只看 Streaming —— 那是粘滞位，见 HostPlaying 注释。
                    if (s.evtSeen.load() != 0 && s.hostOpen.load() == 0)
                        break;
                    if (!TakeFrame(s, holdFmt, true)) {
                        // 源还没就绪：本轮不推帧，下一轮再试。
                        // 宁可多黑一会儿，也不给假画面。
                        next += period;
                        const auto t = std::chrono::steady_clock::now();
                        if (t < next) std::this_thread::sleep_until(next);
                        else          next = t;
                        continue;
                    }
                    s.firstIdr = s.au;
                }

                // ② 拿到首帧后再按 idrHoldMs 重复推它，覆盖播放器的接入窗口。
                //    计时从拿到首帧开始，而不是从开流开始。
                const DWORD holdEnd = GetTickCount() + idrHoldMs;
                while (s.run.load() && !s.firstIdr.empty() &&
                       GetTickCount() < holdEnd) {
                    if (s.evtSeen.load() != 0 && s.hostOpen.load() == 0)
                        break;
                    PushFrame(s, s.firstIdr.data(), s.firstIdr.size(), holdFmt);
                    next += period;
                    const auto nowT = std::chrono::steady_clock::now();
                    if (nowT < next) std::this_thread::sleep_until(next);
                    else             next = nowT;
                }
            }
            // 接入窗口结束：音频开始送真实内容（内容 0 = 视频当前帧，同一起点）
            s.audioHold = false;
        }

        // ---- 播放列表运行期变化：从"彩条"变成"有文件"（或反过来）----
        // 必须在这里兜住：源线程原先把"有没有视频文件"缓存成常量，只在开流那一刻
        // 判断一次，所以"挂载时没配文件 → 之后双击加了文件"会一直出彩条（文件根本
        // 没被打开过）。反过来（播放中把列表清空）也要回退彩条。
        if (hasVideo != s.hasVideoOpen) {
            {
                std::lock_guard<std::mutex> lk(s.mx);
                CloseSources(s);           // 与热替换播放列表互斥
            }
            CloseAudio(s);                 // 源变了：音频管一并重开
            s.hasVideoOpen = hasVideo;
            if (hasVideo) {
                OpenSources(s, fps, wantFmt);
                OpenAudio(s);
                s.playUs.store(0);         // 换了源：播放头归零，音频随之对齐
                prodIdx = 0;               // 内容时间轴同步归零（见产帧节拍块）
                s.playStartMs = GetTickCount64();
                s.playTickMs = GetTickCount64();
                s.openFmt = wantFmt;
                s.firstFrame = true;              // 换了源：首帧必须 IDR
                s.dropUntilKey = 0;
                s.lastFmt    = 0;
                s.lastSrc    = 0;
                s.firstIdr.clear();
                {
                    const int keyFrames = s.d.KeyInterval > 0 ? s.d.KeyInterval : fps;
                    s.keyIntervalMs = (DWORD)((long long)keyFrames * 1000 / fps);
                }
                s.lastKeyMs     = GetTickCount64();
                s.idrBurstEndMs = s.lastKeyMs + s.idrBurstMs;
                VCamLogLine("[VCamSrc] port=%u 播放列表已生效（此前是彩条），开始播放文件",
                            s.port);
            } else {
                VCamLogLine("[VCamSrc] port=%u 播放列表已清空，回退彩条", s.port);
            }
        }

        // ---- 播放中：取一帧并推送 ----
        // wantFmt / hostFmtIdx 已在上面按"主机当前选定"取好（双格式按 COMMIT）
        const bool fmtChanged = (wantFmt != s.lastFmt);
        s.lastFmt = wantFmt;
        /* 主机选定的格式变了就说一句：这是"当前到底在推哪种编码"的唯一可信来源。
         * 双格式下开流时那条"已备好 H.264 直通源"只说明源已就绪，不代表在用。 */
        if (fmtChanged) {
            VCamLogLine("[VCamSrc] port=%u 主机选定格式 -> %s（COMMIT idx=%u）",
                        s.port,
                        wantFmt == VCAM_FMT_H264  ? "H.264"
                        : wantFmt == VCAM_FMT_H265 ? "H.265"
                        : wantFmt == VCAM_FMT_NV12 ? "NV12"
                        : wantFmt == VCAM_FMT_MJPEG ? "MJPEG"
                                                    : "YUY2",
                        hostFmtIdx);
        }

        /* 双格式：主机换到另一条腿 → 关掉旧源，按新格式重开（始终只有一条源在跑）。
         * 这样"没连的那条腿"不再保留解码链 —— 265+NV12 比 265 多出来的那 3% CPU
         * 就是它在空转解 HEVC（MediaPipeline 的解码线程一开就一直解，不管有没有人
         * 取帧）。 */
        if (hasVideo && wantFmt != s.openFmt) {
            {
                std::lock_guard<std::mutex> lk(s.mx);
                CloseSources(s);
            }
            OpenSources(s, fps, wantFmt);
            s.openFmt      = wantFmt;
            s.firstFrame   = true;      // 换了源：首帧必须是关键帧
            s.dropUntilKey = 0;
            s.firstIdr.clear();
            VCamLogLine("[VCamSrc] port=%u 主机换腿：关闭旧源，按 %s 重新开源",
                        s.port, StreamFmtName(wantFmt));
        }

        // ---- 产帧节拍：音频为主时钟时跟着播放头走 ----
        // 播放头 playUs 只由音频消费推进（1ms 节拍），且【没有追赶机制】——音频
        // 链路任何一次卡顿（与视频解码抢锁、文件 IO 抖动）都会让它落后墙钟。
        // 视频若继续按墙钟的 next 节拍自顾自产帧，内容就会跑到播放头前面，且每
        // 卡一次落后一点、永不回退 —— 听感即"声音越来越迟后"（实测 bug）。
        // 规则：内容时间 prodIdx*period 追 playUs；追平就等音频推进，落后就立即
        // 补产（追赶受播放头约束，不会超过音频实际推进量，不会跳内容）。
        if (audioClock && hasVideo) {
            const long long headUs    = s.playUs.load();
            const long long contentUs = prodIdx * periodUs;
            if (contentUs >= headUs) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;              // 视频已追平播放头：等音频推进
            }
            if (headUs - contentUs > (long long)periodUs) {
                // 落后超过一个帧周期（开流 IDR hold 窗口结束 / 偶发长卡顿后）：
                // 【丢弃内容】尽快追平，绝不突发连推 —— 一个帧周期内塞进多帧
                // 会超出驱动的等时缓冲节奏，主机收到断帧/半帧 → 花屏（实测 bug）。
                // 丢弃只解码 + 编码、不推送，内容时间照常前进；追到一帧以内后
                // 恢复"每个帧周期最多推一帧"的正常节拍。
                if (TakeFrame(s, wantFmt, fmtChanged)) {
                    ++prodIdx;         // 内容时间前进一帧，但不推送
                    audioSkip = true;  // 丢过帧：恢复推送时强制 IDR
                } else {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                continue;
            }
        }

        // 取帧：配了视频文件就只认文件，取不到本轮不推（主机保持黑屏）；
        // 未配文件才用彩条 —— 彩条是显式配置的源，不是任何情况的兜底。
        // 丢弃过帧后必须从关键帧重新推（见 audioSkip 注释）。转码源编码器立即
        // 出 IDR；直通源等源里下一个 IDR（got=false 走 miss 路径等待，画面冻结
        // 而不是花屏）。
        bool got = TakeFrame(s, wantFmt, fmtChanged || audioSkip);
        if (got)
            audioSkip = false;
        if (!got && !hasVideo)
            got = TakeColorbar(s, wantFmt);
        if (!got) {
            /* 本轮没取到帧（源未就绪 / 解码跟不上 / 文件循环边界）。
             * 原来固定睡 20ms 并且不推进 next —— 4K 直通下每失败一次就白丢
             * 20ms，而 60fps 的周期才 16.67ms，等于每次失败丢一帧多，实测把
             * 60fps 压到 ~50。改成按帧周期节拍等待，并计数以便区分"源产不出"
             * 与"取帧节奏不对"（见每秒统计日志）。 */
            s.pullMiss.fetch_add(1, std::memory_order_relaxed);
            next += period;
            const auto nowMiss = std::chrono::steady_clock::now();
            if (nowMiss < next) std::this_thread::sleep_until(next);
            else                next = nowMiss;
            continue;
        }

        PushFrame(s, s.au.data(), s.au.size(), wantFmt);
        ++prodIdx;                     // 内容时间轴前进一帧（见产帧节拍块）

        if (audioClock && hasVideo)
            continue;   // 音频为主：节拍由"产帧节拍块"按播放头控制，不走墙钟
        next += period;
        const auto now = std::chrono::steady_clock::now();
        if (now < next) std::this_thread::sleep_until(next);
        else            next = now;   // 落后了，重新对齐
    }

    {
        std::lock_guard<std::mutex> lk(s.mx);   // 同上：与热替换播放列表互斥
        CloseSources(s);
    }
    if (s.dump != nullptr) { fclose(s.dump); s.dump = nullptr; }
}

} // namespace

// 帧源日志转发到库内 vcam_log（宿主经 VCamLogSetSink 注册后进 UI 日志）。
// 帧源本身不依赖 vcam_log，由本库在此注入。
static void FrameSourceLogSink(const char* msg, void*)
{
    VCamLogLine("%s", msg);
}

extern "C" LONG VCamCameraOpenSource(ULONG port, const VCAM_SOURCE_DESC* desc)
{
    if (port == 0 || port > 16 || desc == nullptr)
        return 0xC000000D;   // STATUS_INVALID_PARAMETER

    frame_source_set_log_sink(&FrameSourceLogSink, nullptr);

    VCamCameraCloseSource(port);

    Source* s = new Source();
    s->port = port;
    std::memset(&s->d, 0, sizeof(s->d));
    s->d = *desc;
    /* PULL 模式：挂载时（VCAM_CAMERA_DESC.IsoMode）与这里必须用同一个值 ——
     * 驱动那边按它决定"主动推还是来取"，本引擎按它决定"推还是放槽"。 */
    s->pullMode = (desc->IsoMode == 1);

    if (s->d.Width  <= 0) s->d.Width  = 640;
    if (s->d.Height <= 0) s->d.Height = 480;
    if (s->d.Fps    <= 0) s->d.Fps    = 30;
    if (s->d.Crf    <= 0) s->d.Crf    = kDefaultCrf;
    if (s->d.MjpegQuality <= 0) s->d.MjpegQuality = kDefaultMjpegQuality;

    // 视频路径保留（UTF-16 拷贝，避免宿主改内存）
    if (desc->VideoPath != nullptr && desc->VideoPath[0] != L'\0') {
        const size_t len = wcslen(desc->VideoPath) + 1;
        wchar_t* cp = (wchar_t*)malloc(len * sizeof(wchar_t));
        if (cp != nullptr) {
            memcpy(cp, desc->VideoPath, len * sizeof(wchar_t));
            s->d.VideoPath = cp;
        } else {
            // 复制失败只能按"没配视频文件"处理（不能留下指向宿主栈缓冲的
            // 悬垂指针）。但必须记日志：否则现象是"明明填了视频文件却出彩条"，
            // 排查时完全看不出是内存分配失败（VNC-26）。
            s->d.VideoPath = nullptr;
            VCamLogLine("[VCamSrc] port=%u 视频路径复制失败（malloc 失败），按彩条处理", port);
        }
    } else {
        s->d.VideoPath = nullptr;
    }

    // ---- 播放列表：统一转成 UTF-8 存进 Source，推流线程只用这一份 ----
    // VideoPaths 优先；没给列表就用单个 VideoPath（等价于只有一个元素的列表）。
    // 【必须立刻转成 UTF-8】：desc 里的指针指向调用方的内存，不能留着跨线程用。
    {
        std::vector<std::string> v;
        if (desc->VideoPaths != nullptr && desc->VideoPathCount > 0) {
            v.reserve((size_t)desc->VideoPathCount);
            for (int i = 0; i < desc->VideoPathCount; ++i) {
                const std::string u8 = WideToUtf8(desc->VideoPaths[i]);
                if (!u8.empty()) v.push_back(u8);
            }
        }
        if (v.empty()) {
            const std::string u8 = WideToUtf8(s->d.VideoPath);
            if (!u8.empty()) v.push_back(u8);
        }

        std::lock_guard<std::mutex> lk(s->mx);
        s->paths = std::move(v);
        s->pathCount.store((int)s->paths.size());
        if (s->paths.size() > 1)
            VCamLogLine("[VCamSrc] port=%u 播放列表：%zu 个文件，按顺序循环播放",
                        port, s->paths.size());
    }
    s->d.VideoPaths     = nullptr;   // 不保留调用方指针（已转存到 s->paths）
    s->d.VideoPathCount = 0;

    const size_t srcCap = (size_t)s->d.Width * s->d.Height * 2u;
    s->buf.resize(srcCap);
    s->encBuf.resize(srcCap);
    // 彩条缓冲只分配空间：内容由 TakeColorbar 每帧现生成（动态彩条）
    s->cbYuy2.resize(srcCap);

    if (s->d.DumpH264) {
        char path[128];
        snprintf(path, sizeof(path), "C:\\vcam_h264_p%u.h264", port);
        s->dump = fopen(path, "wb");
        if (s->dump != nullptr)
            VCamLogLine("[VCamSrc] port=%u 诊断：H.264 码流落盘 %s", port, path);
    }

    s->run.store(true);
    g_src[port] = s;
    // 订阅主机开/关流事件（注册时会以当前状态补调一次，覆盖"订阅前已开流"）
    VCamSlotWatchState(port, &OnHostState, s);
    try {
        s->th = std::thread(SourceThread, s);
    } catch (...) {
        s->run.store(false);
        free((void*)s->d.VideoPath);
        delete s;
        g_src[port] = nullptr;
        return 0xC0000001;
    }
    return 0;
}

extern "C" LONG VCamCameraCloseSource(ULONG port)
{
    Source* s = FindSrc(port);
    if (s == nullptr) return 0;

    s->run.store(false);
    VCamSlotWatchState(port, nullptr, nullptr);   // 退订（必须早于 delete）
    if (s->th.joinable()) s->th.join();

    free((void*)s->d.VideoPath);
    delete s;
    g_src[port] = nullptr;
    return 0;
}

extern "C" LONG VCamCameraSourcePlaying(ULONG port)
{
    Source* s = FindSrc(port);
    if (s == nullptr) return -1;
    return s->playing.load() ? 1 : 0;
}

// 供虚拟麦克风取音频 PCM（与视频共用播放头）。见 vcam_source.h 说明。
extern "C" LONG VCamCameraAudioRead(ULONG port, unsigned char* dst, int bytes)
{
    Source* s = FindSrc(port);
    if (s == nullptr || dst == nullptr || bytes <= 0)
        return 0;

    // 音频来自【与视频同一个解码】的当前帧源 —— 一次打开、一个 av_read_frame 循环，
    // 视频给摄像头、音频给麦克风，内容位置天然一致（不再需要任何对齐/丢样本补丁）。
    frame_source_t* fs = s->srcRaw ? s->srcRaw
                        : (s->srcH264 ? s->srcH264 : s->srcH265);
    if (fs == nullptr)
        return 0;                       // 没有视频源（彩条 / 未启用音频）

    const int rate = s->d.AudioRate > 0 ? s->d.AudioRate : 48000;
    const int ch   = s->d.AudioChannels > 0 ? s->d.AudioChannels : 2;
    const int bps  = rate * ch * 2;     // 每秒字节数

    // 开流接入窗口（等首帧 / IDR hold）：送【静音】且播放头不动 —— 内容从 0
    // 与视频同一起点开始（见 Source::audioHold 注释）。lastAudioReadMs 照常
    // 更新：麦克风确实在流，audioClock 判断不能中断。
    const ULONGLONG nowMs = GetTickCount64();
    const ULONGLONG prevMs = s->lastAudioReadMs.exchange((unsigned long long)nowMs);
    if (s->audioHold.load()) {
        memset(dst, 0, (size_t)bytes);
        return bytes;
    }

    // 【以音频为准 + 只认真实内容】：有内容时播放头按真实取到的字节推进。欠载
    // 返回不足时不补静音冒充内容。
    // 【断供回落墙钟】音频流先于视频流结束（音轨短于画面，MV/切片很常见）时
    // frame_source_read_audio 会持续返回 0 —— 播放头若就此停住，视频跟着永久
    // 冻结（实测：卡死在音轨结束的位置，两次复现同一位置）。此时播放头改按
    // 墙钟推进：画面继续走，视频回绕后音频内容从新一批恢复，时钟自然接回。
    const size_t got = frame_source_read_audio(fs, dst, bytes);
    if (got > 0) {
        s->playUs.fetch_add((long long)got * 1000000LL / (long long)bps);
    } else if (prevMs != 0 && nowMs > prevMs) {
        s->playUs.fetch_add((long long)(nowMs - prevMs) * 1000);
    }

    return (LONG)got;
}

extern "C" LONG VCamCameraSetSourcePlaylist(ULONG port, const wchar_t* const* paths, int count)
{
    Source* s = FindSrc(port);
    if (s == nullptr)
        return 0xC000000D;   // STATUS_INVALID_PARAMETER：该端口没有装载画面源

    // 转成 UTF-8（paths 是调用方的内存，只在本次调用内有效）
    std::vector<std::string> v;
    if (paths != nullptr && count > 0) {
        v.reserve((size_t)count);
        for (int i = 0; i < count; ++i) {
            const std::string u8 = WideToUtf8(paths[i]);
            if (!u8.empty()) v.push_back(u8);
        }
    }
    std::vector<const char*> pptr;
    pptr.reserve(v.size());
    for (const auto& p : v)
        pptr.push_back(p.c_str());
    const char* const* arr = pptr.empty() ? nullptr : pptr.data();
    const int n = (int)pptr.size();

    std::lock_guard<std::mutex> lk(s->mx);
    s->paths = v;
    s->pathCount.store(n);

    // 已经开着的帧源：把新列表热替换进去。不打断当前正在播的文件 ——
    // 播到文件末尾时才按新列表走（所以这个调用很轻，不会造成推流停顿）。
    // 没在播放时啥也不用做：下次开流自然用新列表。
    if (s->srcH264 != nullptr)
        frame_source_set_playlist(s->srcH264, arr, n);
    if (s->srcRaw != nullptr)
        frame_source_set_playlist(s->srcRaw, arr, n);

    VCamLogLine("[VCamSrc] port=%u 播放列表已更新：%d 个文件", port, n);
    return 0;
}

/* PULL 模式取帧回调（注册给 VCAM_CAMERA_DESC.FetchCallback，见 vcam_source.h）。
 * 运行在库内 EvtThread 上，必须尽快返回：
 *   1) 只取一帧快照 —— 产帧线程持续用最新帧覆盖 latestAu，这里不做任何等待；
 *   2) 拷到 fetchBuf 再交付 —— 返回后产帧线程可以继续改写 latestAu，而库在
 *      切包前不会读到被改写的内存（直接返回 latestAu.data() 会有这个竞态）。
 * 还没有帧（开流初期 / 编码没跟上）或主机没在播时返回非 0，驱动那边照常以
 * 空包完成本次 URB，画面保持。 */
extern "C" LONG CALLBACK VCamSourceFetchFrame(ULONG port, ULONG capacity,
                                              const void **frame, ULONG *bytes,
                                              void *ctx)
{
    /* capacity：本次 ISO_FETCH 时驱动那边还能装多少字节，仅供参考。
     * 库的 PULL 协议是【一次 fetch 交一整帧】，切包与按 URB 分发由驱动完成，
     * 所以这里【不能】按 capacity 把帧截断 —— 截断会把一帧拆成几帧，主机永远
     * 拼不出完整画面。帧太大装不下（4K 未压缩）表现为出图慢，不会错乱。 */
    (void)capacity;
    (void)ctx;

    if (frame == nullptr || bytes == nullptr) return 0xC000000D;
    *frame = nullptr;
    *bytes = 0;

    Source* s = FindSrc(port);
    if (s == nullptr || !s->pullMode) return 0xC000000D;

    std::lock_guard<std::mutex> lk(s->fetchMx);
    s->pullFetch.fetch_add(1, std::memory_order_relaxed);
    /* 【只有新帧才交付】驱动是按 URB 到达来取的，URB 周转率远高于产帧率
     * （30fps）。若无条件交"最新帧"，同一帧会被反复发出去：内容不变而
     * FID 每笔翻转、PTS 每笔递增，主机侧解码时间轴错乱（花屏）；同时每次
     * 都拷一份整帧（几百 KB~几 MB）把内存带宽和 CPU 顶起来。
     *
     * 没新帧就返回非 0（不发 ISO_PROVIDE）：驱动那边照常以空包完成本次
     * URB，并靠"等数据事件最多 20ms"把 URB 周转率压住 —— 正是这一点决定
     * 了整机占用（见 urbtable.cpp 的注释）。 */
    if (s->latestAu.empty() || s->latestTaken) return 1;
    s->pullHit.fetch_add(1, std::memory_order_relaxed);
    /* 交换而不是拷贝：4K 一帧几 MB，每帧再拷一份纯属浪费（这条路径在
     * EvtThread 上，拷贝时间还会推迟 UVC 控制请求的应答）。交换后 latestAu
     * 变空，下一次产帧 assign 会重新填充，"没有新帧"的判断也不受影响。 */
    s->fetchBuf.swap(s->latestAu);
    s->latestTaken = true;
    s->fetchCv.notify_one();   // 唤醒被背压等待的产帧线程
    *frame = s->fetchBuf.data();
    *bytes = (ULONG)s->fetchBuf.size();
    return 0;
}
