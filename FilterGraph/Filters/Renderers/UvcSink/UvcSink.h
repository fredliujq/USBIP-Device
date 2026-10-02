/* UvcSink.h —— UVC 渲染插件（纯传输）
 * 按 fps 节拍向框架回调取裸流帧，PushFrame 送摄像头传输库。
 * 不含解码/编码/同步 —— 同步在框架链内完成。
 * param：w=1920;h=1080;fps=30;fmt=h264|mjpeg|yuy2;name=xxx;port=0
 */
#pragma once
#include "vcam_fg.h"
#include <atomic>
#include <string>
#include <thread>
#include <vector>

/* ---- 常量 ---- */
static const int FG_UVC_DEFAULT_W     = 1920;
static const int FG_UVC_DEFAULT_H     = 1080;
static const int FG_UVC_DEFAULT_FPS   = 30;
static const int FG_UVC_DEFAULT_FMT   = FgVF_MJPEG;

class CUvcSink : public IVideoRenderPlugin
{
public:
    CUvcSink();

    void Destroy() override;
    int  SetBitmapInfo(const FgVideoHeader &h) override;
    void SetFrameCallback(FG_VIDEO_CALLBACK_FN fn, void *pParam) override;
    int  Start() override;
    int  Stop() override;
    void OnHostState(int iState);                   /* 摄像头状态回调（int 避免头依赖） */

private:
    static int MapFormat(int e);
    void Loop();

    FG_VIDEO_CALLBACK_FN m_fn;
    void *m_pCtx;
    int   m_w, m_h, m_fps, m_eFormat;
    int   m_cfgPort;
    ULONG m_port;
    bool  hostOpen;                                 /* 主机已打开摄像头 */
    std::wstring m_strName;
    std::vector<uint8_t> m_buf;
    std::thread   thread;
    std::atomic<bool> running;
};
