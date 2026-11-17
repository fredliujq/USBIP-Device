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
/* 子模块：编码（共用库 MjpegEncoder / H264 / H265）与彩条源。
 * 本类只管"源"：解封装 / 解码 / 双环 / 主时钟 / 取数。
 * 【库内不再有 MJPEG 编码模块】原先那份 CompositeMjpeg 已删除，MJPEG 一律走
 * MediaCommon 的 MjpegEncoder（参数清单见 MjpegEncoder.h）。 */
#include "CompositeColorbar.h"

#include <vector>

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
     * 清空（回到彩条模式）。运行期可调：当前文件播到末尾后按新列表继续 ——
     * 即"不打断正在播的文件"，与原来的 camera 库源引擎同语义。 */
    void SetPlaylist(const char *const *pathsUtf8, int count);

    /* MJPEG 质量 1..100（<=0 忽略）。两条会编 MJPEG 的路径都用它，否则画质口径
     * 会不一致：彩条源（无视频文件时的回退画面）与出口编码器 —— FillVideo 每帧
     * 把 m_jpegQuality 带给 m_outEnc，单格式 MJPEG 与双格式选中 MJPEG 那一路都
     * 走它。 */
    void SetMjpegQuality(int q)
    {
        if (q <= 0 || q > 100) return;
        m_jpegQuality.store(q, std::memory_order_relaxed);
        m_bar.SetMjpegQuality(q);
    }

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
    /* 第二路输出格式（双格式）：FgVF_*；< 0 = 单格式（描述符只声明一路）。
     * 与 SetOutVideoHeader 的 eFormat 一起构成 UVC 描述符的 idx1 / idx2。
     * 只有"设备层描述符支持的那三种组合"才算数（见 DualFormatSupported）。 */
    void SetOutVideoFormat2(int eFormat2) { m_eFormat2 = eFormat2; }
    int  OutVideoFormat2() const { return m_eFormat2; }
    bool IsDualFormat() const { return DualFormatSupported(); }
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
    AVPacket *pkt;                                      /* 读包复用：解码线程每轮 av_read_frame 用它，
                                                         * 读完 unref，不再每包 av_packet_alloc/free */
    SwsContext *sws;
    SwrContext *swr;
    bool swrDirty;
    int  swsW, swsH, swsFmt;                            /* sws 复用条件：源宽/高/源格式 */
    int  swsOW, swsOH;                                  /* sws 复用条件：帧（设备）宽/高 */
    int  swsDW, swsDH;                                  /* sws 复用条件：内容宽/高（letterbox 后） */
    std::vector<uint8_t> m_blackRow;                    /* 一整行 YUY2 黑边（按需重建，解码线程用） */
    /* 解码输出的尺寸 = 设备（出口）宽高：文件分辨率与摄像头分辨率不一致时，
     * 解码帧必须先缩放到这个尺寸再进队列（见 DecodePacket 的 sws 段）。
     * OpenFile 里在 m_vidMx 内从 m_outVideo 快照；解码线程只读这两个值，
     * 不再裸读与推流线程共享的 m_outVideo。0 = 上层没给设备尺寸 → 跟随源。 */
    int  m_decOutW, m_decOutH;
    FgAnnexB annexb;
    bool passthrough;                                   /* 【单格式】true = 压缩帧透传（不解码视频） */
    /* 源的编码（库内域 FgVF_*；-1 = 不是可直通的压缩格式）。双格式下用来判断
     * "主机选中的这一路是不是就是源的编码" → 是就直通，不是才解码。 */
    int  m_srcFmt = -1;
    /* 主机当前选中的那一路（推流线程写、解码线程读）。双格式下解码线程据此决定
     * 这一包"直通"还是"解码"；单格式下不用（走静态的 passthrough）。 */
    std::atomic<int> m_reqFmt{ -1 };
    /* ---- 双格式（UVC 描述符声明两路，主机 COMMIT 选一路）----
     * m_eFormat2 < 0 = 单格式（描述符只一路，行为与加这个字段之前完全一致）。
     * 双格式时 m_outVideo.eFormat 是 idx1、m_eFormat2 是 idx2，库按【主机选中的
     * 那一路】出帧：选中的路就是库的输出格式，YUY2 直出、其余现场编码。
     * 【直通是动态的，不是"双格式一律不直通"】见 UsePassthroughNow()：
     * 选中的那一路 == 源编码（H.264 / H.265）就直通（零解码、画质无损），选中
     * 另一路才解码。代价是直通期间解码器没有喂数据，主机【中途】换到另一路时
     * 解码器是冷的，要等下一个 IDR 才能出图 → 换路后黑屏一段（最长约一个 GOP）。
     * 中途换路很少见，接受；真要修请走"换路时 seek 回上一个 IDR + 全速追帧"，
     * 【不要】改成双格式恒不直通 —— 那会让 H.264 那一路变成"解码 + 重编码"。 */
    int  m_eFormat2 = -1;
    /* 双格式出口的重编状态（仅推流线程触碰）：
     * 换路（主机 COMMIT 换了那一路）必须立刻出一个关键帧，否则主机要等到下一个
     * GOP 才出图；平时每秒一个 IDR/IRAP，中间用 P 帧。 */
    int  m_outEncFmt = -1;        /* 上一次编码用的格式（-1 = 还没编过） */
    int  m_outEncKeyLeft = 0;     /* >0 = 还差这么多帧才到下一个关键帧 */
    /* MJPEG 质量：由 API 线程写（composite_set_mjpeg_quality），推流/解码线程读，
     * 所以用原子量（原来是个裸 int —— 值本身无害，但那是数据竞争）。
     * 默认值见 MjpegEncoder.h（全工程一份）。 */
    std::atomic<int> m_jpegQuality{ MJPEG_DEFAULT_QUALITY };
    /* ---- 子模块 ---- */
    CCompositeColorbar m_bar;     /* 彩条源 */
    CCompositeEncoder m_outEnc;   /* 双格式出口：把解码帧编成主机选中的那一路 */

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
    /* 双格式是否真的成立：只有设备层描述符支持的三种组合才算（与 vcam_camera.c
     * 的 desc->Format 编码 3/6/7 一一对应）。其余组合（如 YUY2+MJPEG）落回单格式。 */
    bool DualFormatSupported() const;
    /* 当前这一包该不该直通（不解码）：
     *   单格式 → 静态的 passthrough（打开文件时定，行为与以前完全一致）；
     *   双格式 → 主机选中的那一路 == 源的编码才直通（选另一路时必须解码出 YUY2
     *            才能现场编成目标格式）。
     * 由解码线程调用，读 m_reqFmt（推流线程写）。 */
    bool UsePassthroughNow() const;
    /* 当前目标输出格式：单格式 = m_outVideo.eFormat；双格式 = 主机选中的那一路
     * （拿不到就按 idx1）。推流线程调用；同时负责把结果写进 m_reqFmt 供解码线程用。 */
    int  ResolveTargetFmt();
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

    /* ---- 视频帧对象池 ----
     * 原先每帧 new FgVideoFrame() + data.resize(w*h*2)：4K 下等于每帧一次十几 MB
     * 的分配与清零（每秒 30 次）。改成池化复用 —— 生产者（解码线程 / 彩条）
     * Acquire，消费者（FillVideo）用完 Release；环自身在"溢出丢最旧 / 清空"时仍是
     * delete（那些帧本来就要丢弃，不入池）。
     * 两个线程都会碰，用一把小锁保护；池满（FG_FRAME_POOL_CAP）时多余的直接 delete。
     * 【Release 不清 data】连长度都不清：缓冲区的 size 留着，下一帧"容量够就不 resize"，
     * 从而连 vector::resize 的清零都省掉（长度看 FgVideoFrame::len）。
     * 【只动内存分配，不碰时间戳与节流】：Acquire 会把帧头字段复位，生产者随后
     * 照旧写 pts/dts/格式，语义与 new 出来的新帧一致。 */
    std::mutex                 m_poolMx;
    std::vector<FgVideoFrame*> m_pool;
    FgVideoFrame* AcquireVideoFrame();
    void          ReleaseVideoFrame(FgVideoFrame *f);

    /* ---- 音频块对象池（同上一套，块小、收益只是"顺手"）----
     * FgAudioBlock::data 每次都是"先按上界 resize、再收缩到实际长度"，回收后进池复用。 */
    std::mutex                 m_aPoolMx;
    std::vector<FgAudioBlock*> m_aPool;
    FgAudioBlock* AcquireAudioBlock();
    void          ReleaseAudioBlock(FgAudioBlock *b);
    std::vector<uint8_t> m_audioPend;                   /* FillAudio 的块内剩余（跨窗口续取） */
    size_t               m_audioPendPos;
    /* 开流对齐缺口（微秒）：TrimAudioTo 发现"画面当前位置还在音频环头块之前"时，
     * 不再把主时钟前跳到块头（旧行为会让画面起点之后的视频帧整体被判落后帧 ——
     * 直通（264/265）一路丢到下一个 IDR，黑屏一个 GOP），而是把缺口记在这里，
     * 由 FillAudio 的补静音机制按真实时间走完后再送真实数据。
     * 只在 FillAudio 线程（持 m_audMx）内读写，TrimAudioTo 进出各清/写一次。 */
    long long            m_audioTrimGapUs = 0;
    /* 接入窗口【一次性】放行标志：开麦对齐（resume）一旦完成时钟锚定，本会话的
     * 接入窗口即告结束。不能让"距上次视频交付 < 300ms"把门重新关上 —— 直通腿的
     * IDR hold 会暂停 FillVideo 约 300ms，门一旦可重闭，锚定后的补静音与取数会被
     * 重新压住：主时钟停在锚点而画面继续前进（音画失步），且二次 resume 会把
     * m_audioPend 里已裁好的旧内容整段丢弃/错位送出。StartPlay 复位。
     * 仅在 FillAudio 线程读写。 */
    bool                 m_audioJoinDone = false;
    /* 【单调画面游标】最近送出帧的内容位置。stale（画面落后音频）判定必须用它，
     * 不能用"这一帧自己的 dts"——mkv 等容器没有 dts，代码以呈现序 pts 充当，
     * B 帧使其逐帧乱序回退（实测 100ms+ > FG_VIDEO_STALE_US），按帧判定会因
     * 回退误武装"等关键帧"（黑屏一个 GOP + 跳变越头 = 永久不同步）。
     * StartPlay 归零（首帧送达时初始化）、NextFile/SeekMs 随新时间线重建。
     * 仅推流线程（FillVideo）读写。 */
    long long            m_vCursorUs = 0;
    bool                 m_vCursorInit = false;   /* false = 本会话尚未送出过帧 */
    /* 本会话已送出的视频帧数（接入窗口放行条件，见 FG_JOIN_MIN_VIDEO_FRAMES）。
     * 仅推流线程（FillVideo）递增、FillAudio 线程读取——原子量。 */
    std::atomic<int>     m_vJoinFrames{ 0 };
    /* 【聚合诊断】丢帧/等待/饿帧计数（FillVideo 逐帧累积，5 秒汇总一条，
     * 只在实际发生时打印 —— 原逐帧 [vdrop]/[vstarve]/[vhold] 会刷爆日志）。
     * 仅推流线程（FillVideo）读写。 */
    int                  m_vDropCnt = 0;      /* 落后帧丢弃（直通=丢到关键帧） */
    int                  m_vHoldCnt = 0;      /* 关键帧领先时钟被 hold 的次数 */
    int                  m_vRepeatCnt = 0;    /* 环空但插帧补齐（产帧不足，正常降级） */
    int                  m_vStarveCnt = 0;    /* 视频环空且插帧也拿不出帧（真断帧）次数 */
    ULONGLONG            m_vLogWinMs = 0;
    /* 【插帧缓存】视频环空时把最近一次送出的帧再送一遍：主机（USB/IP 上的 UVC）
     * 对"连续多帧没有数据"的处理未定义，可能当成流中断而重置解码器/重新协商，
     * 表现为黑屏一闪或画面重置。插帧在视觉上就是重复显示一帧（等价渲染器维持
     * 上一画面），但流保持连续。
     * 只缓存【每帧独立】的格式（YUY2/MJPEG）：H.264/H.265 压缩包重复送会让主机
     * 把同一 AU 解两遍、破坏时间戳单调与参考链，故绝不缓存（见 FillVideo 缓存点）。
     * 用 m_lastMx 保护（FillVideo 单线程读写，但 CloseFile/切文件时从其内部清）：
     * StartPlay 整场开播清一次，CloseFile/NextFile 故意不清 —— 切文件空窗期仍靠
     * 它补帧，避免黑屏。缓存格式必须与当前目标一致，换路后旧字节不可用。 */
    std::mutex           m_lastMx;
    std::vector<uint8_t> m_lastSent;
    FgVideoHeader        m_lastHdr{};
    bool                 m_lastSentOk = false;
    /* 【临时诊断】供数不足统计（FillAudio 每 1ms 一窗，5 秒汇总一条，提交前移除）：
     * take<want = 本窗 UAC 会补静音（听感断续）；配合麦侧 PUSH 突发计数定位
     * "开播后一段时间音质不好"。仅 FillAudio 线程读写。 */
    int                  m_audDbgShort = 0;    /* take<want 次数 */
    int                  m_audDbgZero  = 0;    /* take==0 次数 */
    long long            m_audDbgGapUs = 0;    /* 累计缺口 */
    ULONGLONG            m_audDbgWinMs = 0;    /* 窗口起点 */

    /* ---- 【线程安全】提供方线程 与 源装卸 的互斥 ----
     * FillVideo（UVC 推流线程）与 FillAudio（虚拟麦驱动线程，每 1ms 一次）会和
     * 解码线程在【文件末尾】调用的 CloseFile/OpenFile、以及 StartPlay/SeekMs 并发，
     * 而下面这些非原子状态是跨线程共享的：
     *   m_vidMx → m_outEncFmt / m_outEncKeyLeft / m_needKey / m_outVideo（都是【状态】）
     *   m_audMx → m_audioPend / m_audioPendPos
     * 原 FilterGraph 源引擎靠"播放中从不 CloseFile（EOF 只 seek 回本文件）"规避了这个
     * 竞争；本库支持多文件列表后，文件末尾会在【解码线程】里 CloseFile/OpenFile，
     * 于是必须显式加锁 —— 否则虚拟麦/推流线程正在读写的数据被清空，进程崩溃。
     * 三把锁分开的原因：视频出口编码可能耗时数毫秒，不能拖住 1ms 周期的音频供数；
     * 而编码本身也不能在持有 m_vidMx 时做（否则切文件要等编码完），故拆出 m_encMx。 */
    std::mutex m_vidMx;
    std::mutex m_audMx;
    /* 编码器互斥：m_outEnc 只在【推流线程编码】与【解码线程 CloseFile 复位】两处
     * 被触碰，两者必须串行（编码到一半被 Reset 会崩）。
     * 加锁顺序（从不同时持有两把）：FillVideo = 先持 m_vidMx 取状态 → 放锁 →
     * 持 m_encMx 编码；CloseFile = 持 m_vidMx 更新状态 → 内层持 m_encMx 复位。 */
    std::mutex m_encMx;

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
    /* 上面 pending 的置位时刻：等首个音频块锚定超过 FG_ANCHOR_WAIT_MS 仍等不到
     * （文件无音轨/音频解码失败）就放弃等待，主时钟按静音照常推进 —— 否则时钟
     * 永久冻结，vhold/落后判定全部卡死（实测循环边界黑屏到关播）。 */
    std::atomic<ULONGLONG> m_audioAnchorPendingMs{ 0 };
    /* 【文件切换护栏】NextFile 在解码线程重建文件（CloseFile→OpenFile）期间置位：
     * 这不是"重新开麦"，FillAudio 绝不能走开麦对齐（实测循环第二轮 vFresh=0 时
     * 走"清环+等首块锚定"，无音轨文件永远等不到锚定 → 主时钟冻结 → 死锁）。 */
    std::atomic<bool>      m_fileSwitching{ false };
    /* 【会话重建护栏】StopPlay→StartPlay 重建解码会话期间置位：麦克风的开播边沿
     * 常与摄像头重开同帧到达（主机 COMMIT 与 UAC alt=1 相差几毫秒），若此时走
     * 开麦对齐，读到的是半旧半新状态（CloseFile 已清 dec，而 lp/ap 还是上一轮
     * 几十秒的值）→ TrimAudioTo 从旧环裁出一段旧内容送出去，然后会话复位、
     * 歌从头再锚 —— 开麦先响 ~0.5s 错误位置的声音再重来（实测音质异常主因）。 */
    std::atomic<bool>      m_sessionSwitching{ false };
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

};
