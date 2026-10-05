//
//  mic_device.cpp
//  VNewCamBackend - 本地【纯麦克风】设备实现（见 mic_device.h）
//
//  做的事只有三件：挑端口 → VCamMicDevAdd 挂设备 → 卸载时归还端口。
//  推流（1ms 节拍送 ISO 包）、UAC 类请求应答、测试音生成都在 MicDevice 库内
//  （库源码是 audio 库的独立副本，README 见 USBDeviceLib\SDK\Include\micdev.h）。
//
#include "mic_device.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>

#include "../../DriverManager.h"   // vcam::DriverManager（卸载后清理幽灵节点）
#include "Log.h"                   // vcam::LogLine
#include "micdev.h"                // 麦克风设备库（VCamMicDev*）
#include "vcam_device_common.h"    // Utf8ToWide / ParseGuidString / RegisterLibLogSink
#include "vcam_port_pool.h"        // 进程级端口分配器（与复合后端共用）

MicDevice::MicDevice() = default;
MicDevice::~MicDevice() { stop(); }

bool MicDevice::start(const CamConfig& cfg)
{
    if (m_running.load()) stop();

    // 卸载后是否清幽灵节点：挂载时记下来，detachAsync 的清理线程用它
    m_purgeGhosts = cfg.purgeGhosts;

    vcam::RegisterLibLogSink();        // 库内日志接到本进程（否则丢在 backend 之外）

    const std::string nm = cfg.name.empty() ? std::string("VCam Virtual Mic") : cfg.name;
    m_nameW = vcam::Utf8ToWide(nm);

    /* 端口：自己挑（挑口 + 撞口换口重试），【不】用驱动的 Port=0 自动分配 ——
     * 后者挑的是"当前最小空闲口"，而设备 REMOVE 后驱动立刻认为该口可用、PnP 还在
     * 收尾，反复挂载会命中同一个口导致设备起不来（Code10）。 */
    LONG rc = 0;
    for (int i = 0; i < 16; ++i) {
        const int p = vcam::PortNextFree();
        if (p == 0) break;                        // 本进程 16 口全占用

        VCAM_MICDEV_DESC d;
        std::memset(&d, 0, sizeof(d));
        d.Port        = (ULONG)p;
        d.Usb3        = (cfg.usbVersion == "USB3.0") ? 1UL : 0UL;
        d.SampleRate  = (ULONG)(cfg.audioRate > 0 ? cfg.audioRate : 48000);
        d.Channels    = (ULONG)(cfg.audioChannels > 0 ? cfg.audioChannels : 1);
        d.Bits        = 16;
        d.IsoMode     = (cfg.isoMode == "pull") ? VCAM_MICDEV_ISO_PULL
                                                : VCAM_MICDEV_ISO_PUSH;
        d.ToneHz      = cfg.micToneHz;            // 库内测试音；0 = 静音
        d.TonePercent = 30;
        d.Name        = m_nameW.c_str();
        if (!cfg.audioGuid.empty() &&
            vcam::ParseGuidString(cfg.audioGuid, &d.DeviceGuid)) {
            d.HasDeviceGuid = 1;                  // 固定实例 ID：重插 / 改配置认作同一台
        }
        /* 初始音量：必须在挂载【前】给 —— 主机只在设备枚举那一刻读一次音量，
         * 挂载后再下发的话系统音量面板会一直显示默认的 100%（实测）。 */
        d.HasVolumePercent = 1;
        d.VolumePercent    = cfg.audioVolume;

        ULONG real = 0;
        rc = VCamMicDevAdd(&d, &real);
        if (rc == 0 && real != 0) {
            m_port = real;
            vcam::PortMarkBusy((int)real);
            break;
        }
        if ((unsigned long)rc != 0xC0000035UL)     // 非"端口占用"：换口也没意义
            break;
    }
    if (m_port == 0) {
        char b[160];
        std::snprintf(b, sizeof(b), "挂载虚拟麦克风失败（rc=0x%08lX）", (unsigned long)rc);
        m_lastError = b;
        vcam::LogLine("[Mic] %s", m_lastError.c_str());
        return false;
    }

    if (cfg.audioVolume != 100)
        VCamMicDevSetVolume(m_port, cfg.audioVolume);

    /* 音量变更通知：Windows 音量滑块（UAC FeatureUnit SET_CUR）改的就是库内增益，
     * 后端要据此把新值广播给界面 —— 否则"系统调音量，界面滑块一动不动"。
     * 注册放在上面那次"恢复配置值"之后，免得把它也当成外部改动报上去。
     * 注意：拖动滑块一次会来上百个 SET_CUR，每个值都会回调一次 —— "高频改动只处理
     * 最后一次"的防抖放在【界面】侧（与界面自己拖滑块下发时同一套做法，见
     * MainWindow 的 QueueMicVolumeApply），库与后端不另起攒批机制。 */
    VCamMicDevSetVolumeCallback(m_port, &MicDevice::VolumeTrampoline, this);

    m_lastError.clear();
    m_running.store(true);
    vcam::LogLine("[Mic] port=%lu 虚拟麦克风已挂载 %luch/16bit %s（音源：%s，音量 %d%%），"
                  "等待主机取流",
                  m_port,
                  (unsigned long)(cfg.audioChannels > 0 ? cfg.audioChannels : 1),
                  (cfg.usbVersion == "USB3.0") ? "USB3.0" : "USB2.0",
                  (cfg.micToneHz > 0) ? "库内测试音" : "静音",
                  cfg.audioVolume);
    return true;
}

void MicDevice::stop()
{
    // 先摘掉音量回调：Remove 过程中库仍可能回调，别让它回调进正在收尾的对象
    setMicVolumeCallback(nullptr);
    RemoveSync();
    m_running.store(false);
}

void MicDevice::RemoveSync()
{
    const ULONG mp = m_port;
    m_port = 0;
    if (mp == 0) return;
    VCamMicDevRemove(mp);
    vcam::PortRelease((int)mp);
}

bool MicDevice::streaming() const
{
    if (!m_running.load() || m_port == 0) return false;
    // 主机是否在取流（SET_INTERFACE alt>=1）：直接问库自己的开/关流状态。
    return VCamMicDevIsStreaming(m_port) != 0;
}

bool MicDevice::setMicVolume(int percent)
{
    if (m_port == 0)
        return false;      // 未挂载：配置已存，重挂后生效（与复合后端同语义）
    return VCamMicDevSetVolume(m_port, percent) == 0;
}

void MicDevice::setMicVolumeCallback(std::function<void(int)> cb)
{
    std::lock_guard<std::mutex> lock(m_volMx);
    m_volCb = std::move(cb);
}

void CALLBACK MicDevice::VolumeTrampoline(ULONG /*port*/, int percent, void *ctx)
{
    if (ctx != nullptr)
        static_cast<MicDevice *>(ctx)->NotifyVolume(percent);
}

void MicDevice::NotifyVolume(int percent)
{
    // 取一份副本再调：回调期间本对象可能正在 stop()（库在 Remove 过程中仍会回调），
    // 持锁执行外部代码风险更大。回调本身很短 —— 后端只做"值没变就跳过"+ 广播；
    // "高频改动只处理最后一次"由界面侧的防抖负责（见 MainWindow.QueueMicVolumeApply）。
    std::function<void(int)> cb;
    {
        std::lock_guard<std::mutex> lock(m_volMx);
        cb = m_volCb;
    }
    if (cb)
        cb(percent);
}

bool MicDevice::setFile(const std::string& utf8Path)
{
    if (m_port == 0)
        return false;      // 未挂载：配置已存，重挂后生效
    const std::wstring wp = vcam::Utf8ToWide(utf8Path);
    // 空路径 = 改回库内合成音（库的约定），所以不做非空判断，原样传下去。
    const LONG rc = VCamMicDevSetFile(m_port, wp.c_str());
    vcam::LogLine("[Mic] port=%lu 音源改为 %s（rc=0x%08lX）",
                  m_port, utf8Path.empty() ? "库内合成音" : utf8Path.c_str(),
                  (unsigned long)rc);
    return rc == 0;
}

void MicDevice::detachAsync()
{
    /* 与复合后端同策略：设备移除放独立线程，端口位【在设备真正移除之后】才归还 ——
     * 提前归还的话，下一次挂载可能立刻复用同一个口号，而它还在 PnP 收尾期 → Code10。 */
    const ULONG port = m_port;
    m_port = 0;
    m_running.store(false);
    setMicVolumeCallback(nullptr);   // 同上：卸载过程中不再回报音量
    if (port == 0) return;

    const bool purge = m_purgeGhosts;
    // 清幽灵时认领音频端点用的名字（端点节点不带设备线索，只能按名字匹配）
    std::vector<std::wstring> hints;
    if (!m_nameW.empty())
        hints.push_back(m_nameW);
    std::thread([port, purge, hints]() {
        VCamMicDevRemove(port);
        vcam::PortRelease((int)port);
        // 配置里关掉"清幽灵"：设备已经卸了，到此为止（不碰系统里的设备节点）
        if (!purge)
            return;
        vcam::DriverManager().PurgeVcamGhostsWithRetry(hints);
    }).detach();
}
