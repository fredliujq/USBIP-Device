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
    m_needKey = true; m_holdActive = false;
    m_holdEnd = std::chrono::steady_clock::now();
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
    /* 大分辨率 / 高帧率走 USB3.0 SuperSpeed（对齐老程序 CameraApp 的 -usb3 开关）：
     * USB2.0 HS 的等时带宽与周期性调度余量小，开麦后还要再占一份，4K@60 容易被
     * 驱动拒绝推送（BUSY）→ 压缩流丢帧断链 → 黑屏。常规分辨率仍走 USB2.0。 */
    d.Usb3 = (m_w >= 2560 || m_fps >= 50) ? 1 : 0;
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

bool CUvcSink::IsCompressed() const
{ return m_eFormat == FgVF_H264 || m_eFormat == FgVF_H265; }

/* 推一帧；没推成功（背压放弃 / 尺寸超限）就等于这一帧根本没到主机。
 * 压缩流少一帧，参考链就断了 —— 若继续照常推后面的 P/B 帧，主机解码器会一直
 * 解不出图（4K@60 开麦后丢帧 → 长时间黑屏，缺的就是这一步）。
 * 因此失败后必须重新回到"等下一个关键帧"，从 IRAP 重新起链。
 * 未压缩格式每帧独立显示，不需要。 */
void CUvcSink::PushOrResync(const uint8_t *p, ULONG n)
{
    if (PushWithBackpressure(p, n)) return;
    if (IsCompressed()) m_needKey = true;
}

/* 接入窗口（重复推首个关键帧）：H.264 与 H.265 都需要。
 * 播放器/相机应用打开设备后要在任意时刻接入都能拿到 IDR/IRAP，否则要等到
 * 源片的下一个 GOP 才出图；实测 H.265 只推一次时，Media Foundation 消费端
 * 会错过首帧，报 "PPS id out of range" + 丢参考帧。 */
bool CUvcSink::NeedsIdrHold() const
{ return m_eFormat == FgVF_H264 || m_eFormat == FgVF_H265; }

void CUvcSink::ResetWindow()
{
    m_needKey    = true;
    m_holdActive = false;
    m_firstIdr.clear();
}

/* 推一帧（含背压重试）。对齐旧架构 vcam_source.cpp 的 PushFrame：
 * 驱动 PendingBuffer 满时返回 ERROR_BUSY(170)，sleep 1ms 重试；到点放弃 ——
 * 主机关流后 pending 无人消费会一直 BUSY，不给上限的话本线程永远回不到
 * 状态检查点（表现为停不了推流、摄像头卸不掉）。 */
bool CUvcSink::PushWithBackpressure(const uint8_t *p, ULONG n)
{
    if (m_port == 0 || p == nullptr || n == 0) return false;
    /* 尺寸上界按格式区分：YUY2 是原始帧 W*H*2，压缩帧以 W*H 为限
     * （与 vcam_camera.c 的 VCamCameraPushFrame 一致）。超限整帧丢弃。 */
    const size_t maxFrame = (m_eFormat == FgVF_YUY2)
                                ? (size_t)m_w * (size_t)m_h * 2
                                : (size_t)m_w * (size_t)m_h;
    if (n > maxFrame) return false;

    const auto giveUpAt = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(FG_UVC_BUSY_GIVEUP_MS);
    for (;;) {
        if (!running.load(std::memory_order_relaxed)) return false;
        if (!hostOpen.load(std::memory_order_relaxed)) return false;
        const LONG r = VCamCameraPushFrame(m_port, p, n);
        if (r == 0) return true;
        if (r == 170) {                     /* ERROR_BUSY：驱动 pending 缓冲满 */
            if (std::chrono::steady_clock::now() >= giveUpAt) return false;
            /* 用 1ms 而不是 0：sleep(0) 只让给同优先级线程，会退化成占核忙等，
             * 反而拖慢驱动的工作线程；1ms 对 33ms 的帧周期完全无感。 */
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        return false;                       /* 其它错误：不重试 */
    }
}

void CUvcSink::Loop()
{
    const auto period = std::chrono::microseconds(1000000LL / (m_fps > 0 ? m_fps : 1));
    auto next = std::chrono::steady_clock::now();
    while (running) {
        if (!hostOpen.load(std::memory_order_relaxed)) {
            /* 主机关流：接入窗口复位 —— 下次开流重新走"首帧必须关键帧 + hold" */
            ResetWindow();
        } else if (m_fn != nullptr) {
            if (m_holdActive) {
                /* ② 接入窗口：重复推同一个 IDR，覆盖播放器的接入时间。
                 *    期间不取新帧（与旧架构同语义）—— IDR 会重置 DPB，
                 *    中间不能插入 P 帧，否则参考链断裂会花屏。 */
                if (m_firstIdr.empty() || std::chrono::steady_clock::now() >= m_holdEnd)
                    m_holdActive = false;
                else
                    PushWithBackpressure(m_firstIdr.data(), (ULONG)m_firstIdr.size());
            } else {
                int len = (int)m_buf.size();
                FgVideoHeader hdr;
                memset(&hdr, 0, sizeof(hdr));
                hdr.iWidth = m_w; hdr.iHeight = m_h; hdr.iFps = m_fps; hdr.eFormat = m_eFormat;
                const int n = m_fn(m_buf.data(), &len, &hdr, m_pCtx);
                if (n > 0) {
                    /* ① 压缩直通：开流后必须先拿到关键帧，之前的非关键帧一律丢弃。
                     *    播放器可能在任意时刻接入，落在 GOP 中间拿到 P 帧是解不出图的。
                     *    未压缩（YUY2）每帧都可独立显示，不需要这一步。 */
                    if (m_needKey && IsCompressed()) {
                        if ((hdr.iFlags & FG_FRAME_FLAG_KEY) != 0) {
                            m_firstIdr.assign(m_buf.data(), m_buf.data() + n);
                            m_needKey = false;
                            if (NeedsIdrHold()) {
                                m_holdActive = true;
                                m_holdEnd    = std::chrono::steady_clock::now() +
                                               std::chrono::milliseconds(FG_UVC_IDR_HOLD_MS);
                            }
                            PushOrResync(m_buf.data(), (ULONG)n);
                        }
                        /* 非关键帧：丢弃，等下一个关键帧 */
                    } else {
                        m_needKey = false;
                        PushOrResync(m_buf.data(), (ULONG)n);
                    }
                }
            }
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
