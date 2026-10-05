// CameraManager.h - 摄像头列表管理 + 引擎操作
// 两种摄像头：本地（vcambus 总线，复合库后端 CompositeDevice）+ 网络（USB/IP
// 服务器，UsbipServer）。管理列表 + 挂载/卸载 + 服务器启停。
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "vendor/nlohmann/json.hpp"
#include "Config.h"

// 库头文件通过 AdditionalIncludeDirectories（USBDeviceLib\SDK\Include 与
// USBDeviceLib\Usbip）引用，不再写相对路径、也不列为工程条目。
#include "ICamTransport.h"       // ICamTransport（摄像头抽象接口）
#include "UsbipCameraDevice.h"   // UsbipCameraDevice（网络 USB/IP 挂载）
#include "UsbipServer.h"         // UsbipServer（共享的 USB/IP 服务器）

namespace vcam {

struct Cam {
    int         id = 0;
    std::string type;        // "local" / "net"
    std::string name;
    int         width = 640;
    int         height = 480;
    int         fps = 30;
    std::string format;      // "yuy2" / "mjpeg"
    // 视频文件播放列表（按顺序循环播放）；空 = 彩条
    std::vector<std::string> videoPaths;
    std::string vid;
    std::string pid;
    std::string uvcVersion;
    std::string usbVersion;
    std::string driver;      // 本地挂载用驱动："auto" / "vcambus"（空 = auto）
    std::string engine;      // 本地媒体源引擎：只有"composite"（复合库）。字段保留是为了
                             // 兼容旧配置（旧值 "vcambus" 会被忽略，一律走复合后端）
    std::string status;      // idle / attached / streaming / error
    CamCodecCfg codec;       // 本摄像头独立的编码参数（-1 = 跟随全局）

    // 虚拟麦克风（UAC，可选）：启用时本地挂载会额外挂一台 CC20 音频设备。
    bool        audioEnabled  = false;
    int         audioRate     = 48000;
    int         audioChannels = 1;
    int         audioVolume   = 100;   // 0..100（100 = 原始；列表滑块可运行期热调）
    // 设备 GUID（每台设备一个，驱动当实例 ID；空 = 未提供）。见 Config.h 说明。
    std::string videoGuid;
    std::string audioGuid;
    // 纯麦克风（type == "mic"）的音源文件；空 = 新麦克风库内的合成音（440Hz 测试音）。
    std::string audioFile;
};

class CameraManager {
public:
    CameraManager();
    ~CameraManager();

    // 从配置恢复
    void LoadFromConfig(const std::vector<CameraCfg>& cfgs);
    // 生成持久化配置
    void FillConfig(std::vector<CameraCfg>& out) const;

    int  Add(const CameraCfg& cfg);          // 返回新 id；-1 失败
    bool Remove(int id);

    // 编辑已存在摄像头的参数。分辨率/格式/视频文件都是挂载时写进 UVC 描述符的，
    // 运行期改不动：已挂载的先按旧参数卸载，改完再按新参数重新挂载（尽力而为，
    // 重新挂载失败只记日志，不把整次编辑判失败）。id 不存在返回 false。
    bool Update(int id, const CameraCfg& cfg);

    // 只改视频文件播放列表（换文件 / 调顺序）。与 Update 不同：摄像头【已挂载时
    // 也允许】—— 推流库支持运行期热替换列表，从下一个文件边界生效，不用卸载重挂。
    // id 不存在返回 false。
    bool SetVideoPlaylist(int id, const std::vector<std::string>& paths);

    // 改麦克风音量（0..100，越界自动收敛）。与 SetVideoPlaylist 同语义：已挂载
    // 时也允许 —— 库内增益立即生效，不卸载重挂；未挂载只更新配置（下次挂载生效）。
    // id 不存在返回 false。
    bool SetMicVolume(int id, int volume);

    // 仍处于【已加载】状态的设备名（卸载驱动前检查用；返回空 = 全部已卸载）。
    // 口径 = 设备表里有 / 正在挂载中 / 状态 attached|streaming —— 三者都算"没卸载
    // 干净"。有设备占着驱动包时，卸载驱动必然失败，所以调用方要先拦住。
    std::vector<std::string> AttachedNames() const;

    nlohmann::json ListJson() const;
    // 注：原先有个 `const Cam* Find(int id)`，它在释放锁之后返回容器元素的地址，
    // 任何 Add/Remove/Update 都会让它悬垂（VNC-22）。当前没有调用方，已删除；
    // 需要查询单个摄像头时请走 FindLocked（持锁期间使用）或返回拷贝。

    // 网络服务器端口（默认 3240，启动时从 Config 注入）
    // 必须走 m_mx：Attach 在持 m_mx 时读它，而 SetUsbipPort 由 IPC 线程调用，
    // 不加锁就是对同一个 int 的数据竞争。
    void SetUsbipPort(int port)
    {
        std::lock_guard<std::mutex> lock(m_mx);
        m_usbipPort = port;
    }

    // 编解码参数（启动时从 Config 注入，setConfig 保存后再次注入）。
    // 挂载时经 CamConfig 传给引擎 —— 其中 mjpegQuality 对本地与网络都生效
    // （网络路径此前写死 50，配置对它不起作用）。
    void SetCodec(const CodecCfg& codec)
    {
        std::lock_guard<std::mutex> lock(m_mx);   // 同上：Attach 持锁读它
        m_codec = codec;
    }

    // 等时数据传输模式（全局，启动时从 Config 注入 + setConfig 后再次注入）。
    // 同 SetCodec：挂载时经 CamConfig 下发到本地引擎，改完对【下一次挂载】
    // 生效（模式是 ATTACH 时告知驱动的，已在跑的摄像头不受影响）。
    // 这里再兜一次校验：非法值一律回落 "push"，避免把全部本地摄像头变成不可用。
    void SetIsoMode(const std::string& mode)
    {
        std::lock_guard<std::mutex> lock(m_mx);
        m_isoMode = (mode == "pull") ? "pull" : "push";
    }

    // 卸载设备后是否清理幽灵节点（全局，启动时从 Config 注入 + setConfig 后再次注入）。
    // 同 SetIsoMode：挂载时经 CamConfig 下发到本地引擎；后台退出 / 删除摄像头 /
    // 驱动卸载这三条清理路径都看它。false = 完全不做设备删除。
    void SetPurgeGhosts(bool on)
    {
        std::lock_guard<std::mutex> lock(m_mx);
        m_purgeGhosts = on;
    }

    // ---- 引擎操作 ----
    // err：可选的失败原因出参。命令层把它原样回给 UI —— 旧版只有"挂载失败
    // （本地引擎 M3 开发中）"这类开发期文案，与实际原因（驱动未安装 /
    // 端口被占满 / 服务器起不来）无关，排查方向会被带偏。
    bool Attach(int id, std::string* err = nullptr);
    bool Detach(int id, std::string* err = nullptr);
    bool StartServer(std::string* err = nullptr);
    bool StopServer(std::string* err = nullptr);
    bool ServerRunning() const { return m_serverRunning; }

    // 日志回调（后台推送 log 事件到 UI）
    using LogSink = void(*)(const std::string& line, void* ctx);
    void SetLogSink(LogSink sink, void* ctx);

    // 麦克风音量变更（Windows 音量滑块 / 库内改动）回调：Handlers 注册它做 IPC 广播，
    // 把新值同步回界面滑块（否则"系统调音量，UI 滑块不动"）。
    // 【回调在设备库的控制线程上触发】—— 实现里只做广播，不要再回调本类 / 设备库。
    using MicVolumeCb = std::function<void(int id, int percent)>;
    void SetMicVolumeCb(MicVolumeCb cb)
    {
        std::lock_guard<std::mutex> lock(m_mx);
        m_micVolumeCb = std::move(cb);
    }

    // 停止网络服务器并卸载全部本地摄像头（同步，可重复调用）。
    // Shutdown 已做过就不再重复：main 显式调过之后，析构函数不会再跑一遍
    // （退出期日志模块的静态状态可能已销毁，重复执行有风险，见 VNC-21）。
    // 与析构函数体相同，但可在进程退出前显式调用：
    //   - 全局对象 g_cams 的析构发生在 main 返回之后，那时日志模块的函数内
    //     static 可能已销毁，卸载过程里的 LogLine 会踩到已析构的 mutex；
    //   - 被 TerminateProcess 强杀时析构根本不执行 —— 摄像头 PDO 会残留成
    //     幽灵节点（即 PurgeVcamGhosts 要清理的东西）。
    void Shutdown();

private:
    void SetStatusLocked(int id, const std::string& status);
    void EmitChangedLocked();
    Cam* FindLocked(int id);
    // 麦克风音量被外部（Windows 音量滑块）改动：更新配置值并上报给界面
    void OnMicVolumeChanged(int id, int percent);

    // 确保 USB/IP 服务器在运行（只负责启停服务器；摄像头注册由 Attach 增量进行）。
    // 失败时把原因写进 err（如端口被占用）。
    bool EnsureNetServerLocked(std::string* err = nullptr);
    // Attach 的收尾：把挂载结果写回（清正在挂载标记、登记设备、改状态）。
    // 单独成函数是因为挂载过程在锁外，成败都要回到锁内收尾。
    void FinishAttaching(int id, std::shared_ptr<ICamTransport> dev,
                         const std::string& status);
    // 停止服务器：先停掉所有网络摄像头（其帧源线程会回调服务器，必须先结束），
    // 再停服务器，避免 use-after-free。
    void StopNetLocked();

    std::vector<Cam> m_cams;
    int m_nextId = 1;
    bool m_serverRunning = false;
    mutable std::mutex m_mx;
    LogSink m_logSink = nullptr;
    void* m_logCtx = nullptr;
    MicVolumeCb m_micVolumeCb;            // 麦克风音量变更上报（Handlers 注册）

    // "开播 / 关播"边沿检测（用户口径日志）：主机开合流没有回调链到后端，只有
    // "是否在播"的查询，所以在 ListJson（界面周期拉列表）里做边沿判断并记一行
    // "[Cam] 开播：<设备名>"。mutable：ListJson 是 const。
    mutable std::map<int, bool> m_lastPlaying;

    // ---- 引擎状态 ----
    int m_usbipPort = 3240;
    CodecCfg m_codec;                     // 编解码参数（由 SetCodec 注入）
    std::string m_isoMode = "push";       // 等时传输模式（由 SetIsoMode 注入）
    bool m_purgeGhosts = true;            // 卸载后清幽灵节点（由 SetPurgeGhosts 注入）

    // 已挂载设备：cam id -> ICamTransport 实现（本地 CompositeDevice /
    // 网络 UsbipCameraDevice）。控制器只按接口操作，不感知具体类型。
    // 注：vcambus 端口分配（1..16）由 vcam_port_pool 的进程级分配器统一管。
    //
    // 用 shared_ptr 是为了让 ListJson 能在锁外安全地查询设备状态：
    // streaming() 要走内核 IOCTL，持着控制器锁做它，会把 UI 每秒一次的
    // listCameras 和所有挂载/卸载操作一起堵住（见 VNC-10）。
    std::map<int, std::shared_ptr<ICamTransport>> m_devices;
    // 正在挂载中的摄像头 id（挂载过程在锁外，用它防止并发重复挂载）
    std::set<int> m_attaching;
    // Shutdown() 是否已执行过（避免退出期被析构函数再跑一遍）
    bool m_shutdownDone = false;

    // 共享的 USB/IP 服务器（多个网络摄像头共用）。用 shared_ptr 是因为设备对象
    // 也持有它：保证服务器不会在帧源线程仍回调它时被析构。
    std::shared_ptr<UsbipServer> m_server;
};

} // namespace vcam
