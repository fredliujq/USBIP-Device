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
static const int      FG_AUDIO_RING_CAP   = 32;        /* 音频环容量（块）≈0.8s，吸收交织突发 */
static const long long FG_PACE_LEAD_US    = 400000;    /* 解码领先主时钟的最大超前量 */
static const int      FG_PACE_SLEEP_MS    = 4;         /* 等主时钟推进的轮询间隔 */
static const ULONGLONG FG_MIC_FRESH_MS    = 500;       /* 麦克风交付新鲜度：超过视为不在交付 */
static const ULONGLONG FG_MIC_RESUME_MS   = 1000;      /* 交付中断超过此值，恢复时视为重新开播 */
static const long long FG_VIDEO_STALE_US  = 80000;     /* 视频帧落后音频已播位置超过此值即丢弃 */
static const long long FG_US_PER_SEC      = 1000000;   /* 微秒 */
static const int      FG_BYTES_PER_SAMPLE = 2;         /* S16 */
static const int      FG_DEFAULT_SAMPLES  = 44100;
static const int      FG_DEFAULT_CHANNELS = 2;
static const int      FG_DEFAULT_BITS     = 16;

/* AVCC → Annex-B（H264 直通用；mkv/mp4 的 H264 常为长度前缀封装） */
struct FgAnnexB {
    std::vector<uint8_t> paramSets;
    int lenSize = 4;

    void Init(const uint8_t *ex, int n);
    bool IsAnnexB(const uint8_t *d, int n) const;
    std::vector<uint8_t> Convert(const uint8_t *d, int n, bool bKey);
};

/* 丢旧保新的有界样本环（容量按条目数） */
template <typename T>
struct FgRing {
    std::mutex mx;
    std::condition_variable cvPop;
    std::deque<T> q;
    size_t cap;

    explicit FgRing(size_t c) : cap(c) {}
    void Push(T v);
    T    Pop(int iWaitMs);
    void Clear();
};

/* 视频帧（YUY2 或 透传 AU） */
struct FgVideoFrame { std::vector<uint8_t> data; long long ptsUs = 0; bool bKey = false; int w = 0, h = 0; };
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
    bool MakeVideoSample(AVPacket *pkt, long long ptsUs);
    bool MakeAudioSample(AVPacket *pkt, long long ptsUs);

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
    std::atomic<long long> m_lastPopPtsUs;              /* 最近被消费的视频内容位置（CurPosMs 用） */
    bool                   m_wasActive;                 /* 解码线程：上次循环的模式（开/关麦） */
};
