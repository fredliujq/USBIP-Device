/* vcam_export.h —— 共用媒体类型 / 复合设备 C 接口的符号可见性宏
 *
 * VCAM_API：供 MediaCommon 的 C++ 类型（H264Encoder / H265Encoder /
 * MjpegEncoder / VideoDecoder / frame_source / colorbar 等）使用。
 *   - 静态库工程自身：同时定义 VCAM_MEDIA_SHARED 与 VCAM_MEDIA_BUILD
 *     （VCAM_API = dllexport，静态链接时退化为普通符号，宿主 DLL 整档拉入后
 *     这些 /EXPORT 会进入它的导出表）；
 *   - 调用方静态链接：两个宏都不定义（VCAM_API 为空）；
 *   - 调用方动态链接：只定义 VCAM_MEDIA_SHARED（VCAM_API = dllimport）。
 *
 * VCAM_COMPOSITE_API：复合媒体源 C 接口（composite_source.h）。媒体源代码已
 * 并入 UsbipComposite 静态库，不再有独立的 composite DLL —— 现在任何消费者
 * 都【不要】定义 VCAM_COMPOSITE_SHARED，宏恒为空，函数退化为内部普通符号。
 */
#ifndef VCAM_EXPORT_H
#define VCAM_EXPORT_H

#if defined(_WIN32) && defined(VCAM_MEDIA_SHARED)
#  if defined(VCAM_MEDIA_BUILD)
#    define VCAM_API __declspec(dllexport)
#  else
#    define VCAM_API __declspec(dllimport)
#  endif
#else
#  define VCAM_API
#endif

#if defined(_WIN32) && defined(VCAM_COMPOSITE_SHARED)
#  if defined(VCAM_COMPOSITE_BUILD)
#    define VCAM_COMPOSITE_API __declspec(dllexport)
#  else
#    define VCAM_COMPOSITE_API __declspec(dllimport)
#  endif
#else
#  define VCAM_COMPOSITE_API
#endif

#endif /* VCAM_EXPORT_H */
