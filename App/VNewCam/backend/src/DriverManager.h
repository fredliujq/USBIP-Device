// DriverManager.h - 驱动检测 / 测试签名 / 安装（SetupAPI + BCD API）
#pragma once

#include <functional>
#include <string>
#include <vector>

namespace vcam {

struct DriverStatus {
    std::string id;        // usbip-win2 / vcambus
    std::string name;      // 显示名
    std::string service;   // 主服务名
    std::string hwidMatch; // 硬件 ID 匹配子串（空=不检测设备）
    bool installed = false;
    bool running = false;
};

class DriverManager {
public:
    // 检测驱动状态（usbip-win2 / vcambus）
    std::vector<DriverStatus> DetectAll();
    DriverStatus Detect(const std::string& id);

    // 服务是否存在（可选返回是否 RUNNING）
    bool ServiceExists(const std::string& service, bool* running = nullptr);
    // 是否存在匹配硬件 ID 的设备（SetupDi 枚举，子串匹配）
    bool DeviceExistsByHwid(const std::string& match);

    // 测试签名：BCD API（bcd.dll），不弹 DOS 窗口
    bool IsTestSigningEnabled();
    bool SetTestSigning(bool on);
    bool RebootNow();  // 立即重启（需 SeShutdownPrivilege）

    // 安装/卸载进度回调。step 从 1 开始，total 为总步数。
    //
    // 安装流程里有两段固定等待（3s + 10s），总耗时 15 秒上下。没有进度反馈时
    // UI 只显示一句"正在安装"，看起来像卡死；有了回调就能逐阶段推进进度条。
    // 通过 IPC 的 driverProgress 事件广播给所有 UI。
    using ProgressCb = std::function<void(const char* id, int step, int total,
                                          const char* desc)>;
    void SetProgressCallback(ProgressCb cb) { m_progress = std::move(cb); }

    // 驱动安装/卸载（M2 完整实现，M1 占位）
    bool InstallDriver(const std::string& id, std::string* err);
    bool UninstallDriver(const std::string& id, std::string* err);

    // 清理 VCamBus 虚拟设备卸载后留下的幽灵设备节点（Windows 保留的"非存在
    // 设备"，设备管理器 -> 显示隐藏设备 里灰色显示）。
    //   ① USB 节点：摄像头 / 麦克风各自的功能接口 MI_00 + 复合设备父节点；
    //   ② 音频端点：SWD\MMDEVAPI\... 的采集端点 —— 就是「声音设置 → 输入」里
    //      那串同名的"麦克风 (N- XXX)"。这类节点【不带任何底层设备线索】
    //      （父设备 HTREE\ROOT、ContainerId 被清成 FFFF 哨兵、HardwareIds 固定
    //      为 MMDEVAPI\AudioEndpoints），设备移走后也认不出归属，只能按
    //      FriendlyName 里的设备名认领 —— 见 nameHints。
    //   虚拟 Hub / 虚拟控制器是总线驱动的基础设施，不碰。
    //   只删 Status != OK 的节点（正在使用的 Status=OK 一律保留）；
    //   按 子 -> 父 顺序删，否则父节点带着子节点删会失败。
    // nameHints：端点认领用的设备名（子串、大小写不敏感）。端点名字形态是
    //   "麦克风 (<设备名>)"，把调用方给设备起的名字传进来即可；内置 "VCam"
    //   覆盖库内默认名（"VCam Virtual Mic (44100Hz 2ch)" 这类）。传空 = 只清
    //   USB 节点，不动端点。
    // 返回删除个数（0 = 没有幽灵 或 全部失败；失败原因见日志）。需要管理员权限。
    int PurgeVcamGhosts(const std::vector<std::wstring>& nameHints = {});

    // 同上，但带重试等待。
    // 【为什么不能"删到 0 就走"】PnP 收尾有先后：USB 设备节点先变幽灵，音频端点
    // （SWD\MMDEVAPI）要等音频服务更新状态（明显更晚）。第一轮把 USB 节点删完后
    // 端点往往还是 OK（不算幽灵、不会被收），于是"删到 0"让它提前退出 —— 结果就
    // 是"卸载了麦克风，声音设置里还留着幽灵麦克风"。
    // 这里每轮等 500ms，至少等满 4 轮（约 2 秒）才允许判空退出，最多 8 轮。
    int PurgeVcamGhostsWithRetry(const std::vector<std::wstring>& nameHints = {});

private:
    DriverStatus MakeStatus(const std::string& id, const std::string& name,
                            const std::string& service, const std::string& hwidMatch);

    void Progress(const char* id, int step, int total, const char* desc)
    {
        if (m_progress)
            m_progress(id, step, total, desc);
    }

    ProgressCb m_progress;
};

} // namespace vcam
