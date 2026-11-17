// DriverManager.h - 驱动检测 / 测试签名 / 安装（SetupAPI + BCD API）
#pragma once

#include <functional>
#include <string>
#include <vector>

namespace vcam {

struct DriverStatus {
    std::string id;        // usbip-win2
    std::string name;      // 显示名
    std::string service;   // 主服务名
    std::string hwidMatch; // 硬件 ID 匹配子串（空=不检测设备）
    bool installed = false;
    bool running = false;
};

class DriverManager {
public:
    // 检测驱动状态（usbip-win2）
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
