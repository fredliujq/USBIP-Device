/* dllmain.c - UsbipDll 入口
 *
 * 不重复编译源码：网络摄像头实现在 ..\Usbip（UsbipLib.vcxproj ->
 * usbip_static-D/R.lib），本工程只提供 DllMain，符号由静态库提供并经
 * /WHOLEARCHIVE 拉进导出表。与 CameraDll 同构。
 */
#include <windows.h>

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved)
{
    (void)hModule;
    (void)lpReserved;
    switch (ul_reason_for_call) {
    case DLL_PROCESS_ATTACH:
    case DLL_THREAD_ATTACH:
    case DLL_THREAD_DETACH:
    case DLL_PROCESS_DETACH:
        break;
    }
    return TRUE;
}
