/* CompositeUvcSink.h —— 推流模块：取帧 → 推给摄像头
 *
 * 【整段照搬 FilterGraph\Filters\Renderers\UvcSink\UvcSink.h/.cpp】
 * 只去掉插件外壳（IVideoRenderPlugin / SetFrameCallback / 插件导出），
 * m_fn 回调取帧改为直接调源的 FillVideo。
 *
 * 为什么单独成文件（而不是塞进源里）：FilterGraph 里它本来就是独立的渲染器
 * 模块，与源分工明确 —— 源管"出什么帧"，这里管"帧怎么交给驱动"。而"怎么交"
 * 恰恰决定音画同步（开流判断 / 接入窗口 / 背压），必须能单独对照维护。
 *
 * 注意 m_needKey：本模块自己有一份（接入窗口用），与源那份（丢帧用）彼此独立，
 * 与 FilterGraph 的"源一份 + 渲染器一份"结构一致。
 */
#pragma once
#include "CompositeInternal.h"
#include "vcam_camera.h"

class CCompositeSource;                 /* 取帧用（避免与本头文件循环包含） */

class CCompositeSink
{
public:
    CCompositeSink(CCompositeSource *src) : m_src(src) {}

    void SetBitmapInfo(const FgVideoHeader &h);          /* 宽/高/fps/格式 */
    /* 第二路输出格式（FgVF_*；< 0 = 单格式）。必须在 Attach 之前设 ——
     * 它决定描述符是单路还是双路（见 MapFormatDual）。 */
    void SetFormat2(int eFormat2) { m_eFormat2 = eFormat2; }
    int  Attach(const COMP_CAM_DESC *d, int *outPort);   /* = CUvcSink::Start 的挂载部分 */
    void Detach();
    int  Start();
    void Stop();

    /* 主机是否已打开本摄像头（= 外部应用正在播）。由库内 UVC 开/关流事件维护，
     * 供调用方查询"是否在播"（Camera 库的 VCamCameraIsStreaming 已废弃）。 */
    int  HostOpen() const { return hostOpen.load() ? 1 : 0; }

    /* 主机当前 COMMIT 选定的输出格式（库内域 FgVF_*）；-1 = 未知
     * （未开流 / 查询失败 / 非双格式）。双格式出口按它决定这一帧该编成什么。
     * 内部节流 250ms（与设备层的格式查询节流一致），可按帧调用。 */
    int  HostSelectedFmt();

private:
    void Loop();                                         /* = CUvcSink::Loop */
    /* 推一帧（含背压重试，对齐旧架构 PushFrame） */
    bool PushWithBackpressure(const uint8_t *p, unsigned long n);
    /* 推一帧；没推成功就重置"必须等到关键帧"（见实现注释） */
    void PushOrResync(const uint8_t *p, unsigned long n);
    /* 接入窗口复位：主机关流 / 重新开流都要重新走"首帧必须关键帧 + hold" */
    void ResetWindow();
    bool IsCompressed() const;                           /* H.264 / H.265 需要"首帧必须关键帧" */
    bool NeedsIdrHold() const;                           /* H.264 / H.265 重复推 IDR */
    static int MapFormat(int e);                         /* 库内格式 → 摄像头库 Format（单格式） */
    /* 单/双格式 → 摄像头库 VCAM_CAMERA_DESC.Format（0/1/2/5 单路，3/6/7 双路） */
    static int MapFormatDual(int e1, int e2);
    static void CALLBACK CamStateThunk(unsigned long port, VCAM_CAMERA_STATE st, void *ctx);
    void OnHostState(int iState);

    CCompositeSource *m_src;

    int   m_w = 1920, m_h = 1080, m_fps = 30, m_eFormat = FgVF_MJPEG;
    int   m_eFormat2 = -1;                               /* 第二路输出格式（<0 = 单格式） */
    unsigned long m_port = 0;
    /* 主机选定格式的缓存（HostSelectedFmt 用；只推流线程触碰） */
    int       m_hostFmt = -1;
    ULONGLONG m_hostFmtTick = 0;
    std::atomic<bool> hostOpen{ false };                 /* 主机已打开摄像头（状态回调线程写） */
    bool m_lastHostOpen = false;                         /* 仅推流线程：上次的开流状态（边沿判断） */
    std::vector<uint8_t> m_buf;

    /* ---- 接入窗口状态（仅推帧线程触碰）---- */
    bool  m_needKey = true;                              /* 开流后还在等第一个关键帧 */
    bool  m_holdActive = false;                          /* 正在重复推首个 IDR */
    std::chrono::steady_clock::time_point m_holdEnd{ std::chrono::steady_clock::now() };
    std::vector<uint8_t> m_firstIdr;                     /* 开流后的首个关键帧 */

    std::thread   thread;
    std::atomic<bool> running{ false };
};

/* ---- 常量（照搬 UvcSink.h）---- */
/* 开流后重复推【同一个 IDR】的窗口时长：播放器打开设备后有一段"接入窗口"，
 * 窗口内任意时刻接入都必须能拿到完整 IDR，否则要等到下一个 GOP 才出图。
 * （对齐旧架构 vcam_source.cpp 的 kDefaultIdrHoldMs） */
static const int FG_UVC_IDR_HOLD_MS   = 300;
/* 背压重试的放弃时限：主机关流后驱动的 pending 缓冲无人消费，PushFrame 会
 * 一直返回 ERROR_BUSY —— 必须给个上限，否则推帧线程回不到状态检查点。 */
static const int FG_UVC_BUSY_GIVEUP_MS = 1000;
