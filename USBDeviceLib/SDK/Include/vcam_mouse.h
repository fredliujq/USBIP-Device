/* vcam_mouse.h —— VCamBus 用户态 HID 虚拟鼠标库接口
 *
 * 交付形态（Debug 输出名带 -D，Release 输出名带 -R）：
 *   静态库  SDK\Lib\mouse_static-D.lib / mouse_static-R.lib —— 链接进宿主程序，无运行时依赖
 *   动态库  SDK\Lib\mouse-D.dll + mouse-D.lib(导入库) / mouse-R.dll + mouse-R.lib
 *   两种形态函数名/签名完全一致。
 *
 * 导出方式：符号由静态库里的 __declspec(dllexport)（VCAM_MOUSE_API）进入 DLL
 *   导出表，MouseDll 用 /WHOLEARCHIVE 拉入，不再使用 .def。
 *   —— 原来用 .def 时，文件名（mouse-R.dll）与 .def 里的 LIBRARY mouse
 *      不一致会触发 LNK4070；改用 dllexport 后该警告消失。
 *   只有 Mouse 静态库工程定义 VCAM_MOUSE_SHARED + VCAM_MOUSE_BUILD，
 *   其余工程（MouseDll、调用方）都不定义，此时宏为空 —— 调用方无需定义
 *   任何预处理宏，与改动前的要求完全一致。
 *
 * 接口约定：
 *   - 全部 C 接口（extern "C"），线程安全（内部临界区）
 *   - 返回值 = NTSTATUS：0 成功
 *   - 支持同一进程内添加多只鼠标（每只占一个 port）
 *   - 需要 VCamBus 驱动已安装（\\.\VCamBus，管理员权限）
 *   - Add 后 HID 输入子系统就绪约需 2.5 秒；本库在首次 Move/Wheel/Click
 *     时自动补足该等待，调用方无需自行延时
 */
#ifndef VCAM_MOUSE_H
#define VCAM_MOUSE_H

#include <windows.h>
#include "vcam_export.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 按键 bitmask（Down/Up 用） */
#define VCAM_MOUSE_BTN_LEFT     0x01
#define VCAM_MOUSE_BTN_RIGHT    0x02
#define VCAM_MOUSE_BTN_MIDDLE   0x04

/* ---- Add 参数 ---- */
typedef struct _VCAM_MOUSE_DESC {
    int            Port;    /* 1..16；0=由驱动自动分配 */
    int            Usb3;    /* 0=USB2.0 Hub（默认，鼠标足够）；1=USB3.0 Hub */
    const wchar_t* Mfg;     /* 厂商字符串，NULL="VCamProject" */
    const wchar_t* Name;    /* 产品字符串，NULL="VMouse Virtual USB HID" */
} VCAM_MOUSE_DESC, *PVCAM_MOUSE_DESC;

/* 增加鼠标（ATTACH + 启动 HID 事件应答线程）。
 * 成功返回 0，实际端口写入 *outPort（可传 NULL）。 */
VCAM_MOUSE_API LONG VCamMouseAdd(const VCAM_MOUSE_DESC *desc, ULONG *outPort);

/* 删除鼠标：Port=0 表示移除本进程添加的全部 */
VCAM_MOUSE_API LONG VCamMouseRemove(ULONG port);

/* 相对移动 (dx, dy) 像素。内部按 ≤5px/步 + 14ms 间隔平滑推送
 * （大步进会被 Windows 指针加速放大，且肉眼不可见）。 */
VCAM_MOUSE_API LONG VCamMouseMove(ULONG port, int dx, int dy);

/* 滚轮：notches 为格数，正=向上/负=向下 */
VCAM_MOUSE_API LONG VCamMouseWheel(ULONG port, int notches);

/* 按键按下/松开：Buttons 为 VCAM_MOUSE_BTN_* 位组合 */
VCAM_MOUSE_API LONG VCamMouseButtonDown(ULONG port, int buttons);
VCAM_MOUSE_API LONG VCamMouseButtonUp(ULONG port, int buttons);

/* 单键点击（按下 120ms + 松开 80ms），Count 次；Button 取单键位 */
VCAM_MOUSE_API LONG VCamMouseClick(ULONG port, int button, int count);

#ifdef __cplusplus
}
#endif
#endif /* VCAM_MOUSE_H */
