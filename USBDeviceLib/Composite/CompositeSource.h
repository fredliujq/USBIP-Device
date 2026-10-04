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
/* 公共类型 / 常量在 CompositeInternal.h（三个模块共用，避免互相包含） */
#include "CompositeInternal.h"
/* 子模块：推流（= UvcSink）与 MJPEG 编码（= MjpegEncode），各照搬 FilterGraph
 * 对应模块，本类只管"源"：解封装 / 解码 / 双环 / 主时钟 / 取数。 */
#include "CompositeUvcSink.h"
#include "CompositeMjpeg.h"
#include "CompositeColorbar.h"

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
    /* 只准备（记住要播的文件）、不开播：开播由"主机打开摄像头"驱动。
     * 见 composite_start 与 CCompositeSink::Loop 的说明。 */
    int  PreparePlay();

    /* 设置视频文件播放列表（UTF-8，顺序即播放顺序，循环）。count<=0 / NULL =
     * 清空（回到彩条模式）。运行期可调：当前文件播到末尾后按新列表继续，
     * 与 Camera 库的 VCamCameraSetSourcePlaylist 同语义（不打断正在播的文件）。 */
    void SetPlaylist(const char *const *pathsUtf8, int count);

    /* MJPEG 质量 1..100（<=0 忽略）。见 CCompositeMjpeg::SetQuality。
     * 彩条源（无视频文件时的回退画面）也要用它 —— 漏掉的话彩条是默认质量，
     * 而文件路径是配置质量，两条路径画质对不上。 */
    void SetMjpegQuality(int q) { m_mjpeg.SetQuality(q); m_bar.SetMjpegQuality(q); }

    /* ---- 推流：转发给子模块 CCompositeSink（= UvcSink）----
     * 推流逻辑在 CompositeUvcSink.cpp，不在本文件 —— 与 FilterGraph 的
     * "源 / 渲染器"分工一致。 */
    int  AttachCamera(const COMP_CAM_DESC *d, int *outPort);
    void DetachCamera();
    int  StartPush();
    void StopPush();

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
    /* ---- 子模块 ---- */
    CCompositeSink   m_sink;      /* 推流（= UvcSink） */
    CCompositeMjpeg  m_mjpeg;     /* MJPEG 编码（= MjpegEncode 滤镜） */
    CCompositeColorbar m_bar;     /* 彩条源（= Camera 库的 TakeColorbar） */

    /* ---- 视频文件播放列表（顺序即播放顺序，循环）----
     * 空 = 彩条模式（与 Camera 库同语义：没配文件就出彩条，不是黑屏）。
     * 列表可运行期热替换（见 SetPlaylist），当前文件播到 EOF 才切下一个。 */
    std::vector<std::string> m_paths;
    mutable std::mutex       m_pathMx;
    std::atomic<int>         m_pathCount{ 0 };   /* 无锁判断"有没有视频文件" */
    size_t                   m_pathIdx = 0;
    /* 彩条的时间戳与节拍：都按【真实墙钟】走（不是累加帧周期）—— 主时钟由麦克风
     * 按墙钟推进（无文件时补静音），拿累加值去比会因 sleep 误差被判成落后帧丢掉。 */
    std::chrono::steady_clock::time_point m_barAnchor{ std::chrono::steady_clock::now() };
    std::chrono::steady_clock::time_point m_barNext{ std::chrono::steady_clock::now() };

    bool HasVideo() const { return m_pathCount.load(std::memory_order_relaxed) > 0; }
    /* EOF：切列表里的下一个文件（PTS 跨文件继续累加，见实现注释） */
    bool NextFile();
    /* 彩条模式（无视频文件）：产一帧推进视频环。返回 false = 本帧没出来 */
    bool TakeColorbarFrame();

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
