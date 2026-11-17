/* dllmain.c —— USB/IP 复合设备动态库入口
 *
 * 与 UsbipMicDll 同套路：动态库 = 静态库 + 导出表，不重复编译源码。
 * 源码唯一权威副本在 ..\UsbipComposite（含复用的 UvcDevice / UacDevice），
 * 符号由 usbip_composite_static-D/R.lib 提供，导出由那里的 USBIP_COMP_API
 * （__declspec(dllexport)）自动进入导出表。 */
#include <windows.h>

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
    (void)module;
    (void)reserved;
    switch (reason) {
    case DLL_PROCESS_ATTACH:
    case DLL_THREAD_ATTACH:
    case DLL_THREAD_DETACH:
    case DLL_PROCESS_DETACH:
        break;
    }
    return TRUE;
}
