/* VideoFileSource.h —— 视频文件源插件（复合角色：视频源 + 音频源 + 播放控制）
 * ffmpeg 解封装 + 解码，独立解码线程，双环形缓冲。
 * 节奏规则（用户既定）：麦克风不开 → 视频按墙钟自走（音频解了即丢）；
 * 麦克风交付 → 以音频已播位置为主时钟，音频从当前位置接上。
 */
#pragma once
#include "vcam_fg.h"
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

class CVideoFileSource;

/* ---- 内嵌角色（委托给核心 CVideoFileSource）---- */
class CVideoSrc : public IVideoSourcePlugin
{
public:
    explicit CVideoSrc(CVideoFileSource *p) : m_pOwner(p) {}
    void Destroy() override;                            /* 内嵌对象：不独立释放 */
    int  SetBitmapInfo(const FgVideoHeader &h) override;
    int  GetBitmapInfo(FgVideoHeader &h) override;
    int  GetData(BYTE *pBuffer, int &iBufferLen, FgVideoHeader &h) override;
private:
    CVideoFileSource *m_pOwner;
};

class CAudioSrc : public IAudioSourcePlugin
{
public:
    explicit CAudioSrc(CVideoFileSource *p) : m_pOwner(p) {}
    void Destroy() override;
    int  GetMediaPara(int &iSamples, int &iChannels, int &iBits) override;
    int  SetMediaPara(int iSamples, int iChannels, int iBits) override;
    int  GetData(BYTE *pBuffer, int &iBufferLen) override;
private:
    CVideoFileSource *m_pOwner;
};

class CFgMediaControl : public IFgControl
{
public:
    explicit CFgMediaControl(CVideoFileSource *p) : m_pOwner(p) {}
    void Destroy();                                 /* 非插件接口：无 override */
    int  Run() override;
    int  Pause() override;
    int  Stop() override;
    int  GetDurationMs(int &iMs) override;
    int  GetCurPosMs(int &iMs) override;
    int  SetPositionMs(int iMs) override;
    int  PutVolume(int iPercent) override;              /* 音量归麦克风传输库 */
private:
    CVideoFileSource *m_pOwner;
};

/* ---- 核心：解封装 + 解码 + 双环 + 三角色 ---- */
class CVideoFileSource : public IPlayFileInterface
{
    friend class CVideoSrc;
    friend class CAudioSrc;
    friend class CFgMediaControl;
public:
    CVideoFileSource();
    ~CVideoFileSource() override;

    void Destroy() override;

    /* IPlayFileInterface */
    IVideoSourcePlugin* GetVideoInstance() override;
    IAudioSourcePlugin* GetAudioInstance() override;
    IFgControl*         GetControl() override;
    int StartPlay(const wchar_t *strURL) override;
    int StopPlay() override;

    /* —— 内部数据核（三个角色共享）—— */
    int  OpenFile(const char *utf8);                    /* avformat 打开 + 流选择 + 解码器创建 */
    void CloseFile();
    void DecodeLoop();                                  /* 解码线程：按主时钟节流灌双环 */
    bool MakeVideoSample(AVPacket *pkt, long long ptsUs, long long dtsUs);
    bool MakeAudioSample(AVPacket *pkt, long long ptsUs);

    long long TrimAudioTo(long long targetUs);           /* 开流对齐：裁剪音频环到指定内容位置 */

    /* 供 IVideoSourcePlugin / IAudioSourcePlugin */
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
    std::wstring m_strURL;                              /* 属性：文件路径（ini 持久化） */
    CVideoSrc       m_videoSrc;
    CAudioSrc       m_audioSrc;
    CFgMediaControl m_control;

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
