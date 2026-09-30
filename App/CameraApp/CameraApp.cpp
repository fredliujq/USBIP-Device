/* CameraApp.c —— VCamBus 虚拟摄像头 GUI + CLI 程序（链接 camera_static.lib）
 *
 * 运行形态（Win GUI 子系统，manifest 请求管理员）：
 *   双击运行                                        → GUI 窗口：参数输入 + 添加/移除 + 日志
 *   CameraApp.exe -usb2 -w 1280 -h 720 -f 30 -run 20 → CLI 模式（沿用原 VCamCamera.exe 参数集）
 *
 * CLI 参数（与原 VCamCamera.exe 一致）：
 *   -port N  -usb2  -usb3  -hubtype 1|2  -w N  -h N  -f N  -name "xxx"
 *   -mjpeg   -run N   -stay   -remove N | -detach N
 */
#include <windows.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include "vcam_camera.h"
#include "vcam_source.h"

#include <iostream>
#include <string>

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "comdlg32.lib")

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
"CameraApp.exe - VCamBus virtual camera (GUI + CLI)\n"
"  (no args)            GUI mode\n"
"  -port N              Port 1..16 (default 1)\n"
"  -usb2                USB2.0 High-Speed (default 1920x1080@30)\n"
"  -usb3                USB3.0 SuperSpeed (default 3840x2160@30)\n"
"  -w | -width N        Frame width\n"
"  -h | -height N       Frame height\n"
"  -f | -fps N          Frame rate 1..240 (default 30)\n"
"  -name \"xxx\"          Friendly device name\n"
"  -file \"xxx.mp4\"      Video file for H.264/H.264+MJPEG push (def default clip)\n"
"  -mjpeg               MJPEG format (static SMPTE color-bar JPEG stream)\n"
"  -h264                H.264 format (UVC 1.5 frame-based static Annex-B IDR\n"
"                       stream with in-band SPS/PPS)\n"
"  -dual                H.264+MJPEG dual format (old: idx1=MJPEG, idx2=H.264)\n"
"  -nv12                NV12 format (uncompressed semi-planar 4:2:0)\n"
"  -h265                H.265 / HEVC (UVC 1.5 frame-based; no HEVC encoder in\n"
"                       the lib -> needs an HEVC source file, pass-through)\n"
"  -dual264             H.264+MJPEG dual (new: idx1=H.264, idx2=MJPEG)\n"
"  -dual265             H.265+MJPEG dual (idx1=H.265, idx2=MJPEG)\n"
"  -uvc 1.0|1.1|1.5     bcdUVC declared in the descriptor (default 1.5);\n"
"                       no cross-check against the format is done\n"
"  -run N               Run N seconds then auto-detach (default 10)\n"
"  -stay                Stay resident; Ctrl+C to detach\n"
"  -remove N|-detach N  Detach cameras added by this process (0=all)\n");
}

/* 这两个函数在 GUI 区定义，CLI 区的日志也要用 —— 前置声明 */
static const wchar_t *FmtName(int fmt);
static const wchar_t *UvcName(int code);

static int CliMain(int argc, wchar_t **argv)
{
    int portArg = 1, usb3 = 0, wArg = 0, hArg = 0, fArg = 0;
    int fmtArg = 0;        /* VCAM_CAMERA_DESC.Format: 0=YUY2 1=MJPEG 2=H.264
                              3=旧双格式 4=NV12 5=H.265 6/7=新双格式 */
    int uvcArg = 150;      /* bcdUVC: 100=1.0 110=1.1 150=1.5（默认） */
    int stay = 0, runSec = 10, removeOnly = -1;
    const wchar_t *nameArg = NULL;
    const wchar_t *fileArg = NULL;
    wchar_t nameBuf[256];

    for (int i = 1; i < argc; i++) {
        const wchar_t *a = argv[i];
        if (_wcsicmp(a, L"-?") == 0 || _wcsicmp(a, L"-help") == 0) { CliUsage(); return 0; }
        if (_wcsicmp(a, L"-stay") == 0)      { stay = 1; continue; }
        if (_wcsicmp(a, L"-usb2") == 0)      { usb3 = 0; continue; }
        if (_wcsicmp(a, L"-usb3") == 0)      { usb3 = 1; continue; }
        if (_wcsicmp(a, L"-hubtype") == 0 && i + 1 < argc) { usb3 = (_wtoi(argv[++i]) == 2); continue; }
        if (_wcsicmp(a, L"-remove") == 0 || _wcsicmp(a, L"-detach") == 0) {
            if (i + 1 < argc) removeOnly = _wtoi(argv[++i]);
            if (removeOnly < 0) removeOnly = 0;
            continue;
        }
        if (_wcsicmp(a, L"-port") == 0 && i + 1 < argc) {
            portArg = _wtoi(argv[++i]);
            if (portArg <= 0 || portArg > 16) portArg = 1;
            continue;
        }
        if ((_wcsicmp(a, L"-w") == 0 || _wcsicmp(a, L"-width") == 0) && i + 1 < argc)  { wArg = _wtoi(argv[++i]); continue; }
        if ((_wcsicmp(a, L"-h") == 0 || _wcsicmp(a, L"-height") == 0) && i + 1 < argc) { hArg = _wtoi(argv[++i]); continue; }
        if ((_wcsicmp(a, L"-f") == 0 || _wcsicmp(a, L"-fps") == 0) && i + 1 < argc)    { fArg = _wtoi(argv[++i]); continue; }
        if (_wcsicmp(a, L"-name") == 0 && i + 1 < argc) { nameArg = argv[++i]; continue; }
        if (_wcsicmp(a, L"-file") == 0 && i + 1 < argc) { fileArg = argv[++i]; continue; }
        if (_wcsicmp(a, L"-mjpeg") == 0)    { fmtArg = 1; continue; }
        if (_wcsicmp(a, L"-h264") == 0)     { fmtArg = 2; continue; }
        if (_wcsicmp(a, L"-dual") == 0)     { fmtArg = 3; continue; }
        if (_wcsicmp(a, L"-nv12") == 0)     { fmtArg = 4; continue; }
        if (_wcsicmp(a, L"-h265") == 0)     { fmtArg = 5; continue; }
        if (_wcsicmp(a, L"-dual264") == 0)  { fmtArg = 6; continue; }
        if (_wcsicmp(a, L"-dual265") == 0)  { fmtArg = 7; continue; }
        if (_wcsicmp(a, L"-uvc") == 0 && i + 1 < argc) {
            const wchar_t *v = argv[++i];
            /* 100 / 110 / 150 与 "1.0" / "1.1" / "1.5" 都认 */
            if (_wcsicmp(v, L"1.0") == 0 || _wcsicmp(v, L"100") == 0)      uvcArg = 100;
            else if (_wcsicmp(v, L"1.1") == 0 || _wcsicmp(v, L"110") == 0) uvcArg = 110;
            else                                                            uvcArg = 150;
            continue;
        }
        if (_wcsicmp(a, L"-run") == 0 && i + 1 < argc) {
            runSec = _wtoi(argv[++i]);
            if (runSec < 1) runSec = 1;
            if (runSec > 3600 * 24) runSec = 3600 * 24;
            continue;
        }
        fprintf(stderr, "Unknown argument: %ls\n", a);
    }

    /* 仅移除模式（库按进程 slot 表管理，只能移除本进程添加的） */
    if (removeOnly >= 0) {
        LONG r = VCamCameraRemove(0);
        printf("[OK] removed all cameras added by this process, r=0x%08lX\n", (ULONG)r);
        if (r != 0) printf("(cameras from other processes: devcon remove @USB\\VID_BB10*)\n");
        return 0;
    }

    VCAM_CAMERA_DESC d;
    memset(&d, 0, sizeof(d));
    d.Port = portArg;
    d.Usb3 = usb3;
    d.Width = wArg; d.Height = hArg; d.Fps = fArg;
    d.Format = fmtArg;   /* 0=YUY2 1=MJPEG 2=H.264 3=旧双格式 4=NV12 5=H.265 6/7=新双格式 */
    d.UvcVersion = uvcArg;   /* 描述符 bcdUVC；与 Format 不做联动 */
    if (nameArg != NULL) {
        d.Name = nameArg;
    } else {
        /* 不传名 → 库内默认（不含逗号，ffmpeg dshow 解析安全） */
        _snwprintf_s(nameBuf, _countof(nameBuf), _TRUNCATE,
                     L"VCam Virtual Camera (%s %dx%d@%d)",
                     usb3 ? L"USB3.0" : L"USB2.0",
                     wArg ? wArg : (usb3 ? 3840 : 1920),
                     hArg ? hArg : (usb3 ? 2160 : 1080),
                     fArg ? fArg : 30);
        d.Name = nameBuf;
    }
    /* 与 GUI 同一口径：给了 -file 就交给源引擎；没给才用库内彩条 */
    d.AutoBar = (fileArg != NULL) ? 0 : 1;

    {
        char fmtA[64], uvcA[16];
        WideCharToMultiByte(CP_UTF8, 0, FmtName(fmtArg), -1, fmtA, sizeof(fmtA), NULL, NULL);
        WideCharToMultiByte(CP_UTF8, 0, UvcName(uvcArg), -1, uvcA, sizeof(uvcA), NULL, NULL);
        printf("CameraApp CLI: bus=%s fmt=%s uvc=%s port=%d name=\"%ls\"\n",
               usb3 ? "USB3.0 SS" : "USB2.0 HS", fmtA, uvcA, portArg, d.Name);
    }
    ULONG realPort = 0;
    LONG r = VCamCameraAdd(&d, &realPort);
    if (r != 0) {
        printf("[ERR] VCamCameraAdd failed: 0x%08lX%s\n", (ULONG)r,
               r == 0xC0000035 ? " (port occupied, try another port)" : "");
        return 3;
    }
    printf("[OK] camera attached port=%lu (usbvideo enumerates in 2~6s)\n", realPort);

    /* ---- 装载画面源（库内启推流线程）---- */
    {
        VCAM_SOURCE_DESC s;
        memset(&s, 0, sizeof(s));
        s.Width = d.Width;
        s.Height = d.Height;
        s.Fps = d.Fps;
        s.Format = d.Format;
        s.VideoPath = NULL;
        /* 压缩 / 帧基格式都要喂视频文件（H.265 库内无编码器，只能直通） */
        if (2 == s.Format || 3 == s.Format || 5 == s.Format ||
            6 == s.Format || 7 == s.Format) {
            s.VideoPath = fileArg ? fileArg : L"D:\\TestVideo\\UVC\\1K@30-0.mp4";
        }
        // 编码参数一律显式填，不读 VCAM_* 环境变量。需要调这些值时改这里，
        // 或改用 VNewCam 后台的"设置 → 编解码参数"（它走 CodecCfg → CamConfig
        // → desc 的显式传参链路，改完对下一次挂载生效）。
        s.KeyInterval     = d.Fps;   // 每秒一个 IDR
        s.BitrateKbps     = 0;       // 0 = CRF 质量模式
        s.Crf             = 0;       // <=0 = 库内默认 28
        s.VbvKbps         = -1;      // <0 = 按分辨率自动（0 = 不限制，别填错）
        s.IdrBurstMs      = -1;      // <0 = 库内默认 3000（0 = 关闭）
        s.MjpegQuality    = 0;       // 0 = 库内默认 95
        s.IdrHoldMs       = -1;      // <0 = 库内默认 300ms
        s.PushPeriodPct   = 0;       // 0 = 100（精确帧周期）
        s.PrebufferFrames = 0;       // 预留，库内恒按 0 处理
        s.DumpH264        = 0;
        s.ColourRange = s.ColourMatrix = s.ColourPrim = s.ColourTrc = -1;
        LONG rs = VCamCameraOpenSource(realPort, &s);
        if (rs != 0) {
            printf("[ERR] VCamCameraOpenSource failed: 0x%08lX\n", (ULONG)rs);
        } else {
            printf("[OK] source opened (push started), video=%ls\n",
                   s.VideoPath ? s.VideoPath : L"(color-bar)");
        }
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
    VCamCameraCloseSource(realPort);
    r = VCamCameraRemove(realPort);
    printf("[OK] removed, r=0x%08lX. Done.\n", (ULONG)r);
    return 0;
}

/* ---------------- GUI 模式 ---------------- */

#define IDC_PORT_EDIT      1001
#define IDC_USB2_RADIO     1002
#define IDC_USB3_RADIO     1003
#define IDC_W_EDIT         1004
#define IDC_H_EDIT         1005
#define IDC_FPS_EDIT       1006
#define IDC_NAME_EDIT      1007
#define IDC_AUTOBAR_CHK    1008
#define IDC_ADD_BTN        1009
#define IDC_REMOVE_BTN     1010
#define IDC_REMOVEALL_BTN  1011
#define IDC_LOG_EDIT       1012
#define IDC_FMT_CMB        1013
#define IDC_SEL_FILE       1014
#define IDC_SEL_FILE_EDIT  1015
#define IDC_UVC_CMB        1016

/* 格式组合框的显示项 + 对应的 VCAM_CAMERA_DESC.Format 值（两者不再一一对应：
 * 界面只暴露"新双格式"6 / 7，旧双格式 3 仅保留 CLI 的 -dual）。 */
static const wchar_t *const kFmtItems[] = {
    L"YUY2", L"MJPEG", L"H.264", L"NV12",
    L"H.265", L"H.264+MJPEG", L"H.265+MJPEG",
};
static const int kFmtCode[] = { 0, 1, 2, 4, 5, 6, 7 };
#define FMT_ITEM_COUNT  ((int)(sizeof(kFmtItems) / sizeof(kFmtItems[0])))
/* UVC 版本组合框：0=1.0 1=1.1 2=1.5（默认）。只决定描述符 bcdUVC，不做任何联动。 */
static int UvcComboToCode(int sel) { return (sel == 0) ? 100 : (sel == 1) ? 110 : 150; }
static const wchar_t *UvcName(int code)
{
    return (code == 100) ? L"1.0" : (code == 110) ? L"1.1" : L"1.5";
}

static HWND g_hLog;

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

static const wchar_t *FmtName(int fmt)
{
    switch (fmt) {
    case 1:  return L"MJPEG";
    case 2:  return L"H.264";
    case 3:  return L"H.264+MJPEG(旧)";
    case 4:  return L"NV12";
    case 5:  return L"H.265";
    case 6:  return L"H.264+MJPEG";
    case 7:  return L"H.265+MJPEG";
    default: return L"YUY2";
    }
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

static void ApplyBusDefaults(HWND hwnd, int usb3)
{
    SetWindowTextW(GetDlgItem(hwnd, IDC_W_EDIT), usb3 ? L"3840" : L"1920");
    SetWindowTextW(GetDlgItem(hwnd, IDC_H_EDIT), usb3 ? L"2160" : L"1080");
}

static void OnAdd(HWND hwnd)
{
    VCAM_CAMERA_DESC d;
    wchar_t name[128], tmp[64], ps[16];
    memset(&d, 0, sizeof(d));

    GetDlgItemTextW(hwnd, IDC_PORT_EDIT, tmp, 64);
    d.Port = _wtoi(tmp);
    d.Usb3 = (IsDlgButtonChecked(hwnd, IDC_USB3_RADIO) == BST_CHECKED);
    GetDlgItemTextW(hwnd, IDC_W_EDIT, tmp, 64);   d.Width  = _wtoi(tmp);
    GetDlgItemTextW(hwnd, IDC_H_EDIT, tmp, 64);   d.Height = _wtoi(tmp);
    GetDlgItemTextW(hwnd, IDC_FPS_EDIT, tmp, 64); d.Fps    = _wtoi(tmp);
    /* 是否推彩条只看【有没有选视频文件】，不再单独给开关：
     *   选了文件   → AutoBar=0，画面由源引擎（解码/编码该文件）提供；
     *   没选文件   → AutoBar=1，库内线程推彩条（应用开播后才推）。
     * 两者同时开没有意义（而且历史上会互相打架），所以直接互斥。 */
    {
        wchar_t vp0[MAX_PATH] = { 0 };
        GetDlgItemTextW(hwnd, IDC_SEL_FILE_EDIT, vp0, MAX_PATH);
        d.AutoBar = vp0[0] ? 0 : 1;
    }
    {
        /* 组合框下标 -> desc->Format（见 kFmtItems / kFmtCode） */
        int fmtSel = (int)SendMessageW(GetDlgItem(hwnd, IDC_FMT_CMB), CB_GETCURSEL, 0, 0);
        d.Format = (fmtSel >= 0 && fmtSel < FMT_ITEM_COUNT) ? kFmtCode[fmtSel] : 0;
    }
    /* UVC 版本号：只决定描述符 bcdUVC，与帧格式【不做联动】 */
    {
        int uvcSel = (int)SendMessageW(GetDlgItem(hwnd, IDC_UVC_CMB), CB_GETCURSEL, 0, 0);
        d.UvcVersion = UvcComboToCode(uvcSel);
    }
    GetDlgItemTextW(hwnd, IDC_NAME_EDIT, name, 128);
    d.Name = name[0] ? name : NULL;

    ULONG realPort = 0;
    LONG r = VCamCameraAdd(&d, &realPort);
    if (r == 0) {
        LogLine(L"摄像头已添加: port=%lu (%s, %s, UVC %s)", realPort,
                d.Usb3 ? L"USB3.0" : L"USB2.0", FmtName(d.Format), UvcName(d.UvcVersion));
        LogLine(L"usbvideo 将在 2~6 秒内完成枚举，可用相机应用/GraphEdit 验证");
        _snwprintf_s(ps, _countof(ps), _TRUNCATE, L"%lu", realPort);
        SetWindowTextW(GetDlgItem(hwnd, IDC_PORT_EDIT), ps);
    } else {
        LogLine(L"添加失败: 0x%08lX%s", (ULONG)r,
                r == 0xC0000035 ? L"（端口被占用，换 Port）" : L"");

        return;
    }

    ////
    // ---- 2) 装载画面源（库内启推流线程）----
    VCAM_SOURCE_DESC s;
    memset(&s, 0, sizeof(s));
    s.Width = d.Width;
    s.Height = d.Height;
    s.Fps = d.Fps;
    s.Format = d.Format;
    s.VideoPath = nullptr;               // 由下面的 vpath 提供

    wchar_t vpath[MAX_PATH] = { 0 };
    GetDlgItemTextW(hwnd, IDC_SEL_FILE_EDIT, vpath, MAX_PATH);
    s.VideoPath = vpath[0] ? vpath : nullptr;

    // 编码参数一律显式填，不读 VCAM_* 环境变量（同 CLI 模式）。
    s.KeyInterval     = d.Fps;   // 默认每秒一个 IDR
    s.BitrateKbps     = 0;       // 0 = CRF 模式
    s.Crf             = 0;       // 0 = 库内默认 28
    s.VbvKbps         = -1;      // <0 = 按分辨率自动（0 = 不限制，别填错）
    s.IdrBurstMs      = -1;      // <0 = 库内默认 3000（0 = 关闭）
    s.MjpegQuality    = 0;       // 0 = 库内默认 95
    // 开流后重复推首帧 IDR 的时长：<0 = 库内默认 300ms（覆盖播放器接入窗口）
    s.IdrHoldMs       = -1;
    // 推帧周期百分比：0 = 100（精确帧周期）
    s.PushPeriodPct   = 0;
    // 加载时预读帧数：默认关闭，保持"视频文件句柄不随挂载常驻"
    // （用户可删除/改名）的既有行为。
    s.PrebufferFrames = 0;
    s.DumpH264        = 0;
    s.ColourRange = s.ColourMatrix = s.ColourPrim = s.ColourTrc = -1; // 从源继承

    LONG rs = VCamCameraOpenSource(realPort, &s);
    if (rs != 0) {
        printf("[ERR] VCamCameraAdd failed: 0x%08lX%s\n", (ULONG)r,
            r == 0xC0000035 ? " (port occupied, try another port)" : "");
    }
    ///
}

static void OnRemove(HWND hwnd, int port)
{
    VCamCameraCloseSource((ULONG)port);
    LONG r = VCamCameraRemove((ULONG)port);
    if (r == 0) LogLine(L"摄像头已移除: %s", port == 0 ? L"全部" : L"指定端口");
    else        LogLine(L"移除返回 0x%08lX（已走 devcon 兜底）", (ULONG)r);
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE: {
        HFONT hf = CreateFontW(-13, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                               0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        SendMessageW(hwnd, WM_SETFONT, (WPARAM)hf, TRUE);

        MkCtl(hwnd, L"BUTTON", L"摄像头参数",
              BS_GROUPBOX, 10, 8, 484, 178, 0);
        MkCtl(hwnd, L"STATIC", L"Port:", 0, 24, 34, 34, 18, 0);
        MkCtl(hwnd, L"EDIT", L"1", WS_BORDER | ES_LEFT, 62, 31, 44, 21, IDC_PORT_EDIT);
        MkCtl(hwnd, L"BUTTON", L"USB2.0",
              BS_AUTORADIOBUTTON | WS_GROUP, 120, 31, 74, 20, IDC_USB2_RADIO);
        MkCtl(hwnd, L"BUTTON", L"USB3.0",
              BS_AUTORADIOBUTTON, 200, 31, 74, 20, IDC_USB3_RADIO);
        MkCtl(hwnd, L"STATIC", L"宽:", 0, 24, 64, 26, 18, 0);
        MkCtl(hwnd, L"EDIT", L"1920", WS_BORDER, 62, 61, 60, 21, IDC_W_EDIT);
        MkCtl(hwnd, L"STATIC", L"高:", 0, 140, 64, 26, 18, 0);
        MkCtl(hwnd, L"EDIT", L"1080", WS_BORDER, 172, 61, 60, 21, IDC_H_EDIT);
        MkCtl(hwnd, L"STATIC", L"FPS:", 0, 250, 64, 30, 18, 0);
        MkCtl(hwnd, L"EDIT", L"30", WS_BORDER, 284, 61, 44, 21, IDC_FPS_EDIT);
        MkCtl(hwnd, L"STATIC", L"名称(空=默认):", 0, 24, 96, 96, 18, 0);
        MkCtl(hwnd, L"EDIT", L"", WS_BORDER, 126, 93, 350, 21, IDC_NAME_EDIT);
        MkCtl(hwnd, L"STATIC", L"视频文件:", 0, 24, 120, 96, 18, 0);
        MkCtl(hwnd, L"EDIT", L"", WS_BORDER | ES_LEFT, 126, 117, 250, 21, IDC_SEL_FILE_EDIT);
        MkCtl(hwnd, L"BUTTON", L"选择...",
              BS_PUSHBUTTON, 380, 116, 90, 23, IDC_SEL_FILE);

        /* 帧格式（放这一行，宽度足够放完整文字，不再顶出参数框） */
        MkCtl(hwnd, L"STATIC", L"格式:", 0, 210, 148, 40, 18, 0);
        {
            HWND hFmt = MkCtl(hwnd, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL,
                              252, 144, 240, 150, IDC_FMT_CMB);
            for (int i = 0; i < FMT_ITEM_COUNT; i++)
                SendMessageW(hFmt, CB_ADDSTRING, 0, (LPARAM)kFmtItems[i]);
            SendMessageW(hFmt, CB_SETCURSEL, 0, 0);
        }
        /* UVC 版本号（描述符 bcdUVC）：与帧格式不做联动，选什么就报什么 */
        MkCtl(hwnd, L"STATIC", L"UVC 版本:", 0, 24, 148, 74, 18, 0);
        {
            HWND hUvc = MkCtl(hwnd, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL,
                              104, 144, 92, 90, IDC_UVC_CMB);
            SendMessageW(hUvc, CB_ADDSTRING, 0, (LPARAM)L"UVC 1.0");
            SendMessageW(hUvc, CB_ADDSTRING, 0, (LPARAM)L"UVC 1.1");
            SendMessageW(hUvc, CB_ADDSTRING, 0, (LPARAM)L"UVC 1.5");
            SendMessageW(hUvc, CB_SETCURSEL, 2, 0);   /* 默认 1.5 */
        }

        MkCtl(hwnd, L"BUTTON", L"添加摄像头",
              BS_PUSHBUTTON, 10, 196, 110, 30, IDC_ADD_BTN);
        MkCtl(hwnd, L"BUTTON", L"移除(按Port)",
              BS_PUSHBUTTON, 130, 196, 110, 30, IDC_REMOVE_BTN);
        MkCtl(hwnd, L"BUTTON", L"移除全部",
              BS_PUSHBUTTON, 250, 196, 110, 30, IDC_REMOVEALL_BTN);

        MkCtl(hwnd, L"STATIC", L"日志:", 0, 10, 232, 60, 18, 0);
        g_hLog = MkCtl(hwnd, L"EDIT", L"",
                       WS_BORDER | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL |
                       WS_VSCROLL, 10, 252, 484, 180, IDC_LOG_EDIT);

        CheckRadioButton(hwnd, IDC_USB2_RADIO, IDC_USB3_RADIO, IDC_USB2_RADIO);
        EnumChildWindows(hwnd, ApplyFontToChildren, (LPARAM)hf);

        LogLine(L"VCamBus 摄像头控制台（需驱动已安装，管理员运行）");
        return 0;
    }
    case WM_COMMAND: {
        int id = LOWORD(wp), code = HIWORD(wp);
        if (id == IDC_USB2_RADIO && code == BN_CLICKED) ApplyBusDefaults(hwnd, 0);
        else if (id == IDC_USB3_RADIO && code == BN_CLICKED) ApplyBusDefaults(hwnd, 1);
        else if (id == IDC_ADD_BTN && code == BN_CLICKED) OnAdd(hwnd);
        else if (id == IDC_SEL_FILE && code == BN_CLICKED) {
            wchar_t path[MAX_PATH] = { 0 };
            OPENFILENAMEW ofn = { 0 };
            ofn.lStructSize = sizeof(ofn);
            ofn.hwndOwner = hwnd;
            ofn.lpstrFile = path;
            ofn.nMaxFile = MAX_PATH;
            ofn.lpstrFilter = L"视频文件\0*.mp4;*.avi;*.mkv;*.mov;*.wmv\0所有文件\0*.*\0";
            ofn.nFilterIndex = 1;
            ofn.Flags = OFN_PATHMUSTEXIST | OFN_FILEMUSTEXIST;
            if (GetOpenFileNameW(&ofn)) {
                SetWindowTextW(GetDlgItem(hwnd, IDC_SEL_FILE_EDIT), path);
                LogLine(L"已选择视频文件: %ls", path);
            }
        }
        else if (id == IDC_REMOVE_BTN && code == BN_CLICKED) {
            wchar_t tmp[64];
            GetDlgItemTextW(hwnd, IDC_PORT_EDIT, tmp, 64);
            OnRemove(hwnd, _wtoi(tmp));
        }
        else if (id == IDC_REMOVEALL_BTN && code == BN_CLICKED) OnRemove(hwnd, 0);
        break;
    }
    case WM_DESTROY:
        VCamCameraRemove(0);   /* 退出时清理本进程添加的设备，避免残留 */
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
    wc.lpszClassName = L"VCamCameraAppWnd";
    RegisterClassW(&wc);

    r.left = 0; r.top = 0; r.right = 514; r.bottom = 456;
    AdjustWindowRect(&r, (WS_OVERLAPPEDWINDOW & ~(WS_THICKFRAME | WS_MAXIMIZEBOX)), FALSE);
    hwnd = CreateWindowW(wc.lpszClassName, L"VCamBus 虚拟摄像头",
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

    /* 无参数：若从命令行启动则打印用法（父控制台可见），随后启动 GUI */
    CliAttachConsole();
    CliUsage();
    return GuiMain(hInst, nCmdShow);
}
