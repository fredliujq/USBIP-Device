/* UvcSink.h —— UVC 渲染插件（纯传输）
 * 按 fps 节拍向框架回调取裸流帧，PushFrame 送摄像头传输库。
 * 不含解码/编码/同步 —— 同步在框架链内完成。
 * param：w=1920;h=1080;fps=30;fmt=h264|mjpeg|yuy2;name=xxx;port=0
 */
#pragma once
#include "vcam_fg.h"
#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

/* ---- 常量 ---- */
static const int FG_UVC_DEFAULT_W     = 1920;
static const int FG_UVC_DEFAULT_H     = 1080;
static const int FG_UVC_DEFAULT_FPS   = 30;
static const int FG_UVC_DEFAULT_FMT   = FgVF_MJPEG;
/* 开流后重复推【同一个 IDR】的窗口时长：播放器打开设备后有一段"接入窗口"，
 * 窗口内任意时刻接入都必须能拿到完整 IDR，否则要等到下一个 GOP 才出图。
 * （对齐旧架构 vcam_source.cpp 的 kDefaultIdrHoldMs） */
static const int FG_UVC_IDR_HOLD_MS   = 300;
/* 背压重试的放弃时限：主机关流后驱动的 pending 缓冲无人消费，PushFrame 会
 * 一直返回 ERROR_BUSY —— 必须给个上限，否则推帧线程回不到状态检查点。 */
static const int FG_UVC_BUSY_GIVEUP_MS = 1000;

class CUvcSink : public IVideoRenderPlugin
{
public:
    CUvcSink();

    void Destroy() override;
    int  SetBitmapInfo(const FgVideoHeader &h) override;
    void SetFrameCallback(FG_VIDEO_CALLBACK_FN fn, void *pParam) override;
    int  Start() override;
    int  Stop() override;
    int  IsHostOpen() override;                     /* 主机是否正在取流（hostOpen） */
    void OnHostState(int iState);                   /* 摄像头状态回调（int 避免头依赖） */

private:
    static int MapFormat(int e);
    void Loop();
    /* 推一帧（含背压重试，对齐旧架构 PushFrame） */
    bool PushWithBackpressure(const uint8_t *p, ULONG n);
    /* 推一帧；没推成功就重置"必须等到关键帧"（见实现注释） */
    void PushOrResync(const uint8_t *p, ULONG n);
    /* 接入窗口复位：主机关流 / 重新开流都要重新走"首帧必须关键帧 + hold" */
    void ResetWindow();
    bool IsCompressed() const;                      /* H.264 / H.265 需要"首帧必须关键帧" */
    bool NeedsIdrHold() const;                      /* 仅 H.264 重复推 IDR（见实现注释） */

    FG_VIDEO_CALLBACK_FN m_fn;
    void *m_pCtx;
    int   m_w, m_h, m_fps, m_eFormat;
    int   m_cfgPort;
    ULONG m_port;
    std::atomic<bool> hostOpen;                     /* 主机已打开摄像头（状态回调线程写） */
    std::wstring m_strName;
    std::vector<uint8_t> m_buf;

    /* ---- 接入窗口状态（仅推帧线程触碰）---- */
    bool  m_needKey;                                /* 开流后还在等第一个关键帧 */
    bool  m_holdActive;                             /* 正在重复推首个 IDR */
    std::chrono::steady_clock::time_point m_holdEnd;
    std::vector<uint8_t> m_firstIdr;                /* 开流后的首个关键帧 */

    std::thread   thread;
    std::atomic<bool> running;
};
