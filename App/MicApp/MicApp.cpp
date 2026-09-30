/* MicApp.exe —— 虚拟麦克风（UAC1）测试程序
 *
 * 定位与 CameraApp 完全一致：只做"挂载 → 观察 → 卸载"，不进后台、不改配置，
 * 用来验证 USBDeviceLib\Audio 这条链路。形态也一致：
 *   - 带命令行参数    → CLI 模式（AttachConsole 拿父控制台输出）
 *   - 不带参数        → 图形界面（参数控件 + 日志框）
 * 挂载需要驱动可用；CameraApp 要求管理员，这里保持一致（实测不提权也能挂）。
 *
 * CLI：
 *   MicApp.exe -stay                    一直挂载，Ctrl+C 退出
 *   MicApp.exe -run N                   挂 N 秒后自动卸载（默认 10）
 *   MicApp.exe -port N                  端口（0 = 自动）
 *   MicApp.exe -usb2 | -usb3            总线版本（默认 USB2.0）
 *   MicApp.exe -rate 48000 -ch 1 -bits 16
 *   MicApp.exe -file "D:\test.mp3"      音频文件作音源（循环播放）
 *   MicApp.exe -hz 440 -vol 30          库内合成音（不给 -file 时生效）
 *   MicApp.exe -pull                    PULL 模式（默认 PUSH）
 *   MicApp.exe -name "我的麦克风"
 *   MicApp.exe -?                       帮助
 *
 * 【已知限制】立体声（2 声道）在本链路下拿不到格式，默认与推荐均为单声道，
 * 详见 USBDeviceLib\Audio\vam_audio.c 里的实测说明。
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>   /* CommandLineToArgvW */
#include <stdio.h>
#include <stdlib.h>    /* _wtoi */
#include <stdarg.h>

#include "vcam_audio.h"
#include "vcam_log.h"

#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "user32.lib")

/* ============================ 公共：日志 ============================ */

static HWND      g_hLog  = NULL;      /* 非 NULL = GUI 模式，日志进窗口 */
static HINSTANCE g_inst  = NULL;
static volatile LONG g_cliQuit = 0;

/* UTF-8 → 宽字符（库内日志是 UTF-8，窗口里要用 WCHAR） */
static void Utf8ToWideBuf(const char *u8, WCHAR *out, int outChars)
{
    if (u8 == NULL || out == NULL || outChars <= 0) return;
    MultiByteToWideChar(CP_UTF8, 0, u8, -1, out, outChars);
    out[outChars - 1] = L'\0';
}

/* 控制台输出：控制台代码页通常是 936(GBK)，先把 UTF-8 转过去再写 */
static void PrintU8(const char *u8)
{
    WCHAR w[2048];
    char  a[4096];
    int   wlen, alen;
    if (u8 == NULL) return;
    wlen = MultiByteToWideChar(CP_UTF8, 0, u8, -1, w, 2048);
    if (wlen <= 0) { fputs(u8, stdout); return; }
    alen = WideCharToMultiByte(GetConsoleOutputCP(), 0, w, -1, a, (int)sizeof(a), NULL, NULL);
    if (alen <= 0) { fputs(u8, stdout); return; }
    fputs(a, stdout);
}

static void PrintfU8(const char *fmt, ...)
{
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    PrintU8(buf);
}

/* 时间戳前缀 [hh:mm:ss] */
static void StampPrefix(WCHAR *out, int chars)
{
    SYSTEMTIME st;
    GetLocalTime(&st);
    _snwprintf_s(out, chars, _TRUNCATE, L"[%02d:%02d:%02d] ", st.wHour, st.wMinute, st.wSecond);
}

/* GUI：往日志框追加一行 */
static void GuiLogLine(const WCHAR *text)
{
    WCHAR line[2048], stamp[32];
    int   len;
    if (g_hLog == NULL) return;
    StampPrefix(stamp, 32);
    _snwprintf_s(line, 2048, _TRUNCATE, L"%s%s\r\n", stamp, text);
    len = GetWindowTextLengthW(g_hLog);
    SendMessageW(g_hLog, EM_SETSEL, (WPARAM)len, (LPARAM)len);
    SendMessageW(g_hLog, EM_REPLACESEL, 0, (LPARAM)line);
}

/* 库日志回调：GUI 进窗口，CLI 进控制台 */
static void CALLBACK OnLibLog(const char *msgUtf8, void *ctx)
{
    WCHAR w[2048];
    (void)ctx;
    if (msgUtf8 == NULL) return;
    if (g_hLog != NULL) {
        Utf8ToWideBuf(msgUtf8, w, 2048);
        GuiLogLine(w);
    } else {
        PrintU8(msgUtf8);
        fputc('\n', stdout);
        fflush(stdout);
    }
}

/* ============================ CLI ============================ */

static void Usage(void)
{
    PrintfU8("MicApp —— 虚拟麦克风(UAC1) 测试程序\n"
             "  不带参数运行 = 打开图形界面\n"
             "  -port N    端口（0=自动，默认 0）\n"
             "  -usb2/-usb3 总线版本（默认 -usb2）\n"
             "  -rate N    采样率（默认 48000）\n"
             "  -ch N      声道数（默认 1，立体声暂不可用）\n"
             "  -bits N    位深（默认 16）\n"
             "  -hz N      正弦频率，0=静音（默认 440）\n"
             "  -vol N     音量百分比 0..100（默认 30）\n"
             "  -file S    音源音频文件（wav/mp3/aac/flac…），循环播放\n"
             "  -pull      PULL 模式（默认 PUSH）\n"
             "  -name S    设备名\n"
             "  -run N     N 秒后自动卸载（默认 10）\n"
             "  -stay      一直挂载，Ctrl+C 退出\n"
             "  -?         帮助\n");
}

static BOOL WINAPI OnCtrl(DWORD type)
{
    (void)type;
    InterlockedExchange(&g_cliQuit, 1);
    return TRUE;
}

static int CliMain(int argc, wchar_t **argv)
{
    VCAM_MIC_DESC d;
    ULONG port = 0;
    int usb3 = 0, pull = 0, stay = 0, runSec = 10;
    int hz = 440, vol = 30;
    ULONG rate = 48000, ch = 1, bits = 16;
    const wchar_t *name = NULL, *file = NULL;
    int i;

    for (i = 1; i < argc; i++) {
        if (!_wcsicmp(argv[i], L"-port") && i + 1 < argc) { port = (ULONG)_wtoi(argv[++i]); continue; }
        if (!_wcsicmp(argv[i], L"-usb2")) { usb3 = 0; continue; }
        if (!_wcsicmp(argv[i], L"-usb3")) { usb3 = 1; continue; }
        if (!_wcsicmp(argv[i], L"-rate") && i + 1 < argc) { rate = (ULONG)_wtoi(argv[++i]); continue; }
        if (!_wcsicmp(argv[i], L"-ch")   && i + 1 < argc) { ch   = (ULONG)_wtoi(argv[++i]); continue; }
        if (!_wcsicmp(argv[i], L"-bits") && i + 1 < argc) { bits = (ULONG)_wtoi(argv[++i]); continue; }
        if (!_wcsicmp(argv[i], L"-hz")   && i + 1 < argc) { hz   = _wtoi(argv[++i]); continue; }
        if (!_wcsicmp(argv[i], L"-vol")  && i + 1 < argc) { vol  = _wtoi(argv[++i]); continue; }
        if (!_wcsicmp(argv[i], L"-name") && i + 1 < argc) { name = argv[++i]; continue; }
        if (!_wcsicmp(argv[i], L"-file") && i + 1 < argc) { file = argv[++i]; continue; }
        if (!_wcsicmp(argv[i], L"-run")  && i + 1 < argc) { runSec = _wtoi(argv[++i]); continue; }
        if (!_wcsicmp(argv[i], L"-pull")) { pull = 1; continue; }
        if (!_wcsicmp(argv[i], L"-stay")) { stay = 1; continue; }
        if (!_wcsicmp(argv[i], L"-?") || !_wcsicmp(argv[i], L"-help")) { Usage(); return 0; }
    }
    if (runSec < 0) runSec = 0;

    memset(&d, 0, sizeof(d));
    d.Port = port; d.Usb3 = usb3 ? 1 : 0;
    d.SampleRate = rate; d.Channels = ch; d.Bits = bits;
    d.IsoMode = pull ? VCAM_MIC_ISO_PULL : VCAM_MIC_ISO_PUSH;
    d.ToneHz = hz; d.TonePercent = vol; d.Name = name;

    LONG r = VCamMicAdd(&d, &port);
    if (r != 0) {
        PrintfU8("挂载失败：0x%08lX（0xC0000035=端口被占用，0xC0000001=驱动不可用）\n",
                 (unsigned long)r);
        return 1;
    }
    PrintfU8("已挂载：port=%lu %luHz/%luch/%lubit %lu B/ms %s\n",
             port, rate, ch, bits, VCamMicBytesPerMs(port), usb3 ? "USB3.0" : "USB2.0");

    if (file != NULL && file[0] != L'\0') {
        LONG rf = VCamMicSetFile(port, file);
        if (rf != 0) PrintfU8("警告：音源文件打不开（0x%08lX），仍用合成音。\n", (unsigned long)rf);
        else         PrintfU8("音源：文件 %ls（循环播放）\n", file);
    }
    PrintfU8("Ctrl+C 或等待自动卸载。\n");

    SetConsoleCtrlHandler(OnCtrl, TRUE);
    if (stay) {
        while (InterlockedCompareExchange(&g_cliQuit, 0, 0) == 0) Sleep(250);
    } else {
        int t;
        for (t = 0; t < runSec * 4 && InterlockedCompareExchange(&g_cliQuit, 0, 0) == 0; t++) {
            Sleep(250);
            if ((t % 4) == 0) PrintfU8("  [t=%d s] 主机开流 = %ld\n", t / 4, (long)VCamMicIsStreaming(port));
        }
    }
    PrintfU8("卸载 port=%lu ...\n", port);
    VCamMicRemove(port);
    PrintfU8("完成。\n");
    return 0;
}

/* GUI 模式下也用得上：把控制台挂到父进程（Windows 子系统默认没有控制台） */
static void CliAttachConsole(void)
{
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        freopen("CONOUT$", "w", stdout);
        freopen("CONOUT$", "w", stderr);
        freopen("CONIN$",  "r", stdin);
    }
}

/* ============================ GUI ============================ */

#define IDC_PORT_EDIT     1001
#define IDC_USB2_RADIO    1002
#define IDC_USB3_RADIO    1003
#define IDC_RATE_EDIT     1004
#define IDC_CH_EDIT       1005
#define IDC_BITS_EDIT     1006
#define IDC_NAME_EDIT     1007
#define IDC_FILE_EDIT     1008
#define IDC_BROWSE_BTN    1009
#define IDC_HZ_EDIT       1010
#define IDC_VOL_EDIT      1011
#define IDC_PULL_CHECK    1012
#define IDC_ADD_BTN       1013
#define IDC_REMOVE_BTN    1014
#define IDC_REMOVEALL_BTN 1015
#define IDC_LOG_EDIT      1016

static HWND MkCtl(HWND parent, const wchar_t *cls, const wchar_t *text,
                  DWORD style, int x, int y, int w, int h, int id)
{
    return CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style,
                           x, y, w, h, parent, (HMENU)(INT_PTR)id, g_inst, NULL);
}

static int GetInt(HWND hwnd, int id, int def)
{
    wchar_t buf[64];
    buf[0] = L'\0';
    GetDlgItemTextW(hwnd, id, buf, 64);
    if (buf[0] == L'\0') return def;
    return _wtoi(buf);
}

static void OnBrowse(HWND hwnd)
{
    wchar_t path[MAX_PATH] = { 0 };
    OPENFILENAMEW of;
    memset(&of, 0, sizeof(of));
    of.lStructSize = sizeof(of);
    of.hwndOwner   = hwnd;
    of.lpstrFile   = path;
    of.nMaxFile    = MAX_PATH;
    of.lpstrFilter = L"音频文件\0*.wav;*.mp3;*.aac;*.flac;*.m4a;*.ogg\0所有文件\0*.*\0";
    of.nFilterIndex = 1;
    of.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
    if (GetOpenFileNameW(&of)) SetDlgItemTextW(hwnd, IDC_FILE_EDIT, path);
}

static void OnAdd(HWND hwnd)
{
    VCAM_MIC_DESC d;
    ULONG port = 0;
    wchar_t name[128] = { 0 }, file[MAX_PATH] = { 0 };
    LONG r;

    memset(&d, 0, sizeof(d));
    d.Port        = (ULONG)GetInt(hwnd, IDC_PORT_EDIT, 0);
    d.Usb3        = (IsDlgButtonChecked(hwnd, IDC_USB3_RADIO) == BST_CHECKED) ? 1 : 0;
    d.SampleRate  = (ULONG)GetInt(hwnd, IDC_RATE_EDIT, 48000);
    d.Channels    = (ULONG)GetInt(hwnd, IDC_CH_EDIT, 1);
    d.Bits        = (ULONG)GetInt(hwnd, IDC_BITS_EDIT, 16);
    d.IsoMode     = (IsDlgButtonChecked(hwnd, IDC_PULL_CHECK) == BST_CHECKED)
                        ? VCAM_MIC_ISO_PULL : VCAM_MIC_ISO_PUSH;
    d.ToneHz      = GetInt(hwnd, IDC_HZ_EDIT, 440);
    d.TonePercent = GetInt(hwnd, IDC_VOL_EDIT, 30);

    GetDlgItemTextW(hwnd, IDC_NAME_EDIT, name, 128);
    GetDlgItemTextW(hwnd, IDC_FILE_EDIT, file, MAX_PATH);
    d.Name = (name[0] != L'\0') ? name : NULL;

    r = VCamMicAdd(&d, &port);
    if (r != 0) {
        wchar_t msg[160];
        _snwprintf_s(msg, 160, _TRUNCATE, L"挂载失败：0x%08lX", (unsigned long)r);
        GuiLogLine(msg);
        MessageBoxW(hwnd, msg, L"MicApp", MB_ICONERROR | MB_OK);
        return;
    }
    if (file[0] != L'\0') {
        LONG rf = VCamMicSetFile(port, file);
        if (rf != 0) GuiLogLine(L"警告：音源文件打不开，仍用合成音");
        else         GuiLogLine(L"音源：文件（循环播放）");
    }
    {
        wchar_t msg[160];
        _snwprintf_s(msg, 160, _TRUNCATE, L"已挂载 port=%lu，等待应用打开", port);
        GuiLogLine(msg);
    }
}

static void OnRemove(HWND hwnd)
{
    ULONG port = (ULONG)GetInt(hwnd, IDC_PORT_EDIT, 0);
    wchar_t msg[128];
    VCamMicRemove(port);
    _snwprintf_s(msg, 128, _TRUNCATE, L"已卸载 port=%lu", port);
    GuiLogLine(msg);
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE:
        MkCtl(hwnd, L"STATIC", L"端口(0=自动)", 0, 20, 22, 90, 18, -1);
        MkCtl(hwnd, L"EDIT",   L"0", WS_BORDER, 110, 18, 60, 21, IDC_PORT_EDIT);
        MkCtl(hwnd, L"BUTTON", L"USB 2.0", BS_AUTORADIOBUTTON | WS_GROUP, 190, 20, 80, 20, IDC_USB2_RADIO);
        MkCtl(hwnd, L"BUTTON", L"USB 3.0", BS_AUTORADIOBUTTON, 275, 20, 80, 20, IDC_USB3_RADIO);
        CheckRadioButton(hwnd, IDC_USB2_RADIO, IDC_USB3_RADIO, IDC_USB2_RADIO);

        MkCtl(hwnd, L"STATIC", L"采样率(Hz)", 0, 20, 52, 80, 18, -1);
        MkCtl(hwnd, L"EDIT",   L"48000", WS_BORDER, 100, 48, 70, 21, IDC_RATE_EDIT);
        MkCtl(hwnd, L"STATIC", L"声道", 0, 185, 52, 40, 18, -1);
        MkCtl(hwnd, L"EDIT",   L"1", WS_BORDER, 225, 48, 40, 21, IDC_CH_EDIT);
        MkCtl(hwnd, L"STATIC", L"位深", 0, 280, 52, 40, 18, -1);
        MkCtl(hwnd, L"EDIT",   L"16", WS_BORDER, 320, 48, 40, 21, IDC_BITS_EDIT);

        MkCtl(hwnd, L"STATIC", L"设备名(空=默认)", 0, 20, 82, 120, 18, -1);
        MkCtl(hwnd, L"EDIT",   L"", WS_BORDER, 140, 78, 260, 21, IDC_NAME_EDIT);

        MkCtl(hwnd, L"STATIC", L"音源文件(空=合成音)", 0, 20, 112, 130, 18, -1);
        MkCtl(hwnd, L"EDIT",   L"", WS_BORDER, 155, 108, 215, 21, IDC_FILE_EDIT);
        MkCtl(hwnd, L"BUTTON", L"浏览…", BS_PUSHBUTTON, 380, 106, 60, 24, IDC_BROWSE_BTN);

        MkCtl(hwnd, L"STATIC", L"正弦Hz", 0, 20, 142, 60, 18, -1);
        MkCtl(hwnd, L"EDIT",   L"440", WS_BORDER, 80, 138, 60, 21, IDC_HZ_EDIT);
        MkCtl(hwnd, L"STATIC", L"音量%", 0, 155, 142, 50, 18, -1);
        MkCtl(hwnd, L"EDIT",   L"30", WS_BORDER, 205, 138, 45, 21, IDC_VOL_EDIT);
        MkCtl(hwnd, L"BUTTON", L"PULL 模式", BS_AUTOCHECKBOX, 270, 140, 110, 20, IDC_PULL_CHECK);

        MkCtl(hwnd, L"BUTTON", L"添加麦克风", BS_PUSHBUTTON, 20, 175, 110, 28, IDC_ADD_BTN);
        MkCtl(hwnd, L"BUTTON", L"卸载",       BS_PUSHBUTTON, 140, 175, 90, 28, IDC_REMOVE_BTN);
        MkCtl(hwnd, L"BUTTON", L"全部卸载",   BS_PUSHBUTTON, 240, 175, 100, 28, IDC_REMOVEALL_BTN);

        g_hLog = MkCtl(hwnd, L"EDIT", L"",
                       WS_BORDER | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL,
                       10, 215, 484, 190, IDC_LOG_EDIT);
        GuiLogLine(L"就绪：填参数后点“添加麦克风”；日志会显示在这里。");
        return 0;

    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDC_BROWSE_BTN:     OnBrowse(hwnd); return 0;
        case IDC_ADD_BTN:        OnAdd(hwnd);    return 0;
        case IDC_REMOVE_BTN:     OnRemove(hwnd); return 0;
        case IDC_REMOVEALL_BTN:  VCamMicRemove(0); GuiLogLine(L"已全部卸载"); return 0;
        }
        return 0;

    case WM_DESTROY:
        g_hLog = NULL;
        VCamMicRemove(0);          /* 清掉本进程挂载的所有麦克风 */
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static int GuiMain(HINSTANCE inst, int nShow)
{
    WNDCLASSW wc;
    HWND      hwnd;
    RECT      rc = { 0, 0, 504, 430 };
    MSG       msg;

    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = inst;
    wc.hCursor       = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"VCamMicAppWnd";
    if (!RegisterClassW(&wc)) return 1;

    AdjustWindowRect(&rc, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE);
    hwnd = CreateWindowW(L"VCamMicAppWnd", L"VCamBus 虚拟麦克风",
                         WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                         CW_USEDEFAULT, CW_USEDEFAULT,
                         rc.right - rc.left, rc.bottom - rc.top,
                         NULL, NULL, inst, NULL);
    if (hwnd == NULL) return 1;
    ShowWindow(hwnd, nShow);
    UpdateWindow(hwnd);

    while (GetMessageW(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return (int)msg.wParam;
}

/* ============================ 入口 ============================ */

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmdLine, int nShow)
{
    int argc = 0, rc;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    (void)prev; (void)cmdLine;

    g_inst = inst;
    VCamLogSetSink(&OnLibLog, NULL);

    if (argv != NULL && argc > 1) {
        CliAttachConsole();
        rc = CliMain(argc, argv);
    } else {
        rc = GuiMain(inst, nShow);
    }
    if (argv != NULL) LocalFree(argv);
    return rc;
}
