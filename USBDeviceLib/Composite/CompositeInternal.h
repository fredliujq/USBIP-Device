/* CompositeInternal.h —— 复合库【内部】公共类型与常量
 *
 * 只放"多个模块都要用、且不依赖任何类"的东西：本地同义类型、阈值常量、
 * 环缓冲、Annex-B 组装器。三个模块（源 / 推流 / MJPEG 编码）都 include 它，
 * 避免头文件互相包含。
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

/* ---- 与移植来源同义的本地类型（仅本库内部使用）---- */
enum EFgCodec {
    FgCodec_None = 0, FgCodec_H264 = 1, FgCodec_H265 = 2,
    FgCodec_MJPEG = 3, FgCodec_AAC = 4, FgCodec_MP2 = 5, FgCodec_MP3 = 6
};
#define FgVF_YUY2   0
#define FgVF_H264   1
#define FgVF_H265   2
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
/* 开麦对齐时允许补的静音上限。音频内容领先画面的那一段【用静音顶掉】，而不是
 * 把主时钟跳过去 —— 跳过去会把缓冲里已解码未送出的视频帧整体甩到时钟后面、判成
 * 落后帧丢掉（264/265 直通丢一帧就断参考链，要一路丢到下一个 IDR → 黑屏数秒）。
 * 代价只是一次性静音，换来画面不丢帧。 */
static const long long FG_AUDIO_MAX_SILENCE_US = 600000;
/* 【接入窗口：音频静音】对齐旧架构 vcam_source.cpp 的 audioHold ——
 * 主机开流后画面要等第一个 IDR、并重复推它 300ms 覆盖播放器接入窗口；这段时间
 * 画面还没开始走，音频若照常推进就会【永久领先这一段】→ 开播即不同步。
 * 旧架构在这里给音频送静音，等接入窗口过去才放行（"宁可多黑一会儿"是画面侧，
 * 声音侧必须同步压住，否则一开播就错开一个接入窗口）。
 *
 * 【实际生效的是 MAX，不是 MS】判定写的是「距最近一次视频交付 < MS」，而画面
 * 正常送帧时 vd 每 1/fps 就刷新一次 → 该条件【恒为真】，MS 这一档从未按"开播后
 * 300ms"的意图生效过；真正决定"开播后多久出声"的是下面这个 MAX 兜底。
 * 即：调 MAX = 调声音出来的时刻。调小必须同时盯两件事：
 *   1) 画质：放行 = m_micActive 翻 true，视频解码节流从墙钟切到音频主时钟，并把
 *      时钟锚到画面位置；交接过早会把缓冲里已解码未送出的帧判成落后帧丢掉，
 *      直通（264/265）要一路丢到下一个 IDR → 花屏 / 黑屏。
 *   2) 同步：放行时若音频环里没有"画面当前位置"对应的数据，时钟只能停在 lp 或
 *      等首块再锚，可能留下固定偏移（旧写法实测 -443ms）。 */
static const ULONGLONG FG_JOIN_HOLD_MS        = 300;    /* 与渲染器 IDR hold 同长 */
static const ULONGLONG FG_JOIN_HOLD_MAX_MS    = 3000;   /* 【仅防死锁】画面始终不出帧时的最后放行。
                                                         * 正常路径已改为"等画面状态"（vFresh），用不到它；
                                                         * 取大值是故意的 —— 兜底触发意味着走"无法对齐"的
                                                         * 降级路径，宁可让它永不触发。 */
static const int      FG_FRAME_POOL_CAP   = 8;          /* 视频帧对象池上限（空闲帧个数） */
static const long long FG_US_PER_SEC      = 1000000;   /* 微秒 */
static const int      FG_BYTES_PER_SAMPLE = 2;         /* S16 */
static const int      FG_DEFAULT_SAMPLES  = 44100;
static const int      FG_DEFAULT_CHANNELS = 2;
static const int      FG_DEFAULT_BITS     = 16;

/* avcC(H.264) / hvcC(H.265) → Annex-B，并按旧架构规则组装访问单元：
 *     ① 每个 AU 前注入 AUD；
 *     ② 参数集只在关键帧前内联，且已内联过就不再重复插。
 * mkv/mp4 是长度前缀封装，TS / 裸流是起始码封装 —— 必须用 extradata 判定，
 * 不能靠"头几字节像不像起始码"猜：首 NAL 长度恰为 256..511 时前缀恰是
 * 00 00 01 XX，会被误判成 Annex-B 原样输出，整帧错位。 */
struct FgAnnexB {
    std::vector<uint8_t> paramSets;   /* Annex-B 形式的参数集（含起始码） */
    int  lenSize     = 4;             /* 长度前缀字节数 */
    bool hevc        = false;         /* true = H.265(hvcC) */
    bool lenPrefixed = false;         /* extradata 表明输入是长度前缀封装 */
    std::vector<uint8_t> scratch;     /* 起始码化的中间缓冲（复用，仅解码线程访问） */

    void Init(const uint8_t *ex, int n, bool isHevc);
    bool IsAnnexB(const uint8_t *d, int n) const;
    /* 组装结果【直接写进 out】并复用 out 的容量 —— 调用方传进来的是环里那个
     * 复用帧的缓冲（对象池），这里不再每帧新建 vector 再 swap/拷贝。
     * 语义与原来返回 vector 的版本一致：① AUD 每 AU 一个；② 参数集只在关键帧
     * 且未内联时插入；③ 结果 = AUD +[参数集]+ 码流。out 会被整体覆盖。 */
    void Convert(const uint8_t *d, int n, bool bKey, std::vector<uint8_t> &out);
};

/* 丢旧保新的有界样本环（容量按条目数） */
template <typename T>
struct FgRing {
    std::mutex mx;
    std::condition_variable cvPop;
    std::condition_variable cvSpace;      /* 有空位（PushWait 等待方） */
    std::deque<T> q;
    size_t cap;

    explicit FgRing(size_t c) : cap(c) {}
    void Push(T v);                       /* 满：丢最旧（实时语义，仅非直通可用） */
    void PushWait(T v, const std::atomic<bool> &quit);   /* 满：等空位（直通专用，绝不丢帧） */
    T    Pop(int iWaitMs);
    void Clear();
    size_t Size();                          /* 当前在队数量（节流下限判断用） */
};

/* 视频帧（YUY2 或 透传 AU）
 * dtsUs = 解码序时间戳（单调）；ptsUs = 显示序时间戳（有 B 帧时会乱序）。
 * 与音频播放头做同步/落后判定必须用 dtsUs —— 用 ptsUs 会把"解码在后、显示在前"
 * 的 B 帧误判成落后帧。
 * outFmt >= 0：该帧【已经是最终输出格式】（彩条源自己编好的 YUY2/MJPEG/H.264/
 * H.265）—— FillVideo 直接送出，不再套用"按 m_outVideo 选格式 / 编码 MJPEG"。
 * srcFmt：该帧【本身是什么格式】（FgVF_*，普通帧用）：压缩包直通帧 = H.264/H.265/
 * MJPEG，解码帧 = YUY2。出口据此判断"直送还是需要编码"，丢帧逻辑也据此区分
 * "压缩帧要不要丢到关键帧"。 */
struct FgVideoFrame {
    /* data = 【缓冲】，len = 【有效长度】。两者分开是有意的：
     * data.size() 只表示"缓冲区多大"，可以 ≥ len —— 对象池让缓冲区一次分配、长期复用，
     * 而 vector::resize 会把新增元素【清零】（4K 下每帧 16MB，随后立刻被 sws_scale
     * 整帧覆盖 = 纯浪费），所以解码路径只在容量不够时才 resize，长度一律看 len。
     * 【读这一帧数据的人必须用 len，不能用 data.size()】。 */
    std::vector<uint8_t> data;
    size_t len = 0;
    long long ptsUs = 0; long long dtsUs = 0;
    bool bKey = false; int w = 0, h = 0; int outFmt = -1; int srcFmt = -1; };
/* 音频块（S16 交错，设备参数） */
struct FgAudioBlock { std::vector<uint8_t> data; long long ptsUs = 0; };
