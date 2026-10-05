// Protocol.h - IPC 消息常量与管道名定义
// 命名管道 \\.\pipe\VNewCamBackend，JSON 行协议：
//   请求:  {"cmd":"...","id":1,"params":{...}}
//   应答:  {"id":1,"ok":true,"result":{...}}  或  {"id":1,"ok":false,"error":"..."}
//   事件:  {"evt":"...", ...}   （无 id，后台主动推送）
#pragma once

namespace vcam {

inline const wchar_t* kPipeName = L"\\\\.\\pipe\\VNewCamBackend";
inline const wchar_t* kMutexName = L"VNewCamBackend_Mutex";

// 命令（UI -> 后台）
inline const char* kCmdPing                     = "ping";
inline const char* kCmdQueryDrivers             = "queryDrivers";
inline const char* kCmdListCameras              = "listCameras";
inline const char* kCmdAddCamera                = "addCamera";
inline const char* kCmdUpdateCamera             = "updateCamera";
// 只改某个摄像头的视频文件播放列表（换文件 / 调顺序）。与 updateCamera 分开是因为
// 它【允许在摄像头已挂载时调用】：推流库支持运行期热替换列表，不用卸载重挂。
inline const char* kCmdSetCameraPlaylist        = "setCameraPlaylist";
// 手动调节某摄像头虚拟麦克风的音量（0..100）。与 setCameraPlaylist 同语义：
// 摄像头【已挂载时也允许】—— 库内增益立即生效，不用卸载重挂；同时持久化。
inline const char* kCmdSetMicVolume             = "setMicVolume";
inline const char* kCmdRemoveCamera             = "removeCamera";
inline const char* kCmdAttachCamera             = "attachCamera";
inline const char* kCmdDetachCamera             = "detachCamera";
inline const char* kCmdStartServer              = "startServer";
inline const char* kCmdStopServer               = "stopServer";
inline const char* kCmdInstallDriver            = "installDriver";
inline const char* kCmdUninstallDriver          = "uninstallDriver";
inline const char* kCmdCheckTestSigning         = "checkTestSigning";
inline const char* kCmdEnableTestSigningAndReboot = "enableTestSigningAndReboot";
inline const char* kCmdGetConfig                = "getConfig";
inline const char* kCmdSetConfig                = "setConfig";
inline const char* kCmdProbeVideo               = "probeVideo";
// 探测音频文件（wav/mp3/aac/flac…）：返回 {rate, channels, bits}，供"添加麦克风"
// 选完文件自动回填采样率 / 声道。走新麦克风库的只读探测（只读容器/流信息，不建解码器）。
inline const char* kCmdProbeAudio               = "probeAudio";
// 请求后台优雅退出。之前 UI 停止后台是直接 TerminateProcess，全局析构不执行，
// 已挂载的摄像头来不及从 vcambus 卸载，PDO 残留成幽灵节点。改为先发本命令，
// 让后台自己走完卸载流程；UI 侧超时未退出才回落强杀。
inline const char* kCmdShutdown                 = "shutdown";

// 事件（后台 -> UI）
inline const char* kEvtLog            = "log";
inline const char* kEvtCameras        = "cameras";
inline const char* kEvtServerState    = "serverState";
inline const char* kEvtDriverState    = "driverState";
// 驱动安装/卸载进度：{"evt":"driverProgress","id":"vcambus","step":3,"total":6,"desc":"安装总线设备"}
// 安装流程含 3s + 10s 固定等待，总耗时约 15 秒，需要逐阶段反馈，否则 UI 像卡死。

inline const char* kEvtDriverProgress = "driverProgress";

// 麦克风音量被"系统音量滑块"改动：{"evt":"micVolume","id":3,"volume":42}
// 库内增益此时已经生效，这条只是把新值同步给界面（界面音量滑块跟着走）。
// 界面自己改音量时不会发 —— 后端发现"值没变"会直接跳过。
inline const char* kEvtMicVolume       = "micVolume";

// 驱动 id（网络摄像头 = usbip-win2；本地摄像头 = vcambus）
inline const char* kDrvAuto      = "auto";       // 本地挂载驱动："auto" = 自动（目前唯一 vcambus）
inline const char* kDrvUsbipWin  = "usbip-win2"; // 网络摄像头（USB/IP 远端客户端）
inline const char* kDrvVcamBus   = "vcambus";

} // namespace vcam
