/* vcam_usbip_export.h —— Usbip（网络摄像头）库的符号可见性宏
 *
 * 与 vcam_export.h（Camera 库）分开的原因：backend 同时用到两个库，而对
 * camera 用的是动态形态（定义了 VCAM_CAMERA_SHARED）。若 Usbip 复用 VCAM_API，
 * backend 侧会把 UsbipCameraDevice 也当成 dllimport，但静态链接时符号是
 * 普通符号，链接会 LNK2019。故用独立的 VCAM_USBIP_* 宏。
 *
 * 用法（库的头文件里）：
 *   class VCAM_USBIP_API UsbipCameraDevice : public ICamTransport { ... };
 *
 * 工程定义：
 *   - UsbipLib（静态库）：VCAM_USBIP_SHARED + VCAM_USBIP_BUILD -> dllexport
 *     （静态库里带 dllexport 是允许的，链接进 UsbipDll 时进入导出表）
 *   - UsbipDll（动态库）：链接该静态库，符号随之导出
 *   - 调用方用 DLL：只定义 VCAM_USBIP_SHARED -> dllimport
 *   - 调用方静态链接：两个宏都不定义 -> 空
 */
#ifndef VCAM_USBIP_EXPORT_H
#define VCAM_USBIP_EXPORT_H

/* 【不要给整个类加 VCAM_USBIP_API】
 * 一旦类带 dllexport，MSVC 就要求它的每个成员类型都有 dll 接口 —— 于是
 * std::atomic / std::thread / std::vector / std::function / std::shared_ptr
 * 这类 STL 成员会逐个报 C4251；基类未导出时还会报 C4275。
 *
 * 正确做法：类本身不导出，只在"调用方真正需要的成员函数"上加 VCAM_USBIP_API
 * （见 UsbipServer / UsbipCameraDevice）。类不带 dllexport，成员就不需要 dll
 * 接口，两类警告都不会产生，也不必用 pragma 屏蔽。
 */

#if defined(_WIN32) && defined(VCAM_USBIP_SHARED)
#  if defined(VCAM_USBIP_BUILD)
#    define VCAM_USBIP_API __declspec(dllexport)
#  else
#    define VCAM_USBIP_API __declspec(dllimport)
#  endif
#else
#  define VCAM_USBIP_API
#endif

#endif /* VCAM_USBIP_EXPORT_H */
