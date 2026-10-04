/* CompositeUvcSink.cpp —— 推流模块实现
 * 照搬 FilterGraph\Filters\Renderers\UvcSink\UvcSink.cpp（只去掉插件外壳），
 * 取帧由 m_fn 回调改为 m_src->FillVideo。详见 CompositeUvcSink.h 的说明。 */
#include "CompositeUvcSink.h"
#include "CompositeSource.h"

#include <cstring>

void CCompositeSink::OnHostState(int iState)
{ hostOpen.store(iState == VCAM_CAM_STATE_OPENED, std::memory_order_relaxed); }

void CALLBACK CCompositeSink::CamStateThunk(unsigned long port, VCAM_CAMERA_STATE state, void *ctx)
{
    (void)port;
    CCompositeSink *s = reinterpret_cast<CCompositeSink *>(ctx);
    if (s != nullptr) s->OnHostState((int)state);
}

void CCompositeSink::SetBitmapInfo(const FgVideoHeader &h)
{
    if (h.iWidth > 0)  m_w = h.iWidth;
    if (h.iHeight > 0) m_h = h.iHeight;
    if (h.iFps > 0)    m_fps = h.iFps;
    m_eFormat = h.eFormat;
}

bool CCompositeSink::IsCompressed() const
{ return m_eFormat == FgVF_H264 || m_eFormat == FgVF_H265; }

/* 接入窗口（重复推首个关键帧）：H.264 与 H.265 都需要。
 * 播放器/相机应用打开设备后要在任意时刻接入都能拿到 IDR/IRAP，否则要等到
 * 源片的下一个 GOP 才出图；实测 H.265 只推一次时，Media Foundation 消费端
 * 会错过首帧，报 "PPS id out of range" + 丢参考帧。 */
bool CCompositeSink::NeedsIdrHold() const
{ return m_eFormat == FgVF_H264 || m_eFormat == FgVF_H265; }

void CCompositeSink::ResetWindow()
{
    m_needKey    = true;
    m_holdActive = false;
    m_firstIdr.clear();
}

int CCompositeSink::MapFormat(int e)
{
    switch (e) {
    case FgVF_YUY2:  return 0;   /* 描述符 YUY2 */
    case FgVF_MJPEG: return 1;
    case FgVF_H264:  return 2;
    case FgVF_H265:  return 5;
    default:         return 1;
    }
}

/* 单/双格式 → 摄像头库 VCAM_CAMERA_DESC.Format。编码与 vcam_camera.c 的 switch 一一对应：
 *   0=YUY2 1=MJPEG 2=H264 3=MJPEG+H264 4=NV12 5=H265 6=H264+MJPEG 7=H265+MJPEG
 * 三种双格式组合都声明成"压缩腿 + MJPEG 腿"：能解压缩格式的主机取压缩腿，
 * 解不了的取 MJPEG 腿（哪些应用支持哪种未做穷举，本库不作断言）。
 * 不支持的组合（如 YUY2+MJPEG）落回单格式 e1。 */
int CCompositeSink::MapFormatDual(int e1, int e2)
{
    if (e2 >= 0) {
        if (e1 == FgVF_H264  && e2 == FgVF_MJPEG) return 6;
        if (e1 == FgVF_H265  && e2 == FgVF_MJPEG) return 7;
        if (e1 == FgVF_MJPEG && e2 == FgVF_H264)  return 3;
    }
    return MapFormat(e1);
}

/* 主机当前 COMMIT 选中的那一路（库内域）。双格式槽位才有意义；设备层的
 * VCamCameraGetStreamCfg 已按 250ms 节流刷新，这里再加一层同长度缓存，
 * 免得每帧都去拿锁。返回 -1 = 未知，调用方保持原格式（不会推错编码）。 */
int CCompositeSink::HostSelectedFmt()
{
    if (m_port == 0) return -1;
    const ULONGLONG now = GetTickCount64();
    if (m_hostFmtTick != 0 && now - m_hostFmtTick < 250ULL) return m_hostFmt;
    m_hostFmtTick = now;

    VCAM_STREAM_CFG cfg;
    memset(&cfg, 0, sizeof(cfg));
    if (VCamCameraGetStreamCfg(m_port, &cfg) != 0 || cfg.NumFormats < 2) {
        m_hostFmt = -1;
        return -1;
    }
    switch (cfg.Format) {
    case VCAM_FMT_YUY2:  m_hostFmt = FgVF_YUY2;  break;
    case VCAM_FMT_MJPEG: m_hostFmt = FgVF_MJPEG; break;
    case VCAM_FMT_H264:  m_hostFmt = FgVF_H264;  break;
    case VCAM_FMT_H265:  m_hostFmt = FgVF_H265;  break;
    default:             m_hostFmt = -1;         break;   /* NV12 等本库不出 */
    }
    return m_hostFmt;
}

/* 推一帧（含背压重试）。对齐旧架构 vcam_source.cpp 的 PushFrame：
 * 驱动 PendingBuffer 满时返回 ERROR_BUSY(170)，sleep 1ms 重试；到点放弃 ——
 * 主机关流后 pending 无人消费会一直 BUSY，不给上限的话本线程永远回不到
 * 状态检查点（表现为停不了推流、摄像头卸不掉）。 */
bool CCompositeSink::PushWithBackpressure(const uint8_t *p, unsigned long n)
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

/* 推一帧；没推成功（背压放弃 / 尺寸超限）就等于这一帧根本没到主机。
 * 压缩流少一帧，参考链就断了 —— 若继续照常推后面的 P/B 帧，主机解码器会一直
 * 解不出图（4K@60 开麦后丢帧 → 长时间黑屏，缺的就是这一步）。
 * 因此失败后必须重新回到"等下一个关键帧"，从 IRAP 重新起链。
 * 未压缩格式每帧独立显示，不需要。 */
void CCompositeSink::PushOrResync(const uint8_t *p, unsigned long n)
{
    if (PushWithBackpressure(p, n)) return;
    if (IsCompressed()) m_needKey = true;
}

int CCompositeSink::Attach(const COMP_CAM_DESC *d, int *outPort)
{
    if (m_port != 0) return -1;

    VCAM_CAMERA_DESC cd;
    memset(&cd, 0, sizeof(cd));
    cd.Port   = (d != nullptr && d->Port > 0) ? (ULONG)d->Port : 0;
    cd.Width  = (ULONG)m_w;
    cd.Height = (ULONG)m_h;
    cd.Fps    = (ULONG)m_fps;
    cd.Format = MapFormatDual(m_eFormat, m_eFormat2);   /* 单格式 / 双格式（见该函数说明） */
    cd.StateCallback = CamStateThunk;
    cd.CbCtx = this;
    cd.UvcVersion = 150;                    /* 0 = 默认 1.5，与加该字段前一致 */
    if (d != nullptr) {
        if (d->Name != nullptr && d->Name[0] != L'\0') cd.Name = d->Name;
        if (d->Width  > 0) { cd.Width  = (ULONG)d->Width;  m_w = d->Width;  }
        if (d->Height > 0) { cd.Height = (ULONG)d->Height; m_h = d->Height; }
        if (d->Fps    > 0) { cd.Fps    = (ULONG)d->Fps;    m_fps = d->Fps;  }
        if (d->Usb3) cd.Usb3 = 1;
        if (d->UvcVersion > 0) cd.UvcVersion = d->UvcVersion;
        if (d->HasDeviceGuid) {
            memcpy(&cd.DeviceGuid, d->DeviceGuidBytes, sizeof(cd.DeviceGuid));
            cd.HasDeviceGuid = 1;
        }
    }

    LONG r = VCamCameraAdd(&cd, &m_port);
    if (r != 0) { m_port = 0; return (int)r; }

    /* 帧缓冲：压缩帧上界 W*H，原始 YUY2 为 W*H*2 —— 取大者 */
    const size_t sz1 = (size_t)m_w * (size_t)m_h * 2;
    const size_t sz2 = (size_t)m_w * (size_t)m_h;
    m_buf.resize(sz1 > sz2 ? sz1 : sz2);
    hostOpen.store(false, std::memory_order_relaxed);
    m_lastHostOpen = false;
    ResetWindow();
    if (outPort != nullptr) *outPort = (int)m_port;
    return 0;
}

void CCompositeSink::Detach()
{
    Stop();
    if (m_port != 0) { VCamCameraRemove(m_port); m_port = 0; }
    hostOpen.store(false, std::memory_order_relaxed);
}

int CCompositeSink::Start()
{
    if (m_port == 0) return -1;
    if (thread.joinable()) return 0;
    running.store(true);
    thread = std::thread(&CCompositeSink::Loop, this);
    return 0;
}

void CCompositeSink::Stop()
{
    running.store(false);
    if (thread.joinable()) thread.join();
}

/* = CUvcSink::Loop（原样，仅把 m_fn 回调取帧换成 m_src->FillVideo）
 *
 * 【注意】UvcSink 里 m_fn 回调返回的是字节数；本库 FillVideo 返回的是成功标志
 * (1/0)，字节数写在 len 里 —— 照搬时把返回值当长度会每帧只推 1 字节（主机侧
 * mjpeg 解码器报 "No JPEG data found in image"）。故用 len 作长度、ok 作是否
 * 取到帧。 */
void CCompositeSink::Loop()
{
    const auto period = std::chrono::microseconds(1000000LL / (m_fps > 0 ? m_fps : 1));
    auto next = std::chrono::steady_clock::now();
    while (running.load(std::memory_order_relaxed)) {
        /* 【播放跟随摄像头】按主机开/关流的【边沿】启停源 —— 打开摄像头才开文件、
         * 起解码；关掉就关文件、停解码。放在推流线程（而不是状态回调线程）里做：
         * Start/StopPlay 要 join 解码线程，在驱动的事件回调里等会把事件处理卡住。
         *
         * 源侧 StopPlay 不会死等：解码线程在环满时用 PushWait(cvSpace, quit) 等空位，
         * quit 置位即退出；此刻推流线程也已不再取帧（hostOpen=false 分支）。 */
        const bool open = hostOpen.load(std::memory_order_relaxed);
        if (open != m_lastHostOpen) {
            m_lastHostOpen = open;
            if (m_src != nullptr) {
                if (open) m_src->StartPlay(nullptr);   /* 打开文件 + 起解码线程 */
                else      m_src->StopPlay();           /* 关文件 + 停解码线程 */
            }
            ResetWindow();
        }

        if (!open) {
            /* 主机关流：接入窗口复位 —— 下次开流重新走"首帧必须关键帧 + hold" */
            ResetWindow();
        } else if (m_src != nullptr) {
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
                hdr.iWidth = m_w; hdr.iHeight = m_h;
                hdr.iFps = m_fps; hdr.eFormat = m_eFormat;
                const int ok = m_src->FillVideo(m_buf.data(), len, hdr);
                if (ok > 0 && len > 0) {
                    /* ① 压缩直通：开流后必须先拿到关键帧，之前的非关键帧一律丢弃。
                     *    播放器可能在任意时刻接入，落在 GOP 中间拿到 P 帧是解不出图的。
                     *    未压缩（YUY2）每帧都可独立显示，不需要这一步。 */
                    if (m_needKey && IsCompressed()) {
                        if ((hdr.iFlags & FG_FRAME_FLAG_KEY) != 0) {
                            m_firstIdr.assign(m_buf.data(), m_buf.data() + len);
                            m_needKey = false;
                            if (NeedsIdrHold()) {
                                m_holdActive = true;
                                m_holdEnd    = std::chrono::steady_clock::now() +
                                               std::chrono::milliseconds(FG_UVC_IDR_HOLD_MS);
                            }
                            PushOrResync(m_buf.data(), (ULONG)len);
                        }
                        /* 非关键帧：丢弃，等下一个关键帧 */
                    } else {
                        m_needKey = false;
                        PushOrResync(m_buf.data(), (ULONG)len);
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
