/* MouseApp.c —— VCamBus 虚拟鼠标 GUI + CLI 程序（链接 mouse_static.lib）
 *
 * 运行形态（Win GUI 子系统，manifest 请求管理员）：
 *   双击运行                          → GUI 窗口：添加/移除 + 动作测试 + 日志
 *   MouseApp.exe -move 100,-50        → CLI 模式（沿用原 VMouse.exe 参数集）
 *
 * CLI 参数（与原 VMouse.exe 兼容）：
 *   -port N  -usb2  -usb3  -hubtype 1|2  -name "xxx"
 *   -move dx,dy   -click L|R|M [-n N]
 *   -run N   -stay   -remove N
 */
#include <windows.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include "vcam_mouse.h"

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")

/* ---------------- CLI 模式 ---------------- */

static volatile LONG g_cliQuit = 0;
static BOOL WINAPI CliCtrlHandler(DWORD t) { (void)t; InterlockedExchange(&g_cliQuit, 1); return TRUE; }

/* GUI 子系统拿父控制台输出（从管理员 cmd 启动时 AttachConsole 成功） */
static BOOL CliAttachConsole(void)
{
    if (!AttachConsole(ATTACH_PARENT_PROCESS)) return FALSE;
    freopen("CONOUT$", "w", stdout);
    freopen("CONOUT$", "w", stderr);
    return TRUE;
}

static void CliUsage(void)
{
    printf(
"MouseApp.exe - VCamBus virtual mouse (GUI + CLI)\n"
"  (no args)            GUI mode\n"
"  -port N              Port 1..16 (default 1)\n"
"  -usb2                USB2.0 High-Speed hub (default)\n"
"  -usb3                USB3.0 SuperSpeed hub\n"
"  -name \"xxx\"          Product string\n"
"  -move dx,dy          Relative move (e.g. -move 100,-50)\n"
"  -click L|R|M [-n N]  Click button N times (default 1)\n"
"  -run N               Run N seconds then auto-detach (default: 2 with\n"
"                       -move/-click, otherwise 10)\n"
"  -stay                Stay resident; Ctrl+C to detach\n"
"  -remove N            Detach mice added by this process (0=all)\n");
}

/* 解析 "-move dx,dy"；返回 0 成功 */
static int ParseMoveArg(const wchar_t *s, int *dx, int *dy)
{
    const wchar_t *comma = wcschr(s, L',');
    if (comma == NULL || comma == s || comma[1] == L'\0') return -1;
    *dx = _wtoi(s);
    *dy = _wtoi(comma + 1);
    return 0;
}

static int CliMain(int argc, wchar_t **argv)
{
    int portArg = 1, usb3 = 0, stay = 0, runSec = -1, removeOnly = -1;
    int moveDx = 0, moveDy = 0, hasMove = 0;
    int clickBtn = 0, clickCount = 1, hasClick = 0;
    const wchar_t *nameArg = NULL;
    ULONG realPort = 0;
    LONG r;

    for (int i = 1; i < argc; i++) {
        const wchar_t *a = argv[i];
        if (_wcsicmp(a, L"-?") == 0 || _wcsicmp(a, L"-help") == 0) { CliUsage(); return 0; }
        if (_wcsicmp(a, L"-stay") == 0)      { stay = 1; continue; }
        if (_wcsicmp(a, L"-usb2") == 0)      { usb3 = 0; continue; }
        if (_wcsicmp(a, L"-usb3") == 0)      { usb3 = 1; continue; }
        if (_wcsicmp(a, L"-hubtype") == 0 && i + 1 < argc) { usb3 = (_wtoi(argv[++i]) == 2); continue; }
        if (_wcsicmp(a, L"-remove") == 0) {
            if (i + 1 < argc) removeOnly = _wtoi(argv[++i]);
            if (removeOnly < 0) removeOnly = 0;
            continue;
        }
        if (_wcsicmp(a, L"-port") == 0 && i + 1 < argc) {
            portArg = _wtoi(argv[++i]);
            if (portArg <= 0 || portArg > 16) portArg = 1;
            continue;
        }
        if (_wcsicmp(a, L"-move") == 0 && i + 1 < argc) {
            if (ParseMoveArg(argv[++i], &moveDx, &moveDy) != 0) {
                fprintf(stderr, "Bad -move syntax (want '-move dx,dy')\n");
                return 2;
            }
            hasMove = 1;
            continue;
        }
        if ((_wcsicmp(a, L"-click") == 0 || _wcsicmp(a, L"-c") == 0) && i + 1 < argc) {
            const wchar_t *b = argv[++i];
            if (_wcsicmp(b, L"L") == 0)      clickBtn = VCAM_MOUSE_BTN_LEFT;
            else if (_wcsicmp(b, L"R") == 0) clickBtn = VCAM_MOUSE_BTN_RIGHT;
            else if (_wcsicmp(b, L"M") == 0) clickBtn = VCAM_MOUSE_BTN_MIDDLE;
            else { fprintf(stderr, "Bad -click button: %ls (want L|R|M)\n", b); return 2; }
            if (i + 2 < argc && _wcsicmp(argv[i + 1], L"-n") == 0) {
                int n = _wtoi(argv[i + 2]);
                if (n > 0 && n <= 100) { clickCount = n; i += 2; }
            }
            hasClick = 1;
            continue;
        }
        if (_wcsicmp(a, L"-name") == 0 && i + 1 < argc) { nameArg = argv[++i]; continue; }
        if (_wcsicmp(a, L"-run") == 0 && i + 1 < argc) {
            runSec = _wtoi(argv[++i]);
            if (runSec < 1) runSec = 1;
            if (runSec > 3600 * 24) runSec = 3600 * 24;
            continue;
        }
        fprintf(stderr, "Unknown argument: %ls\n", a);
    }

    /* 仅移除模式 */
    if (removeOnly >= 0) {
        r = VCamMouseRemove((ULONG)removeOnly);
        printf("[OK] removed mice (port=%d) added by this process, r=0x%08lX\n", removeOnly, (ULONG)r);
        return 0;
    }

    VCAM_MOUSE_DESC d;
    memset(&d, 0, sizeof(d));
    d.Port = portArg;
    d.Usb3 = usb3;
    d.Name = nameArg;

    printf("MouseApp CLI: bus=%s port=%d\n", usb3 ? "USB3.0 SS" : "USB2.0 HS", portArg);
    r = VCamMouseAdd(&d, &realPort);
    if (r != 0) {
        printf("[ERR] VCamMouseAdd failed: 0x%08lX%s\n", (ULONG)r,
               r == 0xC0000035 ? " (port occupied, try another port)" : "");
        return 3;
    }
    printf("[OK] mouse attached port=%lu (HID enumerates in ~2.5s)\n", realPort);

    if (runSec < 0) runSec = (hasMove || hasClick) ? 2 : 10;

    /* 动作执行 */
    if (hasMove) {
        r = VCamMouseMove(realPort, moveDx, moveDy);
        printf("[OK] move (%d,%d), r=0x%08lX\n", moveDx, moveDy, (ULONG)r);
    }
    if (hasClick) {
        r = VCamMouseClick(realPort, clickBtn, clickCount);
        printf("[OK] click %c x %d, r=0x%08lX\n",
               clickBtn == VCAM_MOUSE_BTN_LEFT ? 'L' :
               clickBtn == VCAM_MOUSE_BTN_RIGHT ? 'R' : 'M', clickCount, (ULONG)r);
    }

    SetConsoleCtrlHandler(CliCtrlHandler, TRUE);
    if (stay) {
        printf("Stay mode. Ctrl+C to detach.\n");
        while (!InterlockedCompareExchange(&g_cliQuit, 0, 0)) Sleep(250);
    } else {
        for (int acc = 0; acc < runSec * 1000; acc += 200) {
            if (InterlockedCompareExchange(&g_cliQuit, 0, 0)) break;
            Sleep(200);
        }
    }
    printf("Detaching...\n");
    r = VCamMouseRemove(realPort);
    printf("[OK] removed, r=0x%08lX. Done.\n", (ULONG)r);
    return 0;
}

/* ---------------- GUI 模式 ---------------- */

#define IDC_PORT_EDIT      1001
#define IDC_USB2_RADIO     1002
#define IDC_USB3_RADIO     1003
#define IDC_NAME_EDIT      1004
#define IDC_ADD_BTN        1005
#define IDC_REMOVE_BTN     1006
#define IDC_REMOVEALL_BTN  1007
#define IDC_DX_EDIT        1008
#define IDC_DY_EDIT        1009
#define IDC_MOVE_BTN       1010
#define IDC_LCLICK_BTN     1011
#define IDC_RCLICK_BTN     1012
#define IDC_MCLICK_BTN     1013
#define IDC_WHEELUP_BTN    1014
#define IDC_WHEELDN_BTN    1015
#define IDC_LOG_EDIT       1016

static HWND g_hLog;
static ULONG g_curPort = 0;   /* 最近一次 Add 成功的端口，动作测试用 */

static void LogLine(const wchar_t *fmt, ...)
{
    wchar_t buf[1024], line[1100];
    int len;
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);

    if (g_hLog == NULL) return;
    len = GetWindowTextLengthW(g_hLog);
    SendMessageW(g_hLog, EM_SETSEL, len, len);
    _snwprintf_s(line, _countof(line), _TRUNCATE,
                 L"[%02lu:%02lu:%02lu] %ls\r\n",
                 (GetTickCount() / 3600000) % 24, (GetTickCount() / 60000) % 60,
                 (GetTickCount() / 1000) % 60, buf);
    SendMessageW(g_hLog, EM_REPLACESEL, FALSE, (LPARAM)line);
}

static HWND MkCtl(HWND hParent, const wchar_t *cls, const wchar_t *text,
                  DWORD style, int x, int y, int w, int h, int id)
{
    return CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style,
                           x, y, w, h, hParent, (HMENU)(INT_PTR)id, NULL, NULL);
}

static BOOL CALLBACK ApplyFontToChildren(HWND h, LPARAM lp)
{
    SendMessageW(h, WM_SETFONT, (WPARAM)lp, TRUE);
    return TRUE;
}

static ULONG CurPort(HWND hwnd)
{
    wchar_t tmp[16];
    GetDlgItemTextW(hwnd, IDC_PORT_EDIT, tmp, 16);
    return (ULONG)_wtoi(tmp);
}

static void OnAdd(HWND hwnd)
{
    VCAM_MOUSE_DESC d;
    wchar_t name[128], ps[16];
    memset(&d, 0, sizeof(d));

    wchar_t tmp[64];
    GetDlgItemTextW(hwnd, IDC_PORT_EDIT, tmp, 64);
    d.Port = _wtoi(tmp);
    d.Usb3 = (IsDlgButtonChecked(hwnd, IDC_USB3_RADIO) == BST_CHECKED);
    GetDlgItemTextW(hwnd, IDC_NAME_EDIT, name, 128);
    d.Name = name[0] ? name : NULL;

    ULONG realPort = 0;
    LONG r = VCamMouseAdd(&d, &realPort);
    if (r == 0) {
        g_curPort = realPort;
        LogLine(L"鼠标已添加: port=%lu (%s)", realPort, d.Usb3 ? L"USB3.0" : L"USB2.0");
        LogLine(L"HID 将在约 2.5 秒内就绪，可用动作测试验证");
        _snwprintf_s(ps, _countof(ps), _TRUNCATE, L"%lu", realPort);
        SetWindowTextW(GetDlgItem(hwnd, IDC_PORT_EDIT), ps);
    } else {
        LogLine(L"添加失败: 0x%08lX%s", (ULONG)r,
                r == 0xC0000035 ? L"（端口被占用，换 Port）" : L"");
    }
}

static void OnRemove(HWND hwnd, int port)
{
    LONG r = VCamMouseRemove((ULONG)port);
    if (r == 0) {
        LogLine(L"鼠标已移除: %s", port == 0 ? L"全部" : L"指定端口");
        if (port == 0 || (ULONG)port == g_curPort) g_curPort = 0;
    } else {
        LogLine(L"移除返回 0x%08lX", (ULONG)r);
    }
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE: {
        HFONT hf = CreateFontW(-13, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                               0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        SendMessageW(hwnd, WM_SETFONT, (WPARAM)hf, TRUE);

        MkCtl(hwnd, L"BUTTON", L"鼠标参数",
              BS_GROUPBOX, 10, 8, 484, 100, 0);
        MkCtl(hwnd, L"STATIC", L"Port:", 0, 24, 34, 34, 18, 0);
        MkCtl(hwnd, L"EDIT", L"1", WS_BORDER | ES_LEFT, 62, 31, 44, 21, IDC_PORT_EDIT);
        MkCtl(hwnd, L"BUTTON", L"USB2.0",
              BS_AUTORADIOBUTTON | WS_GROUP, 120, 31, 74, 20, IDC_USB2_RADIO);
        MkCtl(hwnd, L"BUTTON", L"USB3.0",
              BS_AUTORADIOBUTTON, 200, 31, 74, 20, IDC_USB3_RADIO);
        MkCtl(hwnd, L"STATIC", L"名称(空=默认):", 0, 24, 66, 96, 18, 0);
        MkCtl(hwnd, L"EDIT", L"", WS_BORDER, 126, 63, 350, 21, IDC_NAME_EDIT);

        MkCtl(hwnd, L"BUTTON", L"添加鼠标",
              BS_PUSHBUTTON, 10, 118, 110, 30, IDC_ADD_BTN);
        MkCtl(hwnd, L"BUTTON", L"移除(按Port)",
              BS_PUSHBUTTON, 130, 118, 110, 30, IDC_REMOVE_BTN);
        MkCtl(hwnd, L"BUTTON", L"移除全部",
              BS_PUSHBUTTON, 250, 118, 110, 30, IDC_REMOVEALL_BTN);

        MkCtl(hwnd, L"BUTTON", L"动作测试",
              BS_GROUPBOX, 10, 158, 484, 90, 0);
        MkCtl(hwnd, L"STATIC", L"dx:", 0, 24, 184, 24, 18, 0);
        MkCtl(hwnd, L"EDIT", L"100", WS_BORDER, 50, 181, 50, 21, IDC_DX_EDIT);
        MkCtl(hwnd, L"STATIC", L"dy:", 0, 110, 184, 24, 18, 0);
        MkCtl(hwnd, L"EDIT", L"0", WS_BORDER, 136, 181, 50, 21, IDC_DY_EDIT);
        MkCtl(hwnd, L"BUTTON", L"移动",
              BS_PUSHBUTTON, 196, 179, 60, 25, IDC_MOVE_BTN);
        MkCtl(hwnd, L"BUTTON", L"左键",
              BS_PUSHBUTTON, 270, 179, 54, 25, IDC_LCLICK_BTN);
        MkCtl(hwnd, L"BUTTON", L"右键",
              BS_PUSHBUTTON, 330, 179, 54, 25, IDC_RCLICK_BTN);
        MkCtl(hwnd, L"BUTTON", L"中键",
              BS_PUSHBUTTON, 390, 179, 54, 25, IDC_MCLICK_BTN);
        MkCtl(hwnd, L"BUTTON", L"滚轮+",
              BS_PUSHBUTTON, 270, 148, 54, 25, IDC_WHEELUP_BTN);
        MkCtl(hwnd, L"BUTTON", L"滚轮-",
              BS_PUSHBUTTON, 330, 148, 54, 25, IDC_WHEELDN_BTN);

        MkCtl(hwnd, L"STATIC", L"日志:", 0, 10, 258, 60, 18, 0);
        g_hLog = MkCtl(hwnd, L"EDIT", L"",
                       WS_BORDER | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL |
                       WS_VSCROLL, 10, 278, 484, 130, IDC_LOG_EDIT);

        CheckRadioButton(hwnd, IDC_USB2_RADIO, IDC_USB3_RADIO, IDC_USB2_RADIO);
        EnumChildWindows(hwnd, ApplyFontToChildren, (LPARAM)hf);

        LogLine(L"VCamBus 鼠标控制台（需驱动已安装，管理员运行）");
        return 0;
    }
    case WM_COMMAND: {
        int id = LOWORD(wp), code = HIWORD(wp);
        ULONG port = CurPort(hwnd);
        if (id == IDC_ADD_BTN && code == BN_CLICKED) OnAdd(hwnd);
        else if (id == IDC_REMOVE_BTN && code == BN_CLICKED) OnRemove(hwnd, (int)port);
        else if (id == IDC_REMOVEALL_BTN && code == BN_CLICKED) OnRemove(hwnd, 0);
        else if (id == IDC_MOVE_BTN && code == BN_CLICKED) {
            wchar_t tmp[32];
            int dx, dy;
            GetDlgItemTextW(hwnd, IDC_DX_EDIT, tmp, 32); dx = _wtoi(tmp);
            GetDlgItemTextW(hwnd, IDC_DY_EDIT, tmp, 32); dy = _wtoi(tmp);
            LONG r = VCamMouseMove(port, dx, dy);
            LogLine(r == 0 ? L"移动 (%d,%d) 完成" : L"移动失败 0x%08lX",
                    r == 0 ? dx : (int)(ULONG)r, r == 0 ? dy : 0);
        }
        else if (id == IDC_LCLICK_BTN && code == BN_CLICKED) {
            LONG r = VCamMouseClick(port, VCAM_MOUSE_BTN_LEFT, 1);
            LogLine(r == 0 ? L"左键点击完成" : L"左键点击失败 0x%08lX", (ULONG)r);
        }
        else if (id == IDC_RCLICK_BTN && code == BN_CLICKED) {
            LONG r = VCamMouseClick(port, VCAM_MOUSE_BTN_RIGHT, 1);
            LogLine(r == 0 ? L"右键点击完成" : L"右键点击失败 0x%08lX", (ULONG)r);
        }
        else if (id == IDC_MCLICK_BTN && code == BN_CLICKED) {
            LONG r = VCamMouseClick(port, VCAM_MOUSE_BTN_MIDDLE, 1);
            LogLine(r == 0 ? L"中键点击完成" : L"中键点击失败 0x%08lX", (ULONG)r);
        }
        else if (id == IDC_WHEELUP_BTN && code == BN_CLICKED) {
            LONG r = VCamMouseWheel(port, 3);
            LogLine(r == 0 ? L"滚轮 +3 完成" : L"滚轮失败 0x%08lX", (ULONG)r);
        }
        else if (id == IDC_WHEELDN_BTN && code == BN_CLICKED) {
            LONG r = VCamMouseWheel(port, -3);
            LogLine(r == 0 ? L"滚轮 -3 完成" : L"滚轮失败 0x%08lX", (ULONG)r);
        }
        break;
    }
    case WM_DESTROY:
        VCamMouseRemove(0);   /* 退出时清理本进程添加的设备，避免残留 */
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static int GuiMain(HINSTANCE hInst, int nCmdShow)
{
    WNDCLASSW wc;
    RECT r;
    HWND hwnd;
    MSG msg;

    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"VCamMouseAppWnd";
    RegisterClassW(&wc);

    r.left = 0; r.top = 0; r.right = 514; r.bottom = 420;
    AdjustWindowRect(&r, (WS_OVERLAPPEDWINDOW & ~(WS_THICKFRAME | WS_MAXIMIZEBOX)), FALSE);
    hwnd = CreateWindowW(wc.lpszClassName, L"VCamBus 虚拟鼠标",
                         WS_OVERLAPPEDWINDOW & ~(WS_THICKFRAME | WS_MAXIMIZEBOX),
                         CW_USEDEFAULT, CW_USEDEFAULT,
                         r.right - r.left, r.bottom - r.top,
                         NULL, NULL, hInst, NULL);
    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE hPrev, PWSTR lpCmdLine, int nCmdShow)
{
    int argc = 0, rc;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    (void)hPrev; (void)lpCmdLine;

    if (argv != NULL && argc > 1) {
        CliAttachConsole();
        rc = CliMain(argc, argv);
        LocalFree(argv);
        ExitProcess((UINT)rc);   /* CLI 模式不进 GUI */
    }
    if (argv != NULL) LocalFree(argv);
    return GuiMain(hInst, nCmdShow);
}
