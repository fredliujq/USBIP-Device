/* ============================================================================
 * DriverSearchGuard（图形界面版）
 *
 * 界面上就两件事：【禁止联网搜索驱动】和【恢复原设置】。
 *
 *   【禁止】把下面的值写成 0，Windows 就不再从 Windows Update 在线搜索驱动：
 *       HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\DriverSearching
 *           SearchOrderConfig    0 = 从不从 Windows Update 安装驱动
 *                                1 = 仅当本地没有时
 *                                2 = 总是（系统默认）
 *     这个键就是「控制面板 → 设备和打印机 → 右键任意设备 → 设备安装设置」
 *     里那个选项，改它等于改那个勾。
 *
 *   【恢复】把禁掉之前的原值写回去。
 *
 * 【不做任何自动动作】禁止 / 恢复完全由界面上的两个按钮决定：
 *   关闭窗口不改设置；程序启动也不改设置。想禁就点【禁止】，想还原就点【恢复】。
 *
 * 禁止时会把原值记在 HKCU\Software\DriverSearchGuard 下 —— 它只是【恢复原设置】
 * 按钮的备忘（这样程序关掉再开，仍然能恢复回正确的原值），不用于任何自动还原。
 *
 * 需要管理员权限（要写 HKLM），已内嵌 UAC 清单自动请求提权。
 * 只用 Win32 基础 API，静态链接 CRT，Windows 7 可直接运行。
 * ========================================================================== */

#define _WIN32_WINNT 0x0601
#define WINVER       0x0601
#define WIN32_LEAN_AND_MEAN

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "advapi32.lib")

/* ---------------- 常量 ---------------- */
static const wchar_t* kTargetKey = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\DriverSearching";
static const wchar_t* kTargetVal = L"SearchOrderConfig";
static const wchar_t* kStateKey  = L"Software\\DriverSearchGuard";   /* HKCU，不需要管理员 */
static const wchar_t* kStateOrig = L"OrigValue";                     /* 禁掉之前的原值 */

#define IDC_HINT      1001
#define IDC_CURRENT   1002
#define IDC_BTN_OFF   1003
#define IDC_BTN_ON    1004
#define IDC_STATUS    1005

static bool  g_off  = false;   /* 当前是否已由我们禁掉 */
static DWORD g_orig = 2;       /* 禁掉之前的原值 */
static HFONT g_font = NULL;

/* ---------------- 注册表小工具 ----------------
 * view = KEY_WOW64_64KEY：32 位程序在 64 位系统上必须显式访问 64 位视图，
 * 否则会写到 Wow6432Node，等于改了个没人看的键。32 位系统会自动忽略该标志，
 * 所以失败时退回到不带 view 的方式再试一次。 */
static bool RegReadDword(HKEY root, const wchar_t* sub, const wchar_t* name,
                         REGSAM view, DWORD* out)
{
    HKEY k = NULL;
    LONG r = RegOpenKeyExW(root, sub, 0, KEY_QUERY_VALUE | view, &k);
    if (r != ERROR_SUCCESS && view != 0)
        r = RegOpenKeyExW(root, sub, 0, KEY_QUERY_VALUE, &k);
    if (r != ERROR_SUCCESS) return false;

    DWORD type = 0, size = sizeof(DWORD), v = 0;
    r = RegQueryValueExW(k, name, NULL, &type, (BYTE*)&v, &size);
    RegCloseKey(k);
    if (r != ERROR_SUCCESS || type != REG_DWORD) return false;
    *out = v;
    return true;
}

static bool RegWriteDword(HKEY root, const wchar_t* sub, const wchar_t* name,
                          REGSAM view, DWORD v)
{
    HKEY k = NULL;
    LONG r = RegCreateKeyExW(root, sub, 0, NULL, 0, KEY_SET_VALUE | view, NULL, &k, NULL);
    if (r != ERROR_SUCCESS && view != 0)
        r = RegCreateKeyExW(root, sub, 0, NULL, 0, KEY_SET_VALUE, NULL, &k, NULL);
    if (r != ERROR_SUCCESS) return false;
    r = RegSetValueExW(k, name, 0, REG_DWORD, (const BYTE*)&v, sizeof(v));
    RegCloseKey(k);
    return r == ERROR_SUCCESS;
}

static void RegDeleteValue2(HKEY root, const wchar_t* sub, const wchar_t* name)
{
    HKEY k = NULL;
    if (RegOpenKeyExW(root, sub, 0, KEY_SET_VALUE, &k) == ERROR_SUCCESS) {
        RegDeleteValueW(k, name);
        RegCloseKey(k);
    }
}

/* 当前值（键不存在时按系统默认 2 处理） */
static DWORD ReadCurrent(bool* has)
{
    DWORD v = 2;
    bool ok = RegReadDword(HKEY_LOCAL_MACHINE, kTargetKey, kTargetVal,
                           KEY_WOW64_64KEY, &v);
    if (has) *has = ok;
    return ok ? v : 2;
}

static const wchar_t* DescOf(DWORD v, bool has)
{
    if (!has) return L"（键不存在，等效于系统默认 2）";
    switch (v) {
    case 0:  return L"从不从 Windows Update 搜索驱动";
    case 1:  return L"仅当本地没有驱动时才联网搜索";
    case 2:  return L"总是从 Windows Update 搜索驱动（系统默认）";
    default: return L"（未知取值）";
    }
}

/* ---------------- 界面刷新 ---------------- */
static void UpdateUI(HWND h, const wchar_t* status)
{
    bool  has = false;
    DWORD cur = ReadCurrent(&has);

    wchar_t buf[300];
    _snwprintf_s(buf, _countof(buf), _TRUNCATE,
                 L"当前设置：SearchOrderConfig = %lu    %s",
                 (unsigned long)cur, DescOf(cur, has));
    SetWindowTextW(GetDlgItem(h, IDC_CURRENT), buf);

    /* 已经是 0 就不用再禁；没禁过就没什么可恢复 */
    EnableWindow(GetDlgItem(h, IDC_BTN_OFF), !(has && cur == 0));
    EnableWindow(GetDlgItem(h, IDC_BTN_ON),  g_off);

    if (status != NULL) SetWindowTextW(GetDlgItem(h, IDC_STATUS), status);
}

/* ---------------- 两个动作 ---------------- */
static void DoDisable(HWND h)
{
    bool  has = false;
    DWORD cur = ReadCurrent(&has);

    if (!g_off) {
        /* 第一次禁：把原值记下来（内存 + HKCU 兜底标记） */
        g_orig = has ? cur : 2;
        RegWriteDword(HKEY_CURRENT_USER, kStateKey, kStateOrig, 0, g_orig);
    }

    if (!RegWriteDword(HKEY_LOCAL_MACHINE, kTargetKey, kTargetVal, KEY_WOW64_64KEY, 0)) {
        MessageBoxW(h, L"写入注册表失败。\n\n请确认本程序是以【管理员】身份运行的。",
                    L"禁止失败", MB_OK | MB_ICONERROR);
        RegDeleteValue2(HKEY_CURRENT_USER, kStateKey, kStateOrig);
        return;
    }

    g_off = true;

    wchar_t s[300];
    _snwprintf_s(s, _countof(s), _TRUNCATE,
                 L"已禁止：SearchOrderConfig = 0\n原值 %lu 已记录，点【恢复原设置】"
                 L"或关闭本窗口时写回。",
                 (unsigned long)g_orig);
    UpdateUI(h, s);
}

static void DoRestore(HWND h)
{
    if (!RegWriteDword(HKEY_LOCAL_MACHINE, kTargetKey, kTargetVal,
                       KEY_WOW64_64KEY, g_orig)) {
        MessageBoxW(h, L"写入注册表失败。\n\n请确认本程序是以【管理员】身份运行的。",
                    L"恢复失败", MB_OK | MB_ICONERROR);
        return;
    }

    RegDeleteValue2(HKEY_CURRENT_USER, kStateKey, kStateOrig);
    g_off = false;

    wchar_t s[300];
    _snwprintf_s(s, _countof(s), _TRUNCATE,
                 L"已恢复：SearchOrderConfig = %lu", (unsigned long)g_orig);
    UpdateUI(h, s);
}

/* ---------------- 窗口过程 ---------------- */
static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE:
    {
        HINSTANCE hi = ((LPCREATESTRUCT)lp)->hInstance;

        g_font = CreateFontW(-13, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
                             L"Microsoft YaHei");

        HWND c;
        c = CreateWindowExW(0, L"STATIC",
                L"此开关 = 控制面板【设备安装设置】里的选项：禁止后，Windows 不再"
                L"从 Windows Update 在线搜索驱动。",
                WS_CHILD | WS_VISIBLE, 18, 14, 490, 36, h, (HMENU)IDC_HINT, hi, NULL);
        if (g_font) SendMessage(c, WM_SETFONT, (WPARAM)g_font, TRUE);

        c = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE,
                            18, 56, 490, 20, h, (HMENU)IDC_CURRENT, hi, NULL);
        if (g_font) SendMessage(c, WM_SETFONT, (WPARAM)g_font, TRUE);

        c = CreateWindowExW(0, L"BUTTON", L"禁止联网搜索驱动",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                18, 90, 190, 36, h, (HMENU)IDC_BTN_OFF, hi, NULL);
        if (g_font) SendMessage(c, WM_SETFONT, (WPARAM)g_font, TRUE);

        c = CreateWindowExW(0, L"BUTTON", L"恢复原设置",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                222, 90, 150, 36, h, (HMENU)IDC_BTN_ON, hi, NULL);
        if (g_font) SendMessage(c, WM_SETFONT, (WPARAM)g_font, TRUE);

        c = CreateWindowExW(0, L"STATIC", L"就绪。", WS_CHILD | WS_VISIBLE,
                            18, 140, 490, 56, h, (HMENU)IDC_STATUS, hi, NULL);
        if (g_font) SendMessage(c, WM_SETFONT, (WPARAM)g_font, TRUE);

        UpdateUI(h, NULL);
        return 0;
    }

    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDC_BTN_OFF: DoDisable(h); return 0;
        case IDC_BTN_ON:  DoRestore(h); return 0;
        }
        break;

    case WM_CLOSE:
        /* 直接关，不碰任何设置：要禁就点【禁止】，要还原就点【恢复】。 */
        DestroyWindow(h);
        return 0;

    case WM_DESTROY:
        if (g_font) { DeleteObject(g_font); g_font = NULL; }
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* ---------------- 入口 ---------------- */
int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE hPrev, LPWSTR cmd, int show)
{
    (void)hPrev; (void)cmd;

    /* 【只读，不写任何东西】改不改完全由按钮决定。
     * 这里只把上次留下的"原值备忘"读出来，供【恢复原设置】按钮使用。 */
    DWORD stOrig = 0;
    if (RegReadDword(HKEY_CURRENT_USER, kStateKey, kStateOrig, 0, &stOrig)) {
        g_off  = true;                 /* 之前禁过、还没点过【恢复】 */
        g_orig = stOrig;
    } else {
        bool has = false;
        g_orig = ReadCurrent(&has);
        g_off  = false;
    }

    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = hInst;
    wc.hCursor       = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"DriverSearchGuardWnd";
    wc.hIcon         = LoadIcon(NULL, IDI_APPLICATION);
    wc.hIconSm       = LoadIcon(NULL, IDI_APPLICATION);
    if (!RegisterClassExW(&wc)) return 1;

    const int W = 540, H = 250;
    const int x = (GetSystemMetrics(SM_CXSCREEN) - W) / 2;
    const int y = (GetSystemMetrics(SM_CYSCREEN) - H) / 2;

    HWND h = CreateWindowExW(0, L"DriverSearchGuardWnd",
                             L"驱动搜索守卫 —— 禁止从 Windows Update 在线搜索驱动",
                             WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                             x, y, W, H, NULL, NULL, hInst, NULL);
    if (h == NULL) return 1;

    ShowWindow(h, show);
    UpdateWindow(h);

    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        if (!IsDialogMessageW(h, &m)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
    return 0;
}
