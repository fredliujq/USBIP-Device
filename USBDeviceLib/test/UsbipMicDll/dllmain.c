/* dllmain.c - UsbipMicDll 入口
 *
 * 不重复编译源码：网络麦克风实现在 ..\UsbipMic（UsbipMicLib.vcxproj ->
 * usbipmic_static-D/R.lib），本工程只提供 DllMain，符号由静态库提供并经
 * /WHOLEARCHIVE 拉进导出表。与 CameraDll / UsbipDll 同构。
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
