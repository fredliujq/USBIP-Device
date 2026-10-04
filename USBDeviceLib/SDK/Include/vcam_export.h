/* vcam_export.h —— Camera 库的符号可见性宏
 *
 * 库同时提供两种交付形态，函数/类型对调用方完全一致：
 *   - 静态库  camera_static-D.lib / camera_static-R.lib
 *   - 动态库  camera-D.dll / camera-R.dll（导入库同名 .lib）
 *
 * 用法（库的源文件里）：
 *   class VCAM_API H264Encoder { ... };      // C++ 类型
 *   （C 函数由 CameraDll\camera.def 显式导出，不需要 VCAM_API）
 *
 * 调用方：
 *   - 用静态库：两个宏都不要定义（VCAM_API 为空）。
 *   - 用动态库：只定义 VCAM_CAMERA_SHARED（VCAM_API = dllimport）。
 *
 * 库工程自身：同时定义 VCAM_CAMERA_SHARED 与 VCAM_CAMERA_BUILD
 *             （VCAM_API = dllexport）。
 * 静态库里带 dllexport 是允许的：静态链接时它退化为普通符号；
 * 由 CameraDll 链接该静态库时，这些符号会进入 DLL 的导出表。
 */
#ifndef VCAM_EXPORT_H
#define VCAM_EXPORT_H

#if defined(_WIN32) && defined(VCAM_CAMERA_SHARED)
#  if defined(VCAM_CAMERA_BUILD)
#    define VCAM_API __declspec(dllexport)
#  else
#    define VCAM_API __declspec(dllimport)
#  endif
#else
#  define VCAM_API
#endif

/* Mouse 库（mouse_static-D/R.lib、mouse-D/R.dll）—— 与 Camera 同一套机制。
 * 只有 Mouse 静态库工程同时定义 VCAM_MOUSE_SHARED 与 VCAM_MOUSE_BUILD
 * （此时为 dllexport）；MouseDll 与调用方都不定义，宏为空 —— 因此对调用方
 * 的要求与改用本宏之前（.def 导出）完全一样，无需定义任何预处理宏。 */
#if defined(_WIN32) && defined(VCAM_MOUSE_SHARED)
#  if defined(VCAM_MOUSE_BUILD)
#    define VCAM_MOUSE_API __declspec(dllexport)
#  else
#    define VCAM_MOUSE_API __declspec(dllimport)
#  endif
#else
#  define VCAM_MOUSE_API
#endif

/* Audio 库（audio_static-D/R.lib、audio-D/R.dll）—— 与 Camera/Mouse 同一套机制。
 * Audio 静态库工程同时定义 VCAM_AUDIO_SHARED 与 VCAM_AUDIO_BUILD（dllexport）；
 * AudioDll 链接该静态库时这些符号进入 DLL 导出表；调用方只定义
 * VCAM_AUDIO_SHARED 则为 dllimport，都不定义则为空（静态链接）。 */
#if defined(_WIN32) && defined(VCAM_AUDIO_SHARED)
#  if defined(VCAM_AUDIO_BUILD)
#    define VCAM_AUDIO_API __declspec(dllexport)
#  else
#    define VCAM_AUDIO_API __declspec(dllimport)
#  endif
#else
#  define VCAM_AUDIO_API
#endif

/* Composite 库（composite_static-D/R.lib、composite-D/R.dll）—— 与 Camera/Mouse/
 * Audio 同一套机制。静态库工程同时定义 VCAM_COMPOSITE_SHARED 与
 * VCAM_COMPOSITE_BUILD（dllexport）；CompositeDll 链接该静态库时这些符号进入
 * DLL 导出表；调用方只定义 VCAM_COMPOSITE_SHARED 则为 dllimport，都不定义则为
 * 空（静态链接）。 */
#if defined(_WIN32) && defined(VCAM_COMPOSITE_SHARED)
#  if defined(VCAM_COMPOSITE_BUILD)
#    define VCAM_COMPOSITE_API __declspec(dllexport)
#  else
#    define VCAM_COMPOSITE_API __declspec(dllimport)
#  endif
#else
#  define VCAM_COMPOSITE_API
#endif

/* MicDevice 库（micdev_static-D/R.lib、micdev-D/R.dll）—— 麦克风设备库，是 Audio
 * 库的独立副本（API 前缀 VCamMicDev*）。与 Audio 同一套机制：MicDevice 静态库
 * 工程同时定义 VCAM_MICDEV_SHARED 与 VCAM_MICDEV_BUILD（dllexport）；MicDeviceDll
 * 链接该静态库时这些符号进入 DLL 导出表；调用方只定义 VCAM_MICDEV_SHARED 则为
 * dllimport，都不定义则为空（静态链接）。 */
#if defined(_WIN32) && defined(VCAM_MICDEV_SHARED)
#  if defined(VCAM_MICDEV_BUILD)
#    define VCAM_MICDEV_API __declspec(dllexport)
#  else
#    define VCAM_MICDEV_API __declspec(dllimport)
#  endif
#else
#  define VCAM_MICDEV_API
#endif

#endif /* VCAM_EXPORT_H */
