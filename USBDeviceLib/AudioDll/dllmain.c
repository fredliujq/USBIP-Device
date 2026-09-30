/* dllmain.c —— audio-D.dll / audio-R.dll 的空壳入口
 * 与 CameraDll 同构：本工程不编译任何源码，只把 audio_static-*.lib
 * 以 /WHOLEARCHIVE 整体打进 DLL，导出表由库源码里的 VCAM_AUDIO_API
 * （dllexport）提供，故不需要 .def 文件。 */
#include <windows.h>

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID reserved)
{
    (void)hModule; (void)reserved;
    switch (reason) {
    case DLL_PROCESS_ATTACH:
    case DLL_THREAD_ATTACH:
    case DLL_THREAD_DETACH:
    case DLL_PROCESS_DETACH:
        break;
    }
    return TRUE;
}
