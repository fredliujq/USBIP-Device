// CameraManager.h - 摄像头列表管理 + 引擎操作
// 摄像头全部走 USB/IP：设备由复合库（CompositeDevice）经 UsbipServer 对外提供。
// 管理列表 + 挂载/卸载 + 服务器启停。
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

namespace vcam {

struct Cam {
    int         id = 0;
    std::string type;        // "net" / "usbip-mic"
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
    std::string status;      // idle / attached / streaming / error
    CamCodecCfg codec;       // 本摄像头独立的编码参数（-1 = 用库内默认）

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

    nlohmann::json ListJson() const;
    // 查询单个摄像头请走 FindLocked（持锁期间使用），不要返回容器元素地址。

    // 网络服务器端口（默认 3240，启动时从 Config 注入）
    // 必须走 m_mx：Attach 在持 m_mx 时读它，而 SetUsbipPort 由 IPC 线程调用，
    // 不加锁就是对同一个 int 的数据竞争。
    void SetUsbipPort(int port)
    {
        std::lock_guard<std::mutex> lock(m_mx);
        m_usbipPort = port;
    }

    // ---- 引擎操作 ----
    // err：可选的失败原因出参，命令层把它原样回给 UI。
    bool Attach(int id, std::string* err = nullptr);
    bool Detach(int id, std::string* err = nullptr);

    // 麦克风音量变更（Windows 音量滑块 / 库内改动）回调：CoreApi 注册它做 IPC 广播，
    // 把新值同步回界面滑块（否则"系统调音量，UI 滑块不动"）。
    // 【回调在设备库的控制线程上触发】—— 实现里只做广播，不要再回调本类 / 设备库。
    using MicVolumeCb = std::function<void(int id, int percent)>;
    void SetMicVolumeCb(MicVolumeCb cb)
    {
        std::lock_guard<std::mutex> lock(m_mx);
        m_micVolumeCb = std::move(cb);
    }

    // 卸载全部已挂载设备（同步，可重复调用）。
    // Shutdown 已做过就不再重复：main 显式调过之后，析构函数不会再跑一遍
    // （退出期日志模块的静态状态可能已销毁，重复执行有风险）。
    void Shutdown();

private:
    Cam* FindLocked(int id);
    // 麦克风音量被外部（Windows 音量滑块）改动：更新配置值并上报给界面
    void OnMicVolumeChanged(int id, int percent);

    // Attach 的收尾：把挂载结果写回（清正在挂载标记、登记设备、改状态）。
    // 单独成函数是因为挂载过程在锁外，成败都要回到锁内收尾。
    void FinishAttaching(int id, std::shared_ptr<ICamTransport> dev,
                         const std::string& status);
    std::vector<Cam> m_cams;
    int m_nextId = 1;
    mutable std::mutex m_mx;
    MicVolumeCb m_micVolumeCb;            // 麦克风音量变更上报（CoreApi 注册）

    // "开播 / 关播"边沿检测（用户口径日志）：主机开合流没有回调链到后端，只有
    // "是否在播"的查询，所以在 ListJson（界面周期拉列表）里做边沿判断并记一行
    // "[Cam] 开播：<设备名>"。mutable：ListJson 是 const。
    mutable std::map<int, bool> m_lastPlaying;

    // ---- 引擎状态 ----
    int m_usbipPort = 3240;

    // 已挂载设备：cam id -> ICamTransport 实现（CompositeDevice /
    // UsbipCameraDevice）。控制器只按接口操作，不感知具体类型。
    //
    // 用 shared_ptr 是为了让 ListJson 能在锁外安全地查询设备状态：
    // streaming() 要走内核 IOCTL，持着控制器锁做它，会把 UI 每秒一次的
    // listCameras 和所有挂载/卸载操作一起堵住（见 VNC-10）。
    std::map<int, std::shared_ptr<ICamTransport>> m_devices;
    // 正在挂载中的摄像头 id（挂载过程在锁外，用它防止并发重复挂载）
    std::set<int> m_attaching;
    // Shutdown() 是否已执行过（避免退出期被析构函数再跑一遍）
    bool m_shutdownDone = false;
};

} // namespace vcam
