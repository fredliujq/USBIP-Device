/* CompositeSource.h —— 【复合设备媒体源】内部实现
 *
 * 本文件的核心（解码线程、双环形缓冲、主时钟、节流与丢帧、开麦/关麦对齐、
 * 接入窗口、开播复位）是从 FilterGraph 的 VideoFileSource 【原样移植】过来的：
 * 那份同步逻辑实测下来比旧架构好（同一播放器对比，声音不再落后），因此整份搬
 * 过来复用，而不是另写一套。
 *
 * 【与新程序的区别】只去掉插件/滤镜架构：
 *   · 不实现 IVideoSourcePlugin / IAudioSourcePlugin / IFgControl；
 *   · 不依赖 FilterGraph 的 vcam_fg.h —— 下面那组 Fg* 名字是【同义的本地定义】，
 *     只为让移植过来的代码一字不改就能编译；对外接口一律用
 *     SDK\Include\composite_source.h 里的 COMP_* 定义。
 *
 * 节奏规则（用户既定）：麦克风不开 → 视频按墙钟自走（音频解了即丢）；
 * 麦克风交付 → 以音频已播位置为主时钟，音频从画面当前位置接上。
 */
#pragma once
#include "composite_source.h"
#include "vcam_log.h"
#include "vcam_camera.h"
/* MJPEG 输出：整段照搬 FilterGraph 的 MJPEG 编码滤镜
 * （FilterGraph\Filters\Effects\MjpegEncode\MjpegEncode.cpp/.h）—— 源出 YUY2，
 * 由它编码成 JPEG 并把格式改成 FgVF_MJPEG，与"源 → 编码滤镜 → 渲染器"等价。
 * 常量与实现均同那份，不自创参数。 */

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

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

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
 * 声音侧必须同步压住，否则一开播就错开一个接入窗口）。 */
static const ULONGLONG FG_JOIN_HOLD_MS        = 300;    /* 与渲染器 IDR hold 同长 */
static const ULONGLONG FG_JOIN_HOLD_MAX_MS    = 3000;   /* 兜底：超时不再压音频 */
static const long long FG_US_PER_SEC      = 1000000;   /* 微秒 */
static const int      FG_BYTES_PER_SAMPLE = 2;         /* S16 */
static const int      FG_DEFAULT_SAMPLES  = 44100;
static const int      FG_DEFAULT_CHANNELS = 2;
static const int      FG_DEFAULT_BITS     = 16;
/* 推流（取帧 → 推给摄像头）：与 FilterGraph 的 UvcSink 同值。
 *   接入窗口：开流后重复推首帧 IDR 的时长（覆盖播放器接入时间）；
 *   背压放弃时限：驱动 pending 满时的重试上限（超过就放弃这一帧）。 */
static const int      FG_UVC_IDR_HOLD_MS    = 300;
static const int      FG_UVC_BUSY_GIVEUP_MS = 1000;
/* ---- MJPEG 编码（照搬 FilterGraph\Filters\Effects\MjpegEncode\MjpegEncode.h）---- */
static const int      FG_JPEG_DEFAULT_QUALITY = 75;      /* 默认质量档 */
static const int      FG_JPEG_QRANGE          = 30;      /* 质量→qmin/qmax 的映射跨度 */
static const int      FG_JPEG_TIMEBASE        = 1000000; /* 编码器 time_base */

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

    void Init(const uint8_t *ex, int n, bool isHevc);
    bool IsAnnexB(const uint8_t *d, int n) const;
    std::vector<uint8_t> Convert(const uint8_t *d, int n, bool bKey);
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
 * 的 B 帧误判成落后帧。 */
struct FgVideoFrame { std::vector<uint8_t> data; long long ptsUs = 0; long long dtsUs = 0;
                      bool bKey = false; int w = 0, h = 0; };
/* 音频块（S16 交错，设备参数） */
struct FgAudioBlock { std::vector<uint8_t> data; long long ptsUs = 0; };

/* ---- 核心：解封装 + 解码 + 双环 + 推流同步 ----
 * 【没有插件架构】不继承任何 IVideoSourcePlugin / IAudioSourcePlugin / IFgControl；
 * 对外由 composite_source.h 的那组 C 函数直接调下面这些成员。 */
class CCompositeSource
{
public:
    CCompositeSource();
    ~CCompositeSource();

    int  StartPlay(const wchar_t *strURL);
    int  StopPlay();

    /* ---- 推流（取帧 → 推给摄像头）----
     * 【整段从 FilterGraph\Filters\Renderers\UvcSink 原样搬来】只去掉插件框架：
     *   · m_fn/m_pCtx 回调取帧 → 直接调本类的 FillVideo；
     *   · 插件导出 / IVideoRenderPlugin / CFgPluginInfo 一律不要。
     * 推给驱动的方式决定音画同步，必须与 FilterGraph 一致，不能另写一套。
     * 方法名与 UvcSink 保持一致，便于两边对照。 */
    int  AttachCamera(const COMP_CAM_DESC *d, int *outPort);
    void DetachCamera();
    int  StartPush();
    void StopPush();
    void Loop();                                        /* = CUvcSink::Loop */
    /* 推一帧（含背压重试，对齐旧架构 PushFrame） */
    bool PushWithBackpressure(const uint8_t *p, unsigned long n);
    /* 推一帧；没推成功就重置"必须等到关键帧"（见实现注释） */
    void PushOrResync(const uint8_t *p, unsigned long n);
    /* 接入窗口复位：主机关流 / 重新开流都要重新走"首帧必须关键帧 + hold" */
    void ResetWindow();
    bool IsCompressed() const;                          /* H.264 / H.265 需要"首帧必须关键帧" */
    bool NeedsIdrHold() const;                          /* H.264 / H.265 重复推 IDR */
    static int MapFormat(int e);                        /* 库内格式 → 摄像头库 Format */
    static void CALLBACK CamStateThunk(unsigned long port, VCAM_CAMERA_STATE st, void *ctx);
    void OnHostState(int iState);

    /* —— 内部数据核 —— */
    int  OpenFile(const char *utf8);                    /* avformat 打开 + 流选择 + 解码器创建 */
    void CloseFile();
    void DecodeLoop();                                  /* 解码线程：按主时钟节流灌双环 */
    bool MakeVideoSample(AVPacket *pkt, long long ptsUs, long long dtsUs);
    bool MakeAudioSample(AVPacket *pkt, long long ptsUs);

    long long TrimAudioTo(long long targetUs);           /* 开流对齐：裁剪音频环到指定内容位置 */

    /* 取数（供 composite_get_video / composite_get_audio 调用） */
    int  FillVideo(BYTE *pBuffer, int &iBufferLen, FgVideoHeader &h);
    int  FillAudio(BYTE *pBuffer, int &iBufferLen);
    void GetOutVideoHeader(FgVideoHeader &h);
    void SetOutVideoHeader(const FgVideoHeader &h);
    void GetAudioPara(int &r, int &c, int &b);
    void SetAudioPara(int r, int c, int b);
    void SetPaused(bool p);
    bool IsPaused() const;
    int  DurationMs() const;
    int  CurPosMs();
    void SeekMs(int iMs);

private:
    std::wstring m_strURL;                              /* 文件路径 */

    FgVideoHeader m_outVideo;                           /* 期望输出（SetBitmapInfo） */
    FgAudioHeader m_audioPara;                          /* 音频设备参数（S16） */

    AVFormatContext *fmt;
    int  vIdx, aIdx;
    AVCodecContext *vctx, *actx;
    AVFrame  *frame;
    AVPacket *pkt;
    SwsContext *sws;
    SwrContext *swr;
    bool swrDirty;
    int  swsW, swsH, swsFmt;                            /* sws 复用条件：宽/高/源格式 */
    FgAnnexB annexb;
    bool passthrough;                                   /* true = 压缩帧透传（不解码视频） */
    /* ---- MJPEG 编码（= CMjpegEncode 的成员）---- */
    int         m_jpegW = 0, m_jpegH = 0, m_jpegQuality = FG_JPEG_DEFAULT_QUALITY, m_jpegPts = 0;
    bool        m_jpegDirty = false;
    AVCodecContext *m_jpegCtx = nullptr;
    AVFrame        *m_jpegFrame = nullptr;
    AVPacket       *m_jpegPkt = nullptr;
    SwsContext     *m_jpegSws = nullptr;
    void FreeJpegCtx();
    bool OpenJpegCtx(int w, int h);
    /* = CMjpegEncode::MakeEffect：YUY2 → JPEG，并把 header 改成 FgVF_MJPEG */
    int  MakeJpeg(BYTE *pBuffer, int &iBufferLen, FgVideoHeader &header);

    /* ---- 推流状态（对应 CUvcSink 的同名成员）---- */
    unsigned long         m_camPort = 0;                  /* = CUvcSink::m_port */
    int                   m_camW = 1920, m_camH = 1080, m_camFps = 30;
    std::atomic<bool>     m_hostOpen{ false };            /* = CUvcSink::hostOpen */
    std::atomic<bool>     m_pushRunning{ false };         /* = CUvcSink::running */
    std::thread           m_pushThread;                   /* = CUvcSink::thread */
    std::vector<uint8_t>  m_buf;                          /* = CUvcSink::m_buf */

    /* ---- 接入窗口状态（仅推帧线程触碰）= CUvcSink 同名成员 ----
     * m_needKey 与上面 FillVideo 用的是【同一个标志】（本库把源和渲染器合在一个
     * 类里）：语义一致 —— 直通下"现在必须等一个关键帧才能继续"。 */
    bool  m_holdActive = false;                           /* 正在重复推首个 IDR */
    std::chrono::steady_clock::time_point m_holdEnd{ std::chrono::steady_clock::now() };
    std::vector<uint8_t> m_firstIdr;                      /* 开流后的首个关键帧 */
    int  codecV, codecA;
    /* 直通丢过帧后必须一路丢到下一个关键帧才能恢复送帧：P/B 帧依赖前面的参考帧，
     * 吞掉中间一帧参考链就断（旧架构 frame_source.h 对同一问题的说明）。 */
    bool m_needKey;

    FgRing<FgVideoFrame*> m_qVideo;
    FgRing<FgAudioBlock*> m_qAudio;
    std::vector<uint8_t> m_audioPend;                   /* FillAudio 的块内剩余（跨窗口续取） */
    size_t               m_audioPendPos;

    std::thread   thread;
    std::atomic<bool> quit;
    std::atomic<bool> paused;
    long long baseUs, fileDurationUs, loopOffsetUs;

    /* 解码节流状态（仅解码线程触碰；SeekMs 复位） */
    long long m_paceLastUs;                             /* 上次节流的 DTS 位置（单调高水位） */
    std::chrono::steady_clock::time_point m_paceAnchor; /* 内容 0 点的墙钟（墙钟模式） */

    /* 主时钟（用户既定原则：时间戳以音频为准） */
    std::atomic<long long> m_audioPlayedUs;             /* 音频已播位置 */
    std::atomic<bool>      m_micActive;                 /* 麦克风已开始交付 */
    std::atomic<ULONGLONG> m_lastAudioDeliveredMs;      /* 最近一次交付时刻（新鲜度） */
    std::atomic<long long> m_lastDecodedAudioUs;        /* 最新解码到的音频位置（开麦对齐用） */
    std::atomic<ULONGLONG> m_lastVideoDeliveredMs;      /* 最近一次视频交付时刻（判断摄像头是否在取帧） */
    /* 开麦瞬间"音频环被掏空"时置位：真正送出第一个音频块时再用该块的真实
     * 时间戳锚定主时钟。保证【主时钟 == 实际送出的音频内容位置】这一不变式。 */
    std::atomic<bool>      m_audioAnchorPending;
    /* 开麦对齐时还需补的静音时长（µs）：>0 期间本窗口不送数据（由 UAC 补静音），
     * 让主时钟自己追上音频内容位置，避免把时钟跳过去导致视频丢帧。 */
    std::atomic<long long> m_audioSilenceUs;
    std::atomic<ULONGLONG> m_playStartMs;               /* 本次开播时刻（接入窗口兜底计时） */
    std::atomic<long long> m_lastPopPtsUs;              /* 最近被消费的视频内容位置（CurPosMs 用） */
    /* 最近被消费的视频【解码序】位置 —— 音视频同步基准。
     * 必须用解码序：显示序（PTS）有 B 帧时是乱序的，拿它当基准会把"解码在后、
     * 显示在前"的 B 帧误判成落后帧丢掉（直通丢一帧就断参考链）。 */
    std::atomic<long long> m_lastPopDtsUs;
    bool                   m_wasActive;                 /* 解码线程：上次循环的模式（开/关麦） */

    /* ---- 音视频同步诊断（每秒一条 [AVSYNC]，写 .tmp_v\src.log）----
     * driftMs > 0 = 墙钟走得比音频内容快 = 声音落后（累积误差，正是"声音越来越
     * 滞后"的量化指标）；underrun = 源没给够、被补静音的窗口数与折算时长。 */
    std::atomic<long long> m_diagUnderrunCnt;            /* 窗口欠载次数 */
    std::atomic<long long> m_diagUnderrunUs;             /* 欠载折算的内容时长 */
    std::atomic<long long> m_diagVideoDrops;             /* 因落后音频而丢弃的视频帧 */
    std::atomic<long long> m_diagLastSec;                /* 上次打日志的秒（GetTickCount64/1000） */
    std::atomic<long long> m_diagAnchorWallUs;           /* 锚点：墙钟（steady_clock 微秒） */
    std::atomic<long long> m_diagAnchorAudioUs;          /* 锚点：当时的音频已播位置 */

    void AvSyncDiag(ULONGLONG nowMs);                    /* 每秒汇总（FillAudio 调用） */
};
