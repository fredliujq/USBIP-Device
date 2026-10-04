// main.cpp - VNewCamBackend 后台进程入口
// 常驻进程：驱动检测 + 摄像头管理 + 命名管道 IPC。无 UI，被杀死即停止。
#include <windows.h>

#include <string>
#include <vector>

#include "CameraManager.h"
#include "Config.h"
#include "DriverManager.h"
#include "Handlers.h"
#include "IpcServer.h"
#include "Log.h"
#include "Protocol.h"
#include "vcam_log.h"

// 后端版本号：全局（外部链接），Handlers.cpp 通过 extern 引用并随 ping 返回，
// 供 UI 校验后端版本。注意不能放匿名命名空间（内部链接会导致链接失败）。
//
// 【这里是版本号的唯一定义处】UI 侧只保留一个"最低可接受版本"（MinBackendVersion）
// 做 >= 比较，不再要求完全相等：以前两边各写一份、必须相等，漏改一侧就会导致
// UI 反复杀掉正常启动的后端（最多 15 轮），最后报"启动超时"，真正原因被掩盖。
// 现在改版本号只改这里，按语义化版本递增即可。
const char* kVersion = "0.1.8";

// 库内日志（vcam_log）接到 backend 日志体系。
// 本地(Camera) 与网络(Usbip) 共用这一份 sink：网络路径以前直接用 backend 私有的
// Log.h，现在统一走 vcam_log，所以必须在任何摄像头挂载 / 服务器启动之前注册，
// 否则"只挂网络摄像头"时库内日志会全部丢掉。
void CALLBACK BackendLogSink(const char* msgUtf8, void* ctx)
{
    (void)ctx;
    if (msgUtf8 != nullptr)
        vcam::LogLine("%s", msgUtf8);
}

namespace {

vcam::Config g_config;
vcam::DriverManager g_drivers;
vcam::CameraManager g_cams;
vcam::IpcServer g_ipc;
HANDLE g_stopEvent = nullptr;

// 重启后续跑安装（如 vcambus 测试签名流程）
void RunPendingInstall()
{
    if (g_config.pendingInstall.empty())
        return;
    for (auto& d : g_config.pendingInstall) {
        vcam::LogLine("[Main] resume install driver: %s", d.c_str());
        std::string err;
        g_drivers.InstallDriver(d, &err);
        vcam::LogLine("[Main] install %s done, err=%s", d.c_str(), err.c_str());
    }
    g_config.pendingInstall.clear();
    g_config.Save();
}

BOOL WINAPI OnConsoleCtrl(DWORD type)
{
    (void)type;
    if (g_stopEvent)
        SetEvent(g_stopEvent);
    return TRUE;
}

} // namespace

int RunBackend()
{
    // 单实例
    HANDLE mutex = CreateMutexW(nullptr, TRUE, vcam::kMutexName);
    if (!mutex || GetLastError() == ERROR_ALREADY_EXISTS) {
        if (mutex)
            CloseHandle(mutex);
        return 0; // 已有实例
    }

    // 日志：整个进程生命周期持有同一个句柄（共享读 / 独占写），退出前 LogClose。
    // 必须早于第一次 LogLine，否则会走"每行 open/close"的降级路径。
    vcam::LogOpen();

    vcam::LogLine("=== VNewCamBackend v%s start ===", kVersion);

    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    SetConsoleCtrlHandler(OnConsoleCtrl, TRUE);

    // IPC shutdown 命令 -> 置 stop 事件，实际收尾在下方 WaitForSingleObject 之后
    vcam::SetShutdownHandler([] {
        vcam::LogLine("[Main] 收到 shutdown 请求，开始优雅退出");
        if (g_stopEvent)
            SetEvent(g_stopEvent);
    });

    g_config.Load();
    // 注册库内日志出口：本地与网络共用，须早于任何挂载
    VCamLogSetSink(&BackendLogSink, nullptr);
    vcam::LogLine("[Main] driverPromptRemembered=%d usbipPort=%d",
                  g_config.driverPromptRemembered, g_config.usbipPort);

    // 启动检测驱动状态
    g_drivers.DetectAll();
    vcam::LogLine("[Main] testsigning=%d",
                  g_drivers.IsTestSigningEnabled() ? 1 : 0);

    // 重启后续跑安装
    RunPendingInstall();

    // 恢复摄像头列表 + 注入网络服务器端口
    g_cams.LoadFromConfig(g_config.cameras);
    g_cams.SetUsbipPort(g_config.usbipPort);
    // 编解码参数直接传给控制器：挂载时经 CamConfig 下发到引擎
    // （网络路径的 MJPEG 质量此前写死 50，只能靠这条链路改）。
    g_cams.SetCodec(g_config.codec);
    // 等时数据传输模式（push / pull）：同上面一套链路，挂载时下发到本地引擎。
    g_cams.SetIsoMode(g_config.isoMode);
    // 卸载后是否清理幽灵节点（全局）：同 SetIsoMode，挂载时经 CamConfig 下发，
    // 后台退出 / 删除摄像头两条清理路径都看它。
    g_cams.SetPurgeGhosts(g_config.purgeGhosts);

    // 注册命令 + 启动管道
    vcam::RegisterHandlers(g_ipc, g_config, g_cams, g_drivers);
    if (!g_ipc.Start(vcam::kPipeName)) {
        vcam::LogLine("[Main] IPC start failed, exit");
        // 必须显式 Stop：否则 ~IpcServer() 在 main 返回之后才会跑到 Stop()，
        // 而那时日志模块的静态状态可能已经销毁 —— Stop() 末尾的 LogLine 会踩到
        // 已析构的 mutex（VNC-21）。这里提前置 m_stop，析构就不会再走进去。
        g_ipc.Stop();
        return 1;
    }

    // 日志实时推送到 UI（log 事件）。
    // 走 PostBroadcast（入队 + 独立线程发送），不能同步 Broadcast：LogLine 的
    // 调用方包括库内的解码 / 推流线程，同步写管道会让实时线程被慢客户端阻塞
    // 数秒，直接表现为帧率抖动 / 丢帧。
    vcam::SetLogSink([](const std::string& line) {
        g_ipc.PostBroadcast({{"evt", vcam::kEvtLog}, {"line", line}});
    });

    vcam::LogLine("[Main] backend ready, pipe=%ls", vcam::kPipeName);
    WaitForSingleObject(g_stopEvent, INFINITE);

    // ---- 优雅退出，顺序不可颠倒 ----
    // [1] 先卸载摄像头。不能交给 g_cams 的全局析构：
    //     - 析构发生在 main 返回之后，那时日志模块的函数内 static 可能已销毁，
    //       卸载过程里的 LogLine 会踩到已析构的 mutex；
    //     - 被 TerminateProcess 强杀时析构根本不执行，摄像头 PDO 会残留成
    //       幽灵节点（即 PurgeVcamGhosts 存在的意义）。
    g_cams.Shutdown();
    // [2] 给 shutdown 的应答留出落盘时间：handler 置事件后，应答由同一个客户端
    //     线程在 handler 返回之后才写入管道，此刻就 Stop() 会把它截断。
    Sleep(200);
    g_ipc.Stop();
    vcam::LogLine("=== VNewCamBackend exit ===");
    vcam::LogClose();
    return 0;
}

// WIN32 子系统入口（无控制台窗口）
int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
    return RunBackend();
}
