/* TestHost.cpp —— 测试宿主（仿旧 Test 对话框的逻辑，控制台版）
 * 用法：TestHost <video-file> [uvc=h264|mjpeg] [seconds=30]
 *       [w=1920] [h=1080] [fps=30] [rate=44100] [ch=2] [volume=100]
 * 流程 = 旧 Test 程序：Initialize → GetAllPluginInfo → SetSource →
 *        AddEffect → Start → (运行) → Stop。 */
#include "vcam_fg.h"
#include <cstdio>
#include <string>
#include <conio.h>

static std::wstring ToW(const char *a)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, a, -1, nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, a, -1, w.data(), n);
    return w;
}

static std::wstring Arg(const std::wstring &all, const wchar_t *key, const wchar_t *def)
{
    std::wstring k = key; k += L"=";
    auto pos = all.find(k);
    if (pos == std::wstring::npos) return def;
    auto end = all.find(L',', pos);
    return all.substr(pos + k.size(), (end == std::wstring::npos ? all.size() : end) - pos - k.size());
}

int wmain(int argc, wchar_t **argv)
{
    if (argc < 2) {
        wprintf(L"usage: TestHost <file> [uvc=h264|mjpeg] [seconds=30] [w=1920] [h=1080] "
                L"[fps=30] [rate=44100] [ch=2] [volume=100]\n");
        return 1;
    }
    std::wstring all;
    for (int i = 2; i < argc; ++i) { all += argv[i]; all += L','; }
    std::wstring file = argv[1];
    std::wstring uvc  = Arg(all, L"uvc",  L"h264");
    int seconds = _wtoi(Arg(all, L"seconds", L"30").c_str());
    int w   = _wtoi(Arg(all, L"w",   L"1920").c_str());
    int h   = _wtoi(Arg(all, L"h",   L"1080").c_str());
    int fps = _wtoi(Arg(all, L"fps", L"30").c_str());
    int rate = _wtoi(Arg(all, L"rate", L"44100").c_str());
    int ch   = _wtoi(Arg(all, L"ch",   L"2").c_str());
    int vol  = _wtoi(Arg(all, L"volume", L"100").c_str());

    /* 动态加载框架（与旧 Test 加载 MainFunction.dll 同款）。
     * DLL 名随配置切换（Debug → fg-D.dll，Release → fg-R.dll）：分目录后各目录
     * 只有自己那一套，写死会导致 Release 加载失败。 */
#ifdef _DEBUG
    const wchar_t *const fgDll = L"fg-D.dll";
#else
    const wchar_t *const fgDll = L"fg-R.dll";
#endif
    HMODULE hFg = LoadLibraryW(fgDll);
    if (hFg == nullptr) { wprintf(L"[host] load %ls FAILED\n", fgDll); return 1; }
    typedef void* (*CREATE_FN)();
    CREATE_FN create = (CREATE_FN)GetProcAddress(hFg, "FgCreateMain");
    if (create == nullptr) { wprintf(L"[host] no FgCreateMain\n"); return 1; }
    IFgMain *pMain = (IFgMain *)create();

    int n = pMain->Initialize();
    wprintf(L"[host] plugins loaded = %d\n", n);

    int eFmt = (uvc == L"h264") ? FgVF_H264 : FgVF_MJPEG;
    pMain->SetVideoDevice(w, h, fps, eFmt, L"FG测试摄像头");
    pMain->SetAudioDevice(rate, ch, 16, vol, L"FG测试麦克风");

    /* 找视频文件源（Fg_Complex）并设为源 */
    GUID srcGuid {};
    int  found = 0;
    for (int i = 0; i < pMain->GetPluginCount(); ++i) {
        CFgPluginInfo info;
        if (!pMain->GetPluginInfo(i, info)) continue;
        if (info.m_eMainType & Fg_Complex) { srcGuid = info.m_PluginID; found = 1; break; }
    }
    if (!found || pMain->SetSource(srcGuid, file.c_str()) != 1) {
        wprintf(L"[host] SetSource FAILED\n"); return 1;
    }
    wprintf(L"[host] source = video file source\n");

    /* MJPEG 摄像头：挂编码效果插件 */
    if (eFmt == FgVF_MJPEG) {
        for (int i = 0; i < pMain->GetPluginCount(); ++i) {
            CFgPluginInfo info;
            if (!pMain->GetPluginInfo(i, info)) continue;
            if (info.m_eMainType & Fg_VE) {
                pMain->AddEffect(info.m_PluginID);
                wprintf(L"[host] effect added: %s\n", info.m_strName);
                break;
            }
        }
    }

    if (pMain->Start() != 1) { wprintf(L"[host] start FAILED\n"); return 1; }
    wprintf(L"[host] running %d s (camera fmt=%s)...\n", seconds, uvc.c_str());
    for (int t = 0; t < seconds && !_kbhit(); ++t) Sleep(1000);

    pMain->Stop();
    delete pMain;
    FreeLibrary(hFg);
    wprintf(L"[host] done\n");
    return 0;
}