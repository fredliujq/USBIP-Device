// CoreApi.h - 进程内核心引擎的对外 C 接口
//
// 本程序是一个整体：UI 直接调用这里的函数，所有能力在同一进程内完成。
// 函数为扁平 C ABI（extern "C" + __declspec(dllexport)），参数与返回值均为
// UTF-8 JSON 字符串，调用方负责释放返回的字符串（CoreFreeString）。
// 事件（设备列表变化、驱动状态、日志等）通过 CoreSetEventCallback 注册的
// 回调主动推送。
#pragma once

#ifdef CORE_API_EXPORTS
#define CORE_API __declspec(dllexport)
#else
#define CORE_API __declspec(dllimport)
#endif

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// 初始化核心引擎：加载配置、检测驱动、恢复设备列表。返回 1 成功。
CORE_API int CoreInitialize();
// 关闭核心引擎：卸载所有设备、保存配置、关闭日志。
CORE_API void CoreShutdown();
// 版本号（静态字符串，无需释放）。
CORE_API const char* CoreVersion();

// 事件回调：event 为事件名（"cameras"/"driverState"/"driverProgress"/
// "micVolume"/"serverState"/"log"），payload 为 UTF-8 JSON 字符串。
// 回调可能来自设备库的工作线程，UI 侧需自行切回界面线程。
typedef void (*CoreEventCallback)(const char* event, const char* payload);
CORE_API void CoreSetEventCallback(CoreEventCallback cb);

// 释放 CoreCall / CoreInvoke 返回的字符串。
CORE_API void CoreFreeString(char* s);

// 语义化调用：method 为方法名，params 为 UTF-8 JSON 对象字符串（可为 "{}"）。
// 返回 UTF-8 JSON 字符串：成功 {"ok":true,"result":...}，失败 {"ok":false,"error":"..."}。
// 用 CoreFreeString 释放返回值。
CORE_API char* CoreInvoke(const char* method, const char* params);

// ---- 便捷探测接口（供 UI 添加文件对话框自动填充，参数是 UTF-8 路径）----
// 成功返回 {"width":..,"height":..,"fps":..,"format":"..","hasAudio":..,
//           "audioRate":..,"audioChannels":..}；失败返回 {"ok":false,"error":".."}。
CORE_API char* CoreProbeVideo(const char* pathUtf8);
CORE_API char* CoreProbeAudio(const char* pathUtf8);

#ifdef __cplusplus
}
#endif
