/* CompositeInternal.h —— 复合库【内部】公共类型与常量
 *
 * 只放"多个模块都要用、且不依赖任何类"的东西：本地同义类型、阈值常量、
 * 环缓冲。三个模块（源 / 推流 / MJPEG 编码）都 include 它，避免头文件互相包含。
 *
 * 类型名沿用 FilterGraph 的 Fg* 命名：那份同步逻辑是【原样移植】过来的，
 * 同名可以让移植代码一字不改就能编译，也便于与 FilterGraph 对照。
 */
#pragma once
#include "composite_source.h"
#include "vcam_log.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

/* ---- 与移植来源同义的本地类型（仅本库内部使用）----
 * 取值显式写出、不许重排：1 / 2 是已删除的 H.264 / H.265，编号留空不复用。 */
enum EFgCodec {
    FgCodec_None = 0,
    FgCodec_MJPEG = 3, FgCodec_AAC = 4, FgCodec_MP2 = 5, FgCodec_MP3 = 6
};
/* 输出帧格式（本库只有两路，与 composite_source.h 的 COMP_VF_* 对应）：
 * 0 = YUY2（未压缩，原样送帧）、3 = MJPEG（每帧独立 JPEG）。 */
#define FgVF_YUY2   0
#define FgVF_MJPEG  3
#define FG_FRAME_FLAG_KEY 0x01
struct FgVideoHeader { int iWidth, iHeight, iBitCount, iFps, eFormat, iFlags; };
struct FgAudioHeader { int iSamples, iChannels, iBits; };

struct AVFormatContext;
struct AVCodecContext;
struct AVFrame;
struct AVPacket;
struct SwsContext;
struct SwrContext;

/* ---- 常量（多处使用的相同数字统一在此定义）---- */
static const int      FG_VIDEO_RING_CAP   = 12;        /* 视频环容量（帧）≈0.5s，容纳节流超前量 */
/* 音频节流下限：视频缓冲低于此值时【不再等音频时钟】。
 * 音频不推进（麦克风没真正出数据 / 交付慢）时，若还死等，解码线程会被卡住、
 * 缓冲见底 → 无帧可送 → 画面黑掉。宁可轻微失步，也不能饿死画面。 */
static const size_t   FG_MIN_VIDEO_BUFFER = 3;
static const int      FG_AUDIO_RING_CAP   = 32;        /* 音频环容量（块）≈0.8s，吸收交织突发 */
static const long long FG_PACE_LEAD_US    = 400000;    /* 解码领先主时钟的最大超前量 */
static const int      FG_PACE_SLEEP_MS    = 4;         /* 等主时钟推进的轮询间隔 */
static const ULONGLONG FG_MIC_FRESH_MS    = 500;       /* 麦克风交付新鲜度：超过视为不在交付 */
static const ULONGLONG FG_MIC_RESUME_MS   = 1000;      /* 交付中断超过此值，恢复时视为重新开播 */
static const long long FG_VIDEO_STALE_US  = 80000;     /* 视频帧落后音频已播位置超过此值即丢弃 */
/* 丢弃落后帧的"真落后"阈值：每帧都是完整画面，抖动期间继续送帧快进追上，
 * 真落后超过 500ms 才丢旧保新。 */
static const long long FG_VIDEO_REARM_US  = 500000;
/* 等首个音频块锚定主时钟的兜底超时：无音轨文件永远等不到锚定，超时后放弃等待。 */
static const ULONGLONG FG_ANCHOR_WAIT_MS  = 500;
/* 开麦对齐时允许补的静音上限。音频内容领先画面的那一段【用静音顶掉】，而不是
 * 把主时钟跳过去 —— 跳过去会把缓冲里已解码未送出的视频帧整体甩到时钟后面、判成
 * 落后帧丢掉（画面一次跳变）。代价只是一次性静音，换来画面不丢帧。 */
static const long long FG_AUDIO_MAX_SILENCE_US = 600000;
/* 【接入窗口：音频静音】——
 * 主机开流后画面要等第一帧、并重复推它 300ms 覆盖播放器接入窗口；这段时间
 * 画面还没开始走，音频若照常推进就会【永久领先这一段】→ 开播即不同步。
 * 旧架构在这里给音频送静音，等接入窗口过去才放行（"宁可多黑一会儿"是画面侧，
 * 声音侧必须同步压住，否则一开播就错开一个接入窗口）。 */
static const ULONGLONG FG_JOIN_HOLD_MS        = 300;    /* 与渲染器 IDR hold 同长 */
static const ULONGLONG FG_JOIN_HOLD_MAX_MS    = 3000;   /* 兜底：超时不再压音频 */
/* 接入窗口的放行条件：视频侧已连续送出这么多帧（画面真正跑起来）。用帧数而
 * 不是"距上次视频交付的时间"——后者会被 IDR hold 的 300ms 停顿提前放行（时钟
 * 领先画面起步 → 启动即武装丢帧），也会在视频恢复交付后重闭（饿死时钟）。 */
static const int      FG_JOIN_MIN_VIDEO_FRAMES = 5;
static const int      FG_FRAME_POOL_CAP   = 8;          /* 视频帧对象池上限（空闲帧个数） */
static const long long FG_US_PER_SEC      = 1000000;   /* 微秒 */
static const int      FG_BYTES_PER_SAMPLE = 2;         /* S16 */
static const int      FG_DEFAULT_SAMPLES  = 44100;
static const int      FG_DEFAULT_CHANNELS = 2;
static const int      FG_DEFAULT_BITS     = 16;

/* 丢旧保新的有界样本环（容量按条目数） */
template <typename T>
struct FgRing {
    std::mutex mx;
    std::condition_variable cvPop;
    std::deque<T> q;
    size_t cap;

    explicit FgRing(size_t c) : cap(c) {}
    void Push(T v);                       /* 满：丢最旧（每帧完整画面，实时语义） */
    T    Pop(int iWaitMs);
    void Clear();
    size_t Size();                          /* 当前在队数量（节流下限判断用） */
};

/* 视频帧（解码后的 YUY2 或已编好的彩条帧）
 * dtsUs = 解码序时间戳（单调）；ptsUs = 显示序时间戳（有 B 帧时会乱序）。
 * 与音频播放头做同步/落后判定必须用 dtsUs —— 用 ptsUs 会把"解码在后、显示在前"
 * 的 B 帧误判成落后帧。
 * outFmt >= 0：该帧【已经是最终输出格式】（彩条源自己编好的 YUY2/MJPEG）——
 * FillVideo 直接送出，不再套用"按 m_outVideo 编 MJPEG"。 */
struct FgVideoFrame {
    /* data = 【缓冲】，len = 【有效长度】。两者分开是有意的：
     * data.size() 只表示"缓冲区多大"，可以 ≥ len —— 对象池让缓冲区一次分配、长期复用，
     * 而 vector::resize 会把新增元素【清零】（4K 下每帧 16MB，随后立刻被 sws_scale
     * 整帧覆盖 = 纯浪费），所以解码路径只在容量不够时才 resize，长度一律看 len。
     * 【读这一帧数据的人必须用 len，不能用 data.size()】。 */
    std::vector<uint8_t> data;
    size_t len = 0;
    long long ptsUs = 0; long long dtsUs = 0;
    bool bKey = false; int w = 0, h = 0; int outFmt = -1; };
/* 音频块（S16 交错，设备参数） */
struct FgAudioBlock { std::vector<uint8_t> data; long long ptsUs = 0; };
