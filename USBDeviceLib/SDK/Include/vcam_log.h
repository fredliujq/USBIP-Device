/* vcam_log.h —— 库内日志出口（独立动态库 vcam_log-D.dll / vcam_log-R.dll）
 *
 * 库内部不直接依赖宿主的日志系统，改为向外投递：
 *   - 宿主（UsbipCompositeTest / UsbipMicTest 等）可用 VCamLogSetSink() 注册回调，
 *     把库内日志接进自己的日志体系；
 *   - 未注册时：Debug 构建送 OutputDebugStringA，Release 构建丢弃。
 *
 * 这样 frame_source / VideoDecoder / vcam_source 等库内模块可以在任意宿主中
 * 复用，不必把宿主私有的 Log.h 拖进库里。
 *
 * 为什么是独立 DLL：若用静态库，usbip_composite-D/R.dll 与 usbip-D/R.dll 各链一份
 * 就会出现【两份 sink 状态】，宿主得给两个 DLL 分别注册一次。DLL 化后
 * 整个进程只有一份状态。
 *
 * 导出宏 VCAM_LOG_API（与 VCAM_API / VCAM_COMPOSITE_API 同一套机制）：
 *   - 编译 vcamlog 本身：定义 VCAM_LOG_SHARED + VCAM_LOG_BUILD -> dllexport
 *   - 只定义 VCAM_LOG_SHARED：dllimport
 *   - 都不定义（默认，调用方通常如此）：宏为空 —— 与 DLL 化之前完全一致，
 *     调用方无需定义任何预处理宏，链接 vcam_log-D/R.lib 导入库即可。
 */
#ifndef VCAM_LOG_H
#define VCAM_LOG_H

#include <windows.h>

#if defined(_WIN32) && defined(VCAM_LOG_SHARED)
#  if defined(VCAM_LOG_BUILD)
#    define VCAM_LOG_API __declspec(dllexport)
#  else
#    define VCAM_LOG_API __declspec(dllimport)
#  endif
#else
#  define VCAM_LOG_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* 日志行回调（UTF-8，不带尾部换行）。ctx 为注册时传入的上下文。 */
typedef void (CALLBACK *VCAM_LOG_CB)(const char* msgUtf8, void* ctx);

/* 注册日志接收器；cb=NULL 表示取消注册。进程内全局，非线程敏感场景直接调用。 */
VCAM_LOG_API void VCamLogSetSink(VCAM_LOG_CB cb, void* ctx);

/* 库内日志输出（printf 风格，UTF-8）。 */
VCAM_LOG_API void VCamLogLine(const char* fmt, ...);

#ifdef __cplusplus
}
#endif
#endif /* VCAM_LOG_H */
