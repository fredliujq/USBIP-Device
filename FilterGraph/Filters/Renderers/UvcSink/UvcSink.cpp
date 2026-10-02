/* UvcSink.cpp —— UVC 渲染插件实现（声明见 UvcSink.h） */
#include "UvcSink.h"
#include <tchar.h>
#include <cstring>
#include <cstdlib>
#include <chrono>

#include "vcam_camera.h"

namespace {

int GetParamInt(const wchar_t *param, const wchar_t *key, int def)
{
    if (param == nullptr) return def;
    std::wstring k = key; k += L"=";
    const wchar_t *p = wcsstr(param, k.c_str());
    if (p == nullptr) return def;
    return (int)wcstol(p + k.size(), nullptr, 10);
}

void CALLBACK UvcStateThunk(ULONG, VCAM_CAMERA_STATE state, void *ctx)
{ ((CUvcSink *)ctx)->OnHostState((int)state); }

} // namespace

void CUvcSink::OnHostState(int iState)
{ hostOpen = (iState == VCAM_CAM_STATE_OPENED); }

CUvcSink::CUvcSink()
{
    m_fn = nullptr; m_pCtx = nullptr;
    m_w = FG_UVC_DEFAULT_W; m_h = FG_UVC_DEFAULT_H;
    m_fps = FG_UVC_DEFAULT_FPS; m_eFormat = FG_UVC_DEFAULT_FMT;
    m_cfgPort = 0; m_port = 0; hostOpen = false;
    running = false;
}

void CUvcSink::Destroy() { delete this; }

int CUvcSink::SetBitmapInfo(const FgVideoHeader &h)
{
    m_w = h.iWidth; m_h = h.iHeight;
    if (h.iFps > 0) m_fps = h.iFps;
    m_eFormat = h.eFormat;
    return 1;
}

void CUvcSink::SetFrameCallback(FG_VIDEO_CALLBACK_FN fn, void *pParam)
{ m_fn = fn; m_pCtx = pParam; }

int CUvcSink::MapFormat(int e)
{
    switch (e) {
    case FgVF_YUY2:  return 0;   /* 描述符 YUY2 */
    case FgVF_MJPEG: return 1;
    case FgVF_H264:  return 2;
    case FgVF_H265:  return 5;
    default:         return 1;
    }
}

int CUvcSink::Start()
{
    if (m_port != 0) return 1;                        /* 已启动 */
    VCAM_CAMERA_DESC d;
    memset(&d, 0, sizeof(d));
    d.Port = (int)m_cfgPort;
    d.Width = m_w; d.Height = m_h; d.Fps = m_fps;
    d.Format = MapFormat(m_eFormat);
    d.AutoBar = 0;                                    /* 帧由回调供给 —— 纯传输 */
    d.StateCallback = UvcStateThunk;
    d.CbCtx = this;
    if (!m_strName.empty()) d.Name = m_strName.c_str();
    LONG r = VCamCameraAdd(&d, &m_port);
    if (r != 0) return 0;

    /* 帧缓冲：压缩帧上界 W*H，原始 YUY2 为 W*H*2 —— 取大者 */
    size_t sz1 = (size_t)m_w * m_h * 2;
    size_t sz2 = (size_t)m_w * m_h;
    m_buf.resize(sz1 > sz2 ? sz1 : sz2);
    running = true;
    thread = std::thread(&CUvcSink::Loop, this);
    return 1;
}

int CUvcSink::Stop()
{
    running = false;
    if (thread.joinable()) thread.join();
    if (m_port != 0) { VCamCameraRemove(m_port); m_port = 0; }
    return 1;
}

void CUvcSink::Loop()
{
    const auto period = std::chrono::microseconds(1000000LL / (m_fps > 0 ? m_fps : 1));
    auto next = std::chrono::steady_clock::now();
    while (running) {
        if (hostOpen && m_fn != nullptr) {
            int len = (int)m_buf.size();
            FgVideoHeader hdr;
            memset(&hdr, 0, sizeof(hdr));
            hdr.iWidth = m_w; hdr.iHeight = m_h; hdr.iFps = m_fps; hdr.eFormat = m_eFormat;
            int n = m_fn(m_buf.data(), &len, &hdr, m_pCtx);
            if (n > 0) VCamCameraPushFrame(m_port, m_buf.data(), (ULONG)n);
        }
        next += period;
        auto now = std::chrono::steady_clock::now();
        if (now < next) std::this_thread::sleep_until(next);
        else            next = now;
    }
}

/* ---- 插件导出 ---- */
static const GUID UvcSinkID =
{ 0x2c8e4a20, 0x7d51, 0x4b9f, { 0x88, 0xa3, 0x19, 0xd2, 0x4e, 0x5b, 0x6c, 0x7d } };

extern "C" __declspec(dllexport) IFgPluginBase* FgCreateInstance()
{ return new CUvcSink(); }

extern "C" __declspec(dllexport) int FgGetPluginBaseInfo(CFgPluginInfo &info)
{
    memset(&info, 0, sizeof(info));
    info.m_PluginID  = UvcSinkID;
    info.m_eMainType = Fg_VR;
    wcscpy_s(info.m_strName, _T("UVC摄像头输出"));
    wcscpy_s(info.m_strICON, _T(""));
    return 1;
}
