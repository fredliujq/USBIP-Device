//
//  UsbipMicDevice.cpp
//  UsbipMic - 网络麦克风（USB/IP）后端实现
//
//  与网络摄像头的 Usbip/UsbipCameraDevice.cpp 对称：
//    start()  = addMic 注册槽位 + 注册音源/音量回调
//    stop()   = 先停音源（不再有回调引用本对象），再摘槽位
//  音源两条路（宿主 PCM 提供者优先，否则内置合成音），音量/静音在库内施加。
//

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>   // MultiByteToWideChar（UTF-8 路径 → 宽字符给 ffmpeg）

#include "UsbipMicDevice.h"

#include <atomic>
#include <cmath>
#include <cstring>
#include <string>
#include <utility>

#include "../SDK/Include/vcam_log.h"   // 库内日志出口（与摄像头库同一套）

namespace vcam {
namespace {

// UAC 序列号只需在同一服务器内唯一，用进程内自增序号。
int NextSerialNo()
{
    static std::atomic<int> n{0};
    return ++n;
}

std::wstring Utf8ToWide(const std::string& s)
{
    if (s.empty())
        return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    if (n <= 0)
        return std::wstring();
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

// 统一施加音量 / 静音（S16 交错）。与本地麦克风库同语义：
//   muted          → 整段压 0；
//   percent < 100  → 线性增益 percent/100。
// 用 memcpy 逐样本读写：起始偏移取决于提供者上一次返回的字节数，不保证 2 对齐。
void ApplyGain(uint8_t* buf, size_t bytes, int percent, bool mute)
{
    if (bytes < 2)
        return;
    if (!mute && percent >= 100)
        return;
    const int g = mute ? 0 : (percent < 0 ? 0 : percent);
    const size_t samples = bytes / 2;
    for (size_t i = 0; i < samples; i++) {
        int16_t s;
        memcpy(&s, buf + i * 2, 2);
        const int v = (s * g) / 100;
        memcpy(buf + i * 2, &v, 2);
    }
}

} // namespace

// ------------------------------------------------------------------
// 内置合成音（正弦 / 静音）
// ------------------------------------------------------------------
class UsbipMicDevice::ToneSource {
public:
    ToneSource(uint32_t rate, int channels, int hz)
        : m_rate(rate ? rate : 48000),
          m_ch(channels > 0 ? channels : 1),
          m_hz(hz)
    {
    }

    // 填充至多 bytes 字节（按采样帧取整）。hz <= 0 = 静音 → 返回 0（调用方补零）。
    size_t read(uint8_t* dst, size_t bytes)
    {
        if (m_hz <= 0)
            return 0;
        const size_t frameBytes = (size_t)m_ch * 2;
        const size_t frames = bytes / frameBytes;
        if (frames == 0)
            return 0;

        std::lock_guard<std::mutex> lk(m_mx);
        const double step = 2.0 * 3.14159265358979323846 * (double)m_hz / (double)m_rate;
        size_t off = 0;
        for (size_t i = 0; i < frames; i++) {
            const int16_t v = (int16_t)(std::sin(m_phase) * 0.25 * 32767.0);
            for (int c = 0; c < m_ch; c++) {
                memcpy(dst + off, &v, 2);
                off += 2;
            }
            m_phase += step;
            if (m_phase >= 2.0 * 3.14159265358979323846)
                m_phase -= 2.0 * 3.14159265358979323846;
        }
        return off;
    }

private:
    uint32_t m_rate;
    int      m_ch;
    int      m_hz;
    double   m_phase = 0.0;
    std::mutex m_mx;
};

// ------------------------------------------------------------------
// 生命周期
// ------------------------------------------------------------------
UsbipMicDevice::UsbipMicDevice(std::shared_ptr<UsbipMicServer> server)
    : m_server(std::move(server))
{
}

UsbipMicDevice::~UsbipMicDevice()
{
    stop();
}

bool UsbipMicDevice::start(const CamConfig& cfg)
{
    if (!m_server || m_idx >= 0)
        return false;

    UacMicDevice::Config uc;
    uc.name = cfg.name.empty() ? "VCam Net Microphone" : cfg.name;
    uc.rate = cfg.audioRate > 0 ? (uint32_t)cfg.audioRate : 48000u;
    uc.channels = cfg.audioChannels > 0 ? cfg.audioChannels : 1;
    // 初始音量：CamConfig::audioVolume（0..100，100 = 原始）
    uc.volumePercent = cfg.audioVolume;
    uc.epAttributes = m_epAttr;
    uc.serial = "VCAM-MIC-" + std::to_string(NextSerialNo());

    m_rate = (int)uc.rate;
    m_channels = uc.channels;

    const int idx = m_server->addMic(uc);
    if (idx < 0) {
        VCamLogLine("[NetMic] addMic 失败（name=%s）", cfg.name.c_str());
        return false;
    }
    m_idx = idx;

    // 内置合成音（micToneHz：>0 = 正弦频率，默认 440；0 = 静音）。
    // 宿主用 setPcmProvider 注入自己的 PCM 时，合成音不再参与。
    m_tone.reset(new ToneSource(uc.rate, uc.channels, cfg.micToneHz));

    // 注册音源拉取 + 音量回调（服务器的客户端线程会触发它们）
    m_server->setAudioPull(idx, [this](uint8_t* dst, size_t bytes) {
        return pullPcm(dst, bytes);
    });
    // 开播 / 关播通知：开播才允许推数据、才打开音频文件；关播立刻关文件。
    m_server->setStreamCallback(idx, [this](bool on) { onStreamChanged(on); });
    m_server->setDeviceVolumeCallback(idx, [this](int percent) {
        std::function<void(int)> cb;
        {
            std::lock_guard<std::mutex> lk(m_cbMx);
            cb = m_volCb;
        }
        if (cb)
            cb(percent);
    });

    VCamLogLine("[NetMic] 麦克风已注册到 USB/IP 服务器 (busid 1-%d, %luHz/%dch)",
                idx + 1, (unsigned long)uc.rate, uc.channels);
    return true;
}

void UsbipMicDevice::stop()
{
    // 顺序不可颠倒：先停音源（并撤销回调），确保之后不会再有回调引用本对象。
    if (m_server && m_idx >= 0) {
        m_server->setAudioPull(m_idx, nullptr);
        m_server->setDeviceVolumeCallback(m_idx, nullptr);
        m_server->setStreamCallback(m_idx, nullptr);
        m_server->removeMic(m_idx);
    }
    {
        std::lock_guard<std::mutex> lk(m_srcMx);
        m_file.reset();
        m_userPull = nullptr;
    }
    m_onAir.store(false);
    m_tone.reset();
    m_idx = -1;
}

void UsbipMicDevice::detachAsync()
{
    stop();   // 网络侧移除很快，不必另起线程
}

void UsbipMicDevice::setEpAttributes(uint8_t attr)
{
    if (m_idx < 0)          // 已挂载后描述符已发给主机，改不了
        m_epAttr = attr;
}

void UsbipMicDevice::detachAudioSource()
{
    if (m_server && m_idx >= 0)
        m_server->setAudioPull(m_idx, nullptr);
    // 顺带关掉已打开的文件音源（停服务时立刻释放解码器）。
    std::shared_ptr<UsbipMicSource> drop;
    {
        std::lock_guard<std::mutex> lk(m_srcMx);
        drop = std::move(m_file);
    }
}

// ------------------------------------------------------------------
// 状态查询
// ------------------------------------------------------------------
bool UsbipMicDevice::running() const
{
    return m_idx >= 0;
}

bool UsbipMicDevice::streaming() const
{
    return m_server && m_idx >= 0 && m_server->hasActiveClient(m_idx);
}

bool UsbipMicDevice::clientConnected() const
{
    return m_server && m_idx >= 0 && m_server->isAttached(m_idx);
}

int UsbipMicDevice::attachInfo() const
{
    return m_idx;
}

// ------------------------------------------------------------------
// 音量
// ------------------------------------------------------------------
bool UsbipMicDevice::setMicVolume(int percent)
{
    if (!m_server || m_idx < 0)
        return false;
    m_server->setDeviceVolumePercent(m_idx, percent);
    return true;
}

void UsbipMicDevice::setMicVolumeCallback(std::function<void(int)> cb)
{
    std::lock_guard<std::mutex> lk(m_cbMx);
    m_volCb = std::move(cb);
}

int UsbipMicDevice::volumePercent() const
{
    return m_server && m_idx >= 0 ? m_server->deviceVolumePercent(m_idx) : 100;
}

bool UsbipMicDevice::muted() const
{
    return m_server && m_idx >= 0 && m_server->deviceMuted(m_idx);
}

void UsbipMicDevice::isoStats(uint64_t* bytes, uint64_t* urbs) const
{
    if (bytes) *bytes = 0;
    if (urbs)  *urbs = 0;
    if (m_server && m_idx >= 0)
        m_server->deviceIsoStats(m_idx, bytes, urbs);
}

// ------------------------------------------------------------------
// 音源
// ------------------------------------------------------------------
void UsbipMicDevice::setPcmProvider(std::function<size_t(uint8_t*, size_t)> fn)
{
    std::lock_guard<std::mutex> lk(m_srcMx);
    m_userPull = std::move(fn);
}

bool UsbipMicDevice::setAudioFile(const std::string& utf8Path)
{
    /* 【只记录路径，不在这里打开】真正打开在开播后第一次取数（ensureFileOpen）：
     * 这样"启动 / 挂载"阶段不占着解码器，也才做得到"关播关文件"。 */
    if (!utf8Path.empty() && Utf8ToWide(utf8Path).empty())
        return false;   // 路径不是合法 UTF-8
    std::shared_ptr<UsbipMicSource> drop;
    {
        std::lock_guard<std::mutex> lk(m_srcMx);
        m_audioPath  = utf8Path;
        drop         = std::move(m_file);   // 换 / 清音源：旧文件立刻释放（锁外析构）
        m_fileFailed = false;
    }
    return true;
}

bool UsbipMicDevice::probeAudioFile(const std::string& utf8Path, int* rate, int* channels, int* bits)
{
    const std::wstring w = Utf8ToWide(utf8Path);
    if (w.empty())
        return false;
    return UsbipMicSourceProbe(w.c_str(), rate, channels, bits) != 0;
}

void UsbipMicDevice::onStreamChanged(bool on)
{
    m_onAir.store(on);
    if (on) {
        /* 开播：这里【不】打开文件 —— 打开解码器可能几十~上百毫秒，会把开流那条
         * 控制请求的回复拖住。交给开播后第一次取数（pullPcm → ensureFileOpen）。 */
        VCamLogLine("[NetMic] 开播：开始推流%s", m_audioPath.empty() ? "（合成音）" : "");
        return;
    }
    // 关播：立刻关掉音频文件（释放 ffmpeg 句柄），下次开播重新打开、从头播。
    std::shared_ptr<UsbipMicSource> drop;
    {
        std::lock_guard<std::mutex> lk(m_srcMx);
        drop         = std::move(m_file);
        m_fileFailed = false;   // 下次开播重新尝试打开
    }
    VCamLogLine("[NetMic] 关播：停推流、关闭音源文件");
}

bool UsbipMicDevice::ensureFileOpen()
{
    // 调用前提：已开播。锁内只做判断，耗时的打开放到锁外。
    {
        std::lock_guard<std::mutex> lk(m_srcMx);
        if (m_file)
            return true;
        if (m_audioPath.empty() || m_fileFailed)
            return false;
    }
    const std::wstring w = Utf8ToWide(m_audioPath);
    UsbipMicSource* raw = w.empty()
                        ? nullptr
                        : UsbipMicSourceOpen(w.c_str(), m_rate, m_channels);
    std::shared_ptr<UsbipMicSource> ns;
    if (raw) {
        ns = std::shared_ptr<UsbipMicSource>(raw, [](UsbipMicSource* p) {
            UsbipMicSourceClose(p);
        });
    }
    {
        std::lock_guard<std::mutex> lk(m_srcMx);
        if (raw) {
            m_file       = std::move(ns);
            m_fileFailed = false;
        } else {
            m_fileFailed = true;   // 不再反复尝试（回落内置合成音）
        }
    }
    if (raw)
        VCamLogLine("[NetMic] 开播：音源文件已打开（%dHz/%dch）", m_rate, m_channels);
    else
        VCamLogLine("[NetMic] 开播：音源文件打开失败，回落内置合成音");
    return raw != nullptr;
}

size_t UsbipMicDevice::pullPcm(uint8_t* dst, size_t bytes)
{
    /* 【开播才推流】未开播（含关播之后）一律返回 0。主机本来也不会在 alt0 下取
     * 数据，这层是保证"关播就停推流"不依赖主机行为。 */
    if (!m_onAir.load())
        return 0;

    // 音源优先级：宿主 PCM 提供者 > 音频文件 > 内置合成音。
    // （宿主提供者设了就只认它 —— 与本地库"提供者是唯一音源"的语义一致：
    //   返回 0 = 没数据，由服务器补静音。）
    size_t n = 0;
    std::function<size_t(uint8_t*, size_t)> user;
    std::shared_ptr<UsbipMicSource> file;
    {
        std::lock_guard<std::mutex> lk(m_srcMx);
        user = m_userPull;
        file = m_file;   // 取副本：调用期间不持锁（解码可能耗时）
    }
    if (!user && !file)
        ensureFileOpen();   // 开播后第一次取数才真正打开音频文件（lazy）
    if (!user && !file) {
        std::lock_guard<std::mutex> lk(m_srcMx);
        file = m_file;
    }
    if (user) {
        n = user(dst, bytes);
    } else if (file) {
        // 文件音源：Read 会把 dst 填满（不足补静音）并返回 1；0 = 源不可用
        if (UsbipMicSourceRead(file.get(), dst, (int)bytes) != 0)
            n = bytes;
    } else if (m_tone) {
        n = m_tone->read(dst, bytes);
    }
    if (n == 0)
        return 0;

    // 2) 音量 / 静音统一在库内施加（值 = 主机经 UAC 设置的最新值）
    const bool mute = muted();
    const int  vol  = volumePercent();
    ApplyGain(dst, n, vol, mute);
    return n;
}

} // namespace vcam
