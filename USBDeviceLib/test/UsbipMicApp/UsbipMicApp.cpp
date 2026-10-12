//
//  UsbipMicApp.cpp
//  网络麦克风（USB/IP + UAC1）测试程序
//
//  起一个 USB/IP 服务器，往池里挂 N 台虚拟 UAC1 麦克风，供 usbip 客户端
//  （usbip-win / Linux usbip）远程挂载成系统麦克风。与本地麦克风的
//  MicApp 对应 —— 那个走 vcambus 驱动，这个走网络；先不接进后台程序。
//
//  音源与本地 MicApp 对齐（都在【库内】）：
//    - 音频文件（wav/mp3/aac/flac/mkv…）：UsbipMicDevice::setAudioFile，
//      库内 ffmpeg 解码 + 重采样到设备声明的采样率/声道，读完自动循环。
//      【开播（主机 alt1）时才打开文件，关播立刻关闭】—— 只挂载不播放不占句柄；
//    - 不给文件：库内合成音（--tone 频率，0 = 静音）。
//  界面「浏览」选完文件会按文件的音轨参数回填采样率/声道（免重采样）。
//
//  形态（与 MicApp 一致）：
//    - 不带参数运行  → 图形界面（参数控件 + 启动/停止 + 状态行 + 日志框）
//    - 带命令行参数  → CLI 模式（AttachConsole 拿父控制台输出）
//
//  CLI：
//    UsbipMicApp.exe [--port 3240] [--count 1] [--rate 48000] [--ch 2]
//                    [--tone 440] [--name "..."] [--wav "D:\a.mkv"] [--log x.txt]
//                    [--epattr 0x05]
//
//  客户端侧（配套工具是 C:\Program Files\USBip\usbip.exe，见 readme）：
//    usbip list   -r <本机IP>
//    usbip attach -r <本机IP> -b 1-1
//
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <conio.h>      /* _kbhit / _getch（CLI 回车退出） */
#include <commdlg.h>    /* GetOpenFileNameW */
#include <shellapi.h>   /* CommandLineToArgvW */
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <algorithm>
#include <string>
#include <vector>
#include <mutex>

#include "vcam_log.h"
#include "UsbipMicDevice.h"
#include "UsbipMicServer.h"

#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")

// ==================================================================
// 公共：编码转换 / 日志
// ==================================================================

static HINSTANCE g_inst  = NULL;
static HWND      g_hLog  = NULL;     /* 非 NULL = GUI 模式，日志进窗口 */
static HWND      g_hWnd  = NULL;     /* 主窗口（跨线程日志投递目标） */
static DWORD     g_mainTid = 0;      /* GUI 线程 id */
static FILE*     g_cliLog = NULL;    /* --log：CLI 输出同时落一份 UTF-8 文件 */

/* GUI 日志的跨线程投递：服务器客户端线程打日志（连接/开流/音量回调）绝不能
 * 用阻塞的 SendMessage —— GUI 线程"停止服务"时要等客户端线程退出，客户端线程
 * 却在这等 GUI 处理日志 → 互等死锁。改用 PostMessage + 堆拷贝，GUI 线程追加。 */
#define WM_APP_LOG (WM_APP + 1)

static std::string WideToUtf8(const std::wstring& w)
{
    if (w.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(),
                                      nullptr, 0, nullptr, nullptr);
    std::string s((size_t)n, '\0');
    if (n > 0)
        WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

/* LogFileWrite：--log 文件（UTF-8 原样），g_cliLog 在 CLI 解析参数时打开 */
static void LogFileWrite(const char* u8)
{
    if (g_cliLog == NULL || u8 == NULL) return;
    fputs(u8, g_cliLog);
    fputc('\n', g_cliLog);
    fflush(g_cliLog);
}

/* 控制台代码页通常是 936(GBK)，UTF-8 先转过去再写，否则中文是乱码 */
static void PrintU8(const char* u8)
{
    WCHAR w[2048];
    char  a[4096];
    int   wlen, alen;
    if (u8 == NULL) return;
    LogFileWrite(u8);
    wlen = MultiByteToWideChar(CP_UTF8, 0, u8, -1, w, 2048);
    if (wlen <= 0) { fputs(u8, stdout); return; }
    alen = WideCharToMultiByte(GetConsoleOutputCP(), 0, w, -1, a, (int)sizeof(a), NULL, NULL);
    if (alen <= 0) { fputs(u8, stdout); return; }
    fputs(a, stdout);
}

static void PrintfU8(const char* fmt, ...)
{
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    PrintU8(buf);
}

/* 宽字符版（GUI 与 CLI 共用路径里的中文消息） */
static void PrintW(const WCHAR* w)
{
    char a[4096];
    int u8len = WideCharToMultiByte(CP_UTF8, 0, w, -1, a, (int)sizeof(a), NULL, NULL);
    if (u8len > 0)
        LogFileWrite(a);   // 日志文件存 UTF-8 原文
    const int alen = WideCharToMultiByte(GetConsoleOutputCP(), 0, w, -1,
                                         a, (int)sizeof(a), NULL, NULL);
    if (alen > 0)
        fputs(a, stdout);
}

/* GUI：往日志框追加一行（带 [hh:mm:ss] 前缀）——只在 GUI 线程调用 */
static void AppendLogLine(const WCHAR* text)
{
    WCHAR line[2048], stamp[32];
    int   len;
    if (g_hLog == NULL) return;
    SYSTEMTIME st;
    GetLocalTime(&st);
    _snwprintf_s(stamp, 32, _TRUNCATE, L"[%02d:%02d:%02d] ",
                 st.wHour, st.wMinute, st.wSecond);
    _snwprintf_s(line, 2048, _TRUNCATE, L"%s%s\r\n", stamp, text);
    len = GetWindowTextLengthW(g_hLog);
    SendMessageW(g_hLog, EM_SETSEL, (WPARAM)len, (LPARAM)len);
    SendMessageW(g_hLog, EM_REPLACESEL, 0, (LPARAM)line);
}

/* 任意线程可调：GUI 线程直接追加；服务器线程投递给 GUI 线程（不阻塞） */
static void GuiLogLine(const WCHAR* text)
{
    if (g_hLog == NULL)
        return;
    if (GetCurrentThreadId() == g_mainTid || g_hWnd == NULL) {
        AppendLogLine(text);
        return;
    }
    const size_t chars = wcslen(text) + 1;
    WCHAR* copy = (WCHAR*)HeapAlloc(GetProcessHeap(), 0, chars * sizeof(WCHAR));
    if (copy == NULL)
        return;
    wcscpy_s(copy, chars, text);
    if (!PostMessageW(g_hWnd, WM_APP_LOG, 0, (LPARAM)copy))
        HeapFree(GetProcessHeap(), 0, copy);   // 投递失败自己回收，防泄漏
}

/* 库日志回调：GUI 进窗口，CLI 进控制台 */
static void CALLBACK OnLibLog(const char* msgUtf8, void* ctx)
{
    WCHAR w[2048];
    (void)ctx;
    if (msgUtf8 == NULL) return;
    if (g_hLog != NULL) {
        MultiByteToWideChar(CP_UTF8, 0, msgUtf8, -1, w, 2048);
        w[2047] = L'\0';
        GuiLogLine(w);
    } else {
        PrintU8(msgUtf8);
        fputc('\n', stdout);
        fflush(stdout);
    }
}

// ==================================================================
// 服务器 / 麦克风池（GUI 与 CLI 共用）
// ==================================================================

static std::shared_ptr<UsbipMicServer>                    g_server;
static std::vector<std::shared_ptr<vcam::UsbipMicDevice>> g_mics;
static std::mutex g_poolMx;   // 音量回调在服务器线程触发，池销毁需要同步

/* GUI 控件 ID（SetupAudioSource 回填参数要用，故提前定义） */
#define IDC_PORT_EDIT      1001
#define IDC_COUNT_EDIT     1002
#define IDC_RATE_EDIT      1003
#define IDC_CH_EDIT        1004
#define IDC_HZ_EDIT        1005
#define IDC_NAME_EDIT      1006
#define IDC_FILE_EDIT      1007
#define IDC_BROWSE_BTN     1008
#define IDC_START_BTN      1009
#define IDC_STOP_BTN       1010
#define IDC_STATUS_STATIC  1011
#define IDC_LOG_EDIT       1012

struct MicSetup {
    uint16_t port = 3240;
    int      count = 1;
    uint32_t rate = 48000;
    int      channels = 2;
    int      tone = 440;             // 无文件音源时的合成正弦频率（0 = 静音）
    std::string nameUtf8;            // 空 = 默认名
    std::string audioFileUtf8;       // 非空 = 音频文件音源（库内解码循环）
    // 等时 IN 端点 bmAttributes（对比实验用：0x05 异步 / 0x07 本地同款 / 0x0D 同步）
    uint8_t  epAttr = 0x05;
};

// ------------------------------------------------------------------
// 音源文件统一处理（GUI 浏览与 CLI --wav 共用）：
//   UsbipMicDevice::probeAudioFile 只开容器读音轨信息（库内 ffmpeg），
//   按文件回填【声道】——设备与文件一致就不用重采样。
// 【采样率不跟着文件走，设备统一 48000】实测：设备声明 44100Hz 时
//   usbaudio.sys 建不出采集引脚（ffmpeg 报 "Could not find output pin"）→ 无声；
//   44.1k 与 USB 的 1ms 帧不整除，UAC1+HS 下建流不稳。设备固定 48000（USB 音频
//   的事实标准），文件由库内 swr 重采样到 48k —— 音质损失可忽略、链路最稳。
// 返回 false = 读不出音轨（调用方回退合成音）。
// ------------------------------------------------------------------
static bool SetupAudioSource(HWND hwnd, const wchar_t* wpath, MicSetup& s,
                             bool backfill, void (*logLine)(const WCHAR*))
{
    s.audioFileUtf8.clear();

    const std::string u8 = WideToUtf8(wpath);
    int rate = 0, ch = 0, bits = 0;
    if (!vcam::UsbipMicDevice::probeAudioFile(u8, &rate, &ch, &bits)) {
        if (logLine)
            logLine(L"读不出该文件的音轨参数（需要含音轨的音频/视频文件），保持当前设置");
        return false;
    }

    s.audioFileUtf8 = u8;
    if (backfill && hwnd) {
        if (ch >= 1 && ch <= 2)
            SetDlgItemInt(hwnd, IDC_CH_EDIT, ch, FALSE);
    }
    if (logLine) {
        WCHAR msg[320];
        if (rate == 48000) {
            _snwprintf_s(msg, 320, _TRUNCATE,
                         L"已按文件参数填写：音轨 48000Hz / %dch（位深 %dbit，传输固定 16bit）",
                         ch, bits);
        } else {
            _snwprintf_s(msg, 320, _TRUNCATE,
                         L"音轨为 %dHz / %dch（位深 %dbit）——设备固定 48000Hz，"
                         L"库内重采样播放（44100 等非整除率声明会导致主机建不出采集引脚）",
                         rate, ch, bits);
        }
        logLine(msg);
    }
    return true;
}

// 起 N 台麦克风（音源/回调注册）。返回失败台数（0 = 全部成功）。
static int StartPool(const MicSetup& sIn, void (*logLine)(const WCHAR*))
{
    MicSetup s = sIn;
    /* 【采样率只允许能整除 1ms 的值】44100/22050 等与 USB 的 1ms 帧不整除：
     * 设备这样声明时 usbaudio.sys 建不出采集引脚（实测 ffmpeg 报
     * "Could not find output pin" → 无声）。统一钳到 48000，文件由库内重采样。 */
    if (s.rate == 0) s.rate = 48000;
    if (s.rate % 1000u != 0) {
        WCHAR msg[192];
        _snwprintf_s(msg, 192, _TRUNCATE,
                     L"采样率 %uHz 在 UAC1+HS 下建流不稳（需整除 1ms），改用 48000Hz",
                     (unsigned)s.rate);
        logLine(msg);
        s.rate = 48000;
    }

    auto server = std::make_shared<UsbipMicServer>(s.port);

    for (int i = 0; i < s.count; i++) {
        auto mic = std::make_shared<vcam::UsbipMicDevice>(server);
        mic->setEpAttributes(s.epAttr);   // 对比实验入口（默认 0x05）
        CamConfig cfg;
        cfg.name = s.nameUtf8.empty() ? "VCam Net Microphone" : s.nameUtf8;
        cfg.audioRate = (int)s.rate;
        cfg.audioChannels = s.channels;
        cfg.micToneHz = s.tone;
        if (!mic->start(cfg)) {
            WCHAR msg[160];
            _snwprintf_s(msg, 160, _TRUNCATE, L"麦克风 %d 注册失败", i + 1);
            logLine(msg);
            return s.count - i;
        }
        // 音量回调：主机拖系统音量滑块 / 静音时打印（在服务器客户端线程触发）
        {
            mic->setMicVolumeCallback([i, logLine](int percent) {
                WCHAR msg[160];
                _snwprintf_s(msg, 160, _TRUNCATE, L"mic%d 主机改了音量 -> %d%%",
                             i + 1, percent);
                logLine(msg);
            });
        }
        // 音源：音频文件（库内 ffmpeg 解码 + 循环）——【开播时才真正打开】
        if (!s.audioFileUtf8.empty()) {
            if (!mic->setAudioFile(s.audioFileUtf8)) {
                WCHAR msg[192];
                _snwprintf_s(msg, 192, _TRUNCATE,
                             L"警告：mic%d 的音源文件路径无效，仍用合成音", i + 1);
                logLine(msg);
            } else {
                WCHAR msg[192];
                _snwprintf_s(msg, 192, _TRUNCATE,
                             L"mic%d 音源 = 音频文件（%uHz / %dch；开播才打开、关播即关闭）",
                             i + 1, (unsigned)s.rate, s.channels);
                logLine(msg);
            }
        }
        g_mics.push_back(mic);
    }

    if (!server->start([](const std::string& msg) {
            WCHAR w[512];
            MultiByteToWideChar(CP_UTF8, 0, msg.c_str(), -1, w, 512);
            w[511] = L'\0';
            if (g_hLog != NULL) GuiLogLine(w);
            else { PrintU8(msg.c_str()); fputc('\n', stdout); fflush(stdout); }
        })) {
        logLine(L"服务器启动失败（端口被占用？）");
        g_mics.clear();
        return s.count;
    }
    g_server = server;
    return 0;
}

static void StopPool()
{
    std::lock_guard<std::mutex> lk(g_poolMx);
    if (g_server) {
        // 1) 先撤销所有音源：客户端线程最多把"手头这一次 pull"跑完（毫秒级），
        //    之后的 URB 直接补静音 —— 不再依赖麦克风/音源对象。
        for (auto& m : g_mics)
            m->detachAudioSource();
        // 2) 停服务器：关掉所有客户端连接并等客户端线程退出。此后无人再引用
        //    服务器池里的设备/流状态。【顺序不能反】—— 先摘设备的话，客户端
        //    线程可能正拿着 MicStream 的裸引用做 ISO 回填（use-after-free）。
        g_server->stop();
    }
    // 3) 现在摘设备是安全的
    for (auto& m : g_mics)
        m->stop();
    g_mics.clear();
    if (g_server)
        g_server.reset();
}

// ==================================================================
// CLI
// ==================================================================

static void CliAttachConsole(void)
{
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        freopen("CONOUT$", "wb", stdout);
        freopen("CONOUT$", "wb", stderr);
        freopen("CONIN$",  "rb", stdin);
    }
}

static void CliUsage(void)
{
    PrintfU8("UsbipMicApp —— 网络麦克风(USB/IP + UAC1) 测试程序\n"
             "  不带参数运行 = 打开图形界面\n"
             "  --port N     监听端口（默认 3240，USB/IP 标准端口）\n"
             "  --count N    麦克风台数（默认 1，最多 16；busid 依次 1-1、1-2...）\n"
             "  --rate N     采样率（默认 48000；给了 --wav 且未显式指定时用文件的）\n"
             "  --ch N       声道数 1/2（默认 2；给了 --wav 且未显式指定时用文件的）\n"
             "  --tone N     无文件音源时的合成音频率 Hz（默认 440；0 = 静音）\n"
             "  --name S     设备名\n"
             "  --wav PATH   音源文件：wav/mp3/aac/flac/mkv…（库内解码、循环播放）\n"
             "  --log PATH   输出同时写一份 UTF-8 日志文件（无控制台/重定向时用）\n"
             "  --epattr N   等时 IN 端点 bmAttributes（默认 0x05；可试 0x07 / 0x0D）\n");
}

static int CliMain(int argc, wchar_t** argv)
{
    MicSetup s;
    bool rateSet = false, chSet = false;
    const wchar_t* logPath = NULL;

    auto eq = [](const wchar_t* a, const wchar_t* b) { return _wcsicmp(a, b) == 0; };
    for (int i = 1; i < argc; i++) {
        if (eq(argv[i], L"--port") && i + 1 < argc)        s.port = (uint16_t)_wtoi(argv[++i]);
        else if (eq(argv[i], L"--count") && i + 1 < argc)  s.count = _wtoi(argv[++i]);
        else if (eq(argv[i], L"--rate") && i + 1 < argc) { s.rate = (uint32_t)_wtoi(argv[++i]); rateSet = true; }
        else if (eq(argv[i], L"--ch") && i + 1 < argc)   { s.channels = _wtoi(argv[++i]); chSet = true; }
        else if (eq(argv[i], L"--tone") && i + 1 < argc)   s.tone = _wtoi(argv[++i]);
        else if (eq(argv[i], L"--name") && i + 1 < argc)   s.nameUtf8 = WideToUtf8(argv[++i]);
        else if (eq(argv[i], L"--log") && i + 1 < argc)    logPath = argv[++i];
        else if (eq(argv[i], L"--epattr") && i + 1 < argc) s.epAttr = (uint8_t)wcstol(argv[++i], NULL, 0);
        else if (eq(argv[i], L"--wav") && i + 1 < argc) {
            // 音源文件：wav/mp3/aac/flac/mkv…（库内解码）。
            // 采样率不跟文件走（设备固定 48000，见 SetupAudioSource 说明），
            // 只在未显式指定时按文件回填【声道】。
            if (!SetupAudioSource(NULL, argv[++i], s, false, nullptr)) {
                PrintfU8("打开音源文件失败（需要含音轨的音频/视频文件）\n");
                return 1;
            }
            int ch = 0;
            if (!chSet) {
                vcam::UsbipMicDevice::probeAudioFile(s.audioFileUtf8, NULL, &ch, NULL);
                if (ch > 0 && ch <= 2) s.channels = ch;
            }
        }
        else if (eq(argv[i], L"--?") || eq(argv[i], L"-h") || eq(argv[i], L"--help")) {
            CliUsage();
            return 0;
        }
        else {
            PrintfU8("未知参数，--? 看帮助\n");
            return 1;
        }
    }
    if (s.count < 1)  s.count = 1;
    if (s.count > 16) s.count = 16;

    if (logPath) {
        g_cliLog = _wfopen(logPath, L"wb");
        if (g_cliLog) {
            const unsigned char bom[3] = { 0xEF, 0xBB, 0xBF };   // UTF-8 BOM
            fwrite(bom, 1, 3, g_cliLog);
            fflush(g_cliLog);
        }
    }

    PrintfU8("启动: %d 台麦克风, %uHz / %dch, 音源 = %s\n",
             s.count, (unsigned)s.rate, s.channels,
             !s.audioFileUtf8.empty() ? "音频文件"
                                      : (s.tone > 0 ? "合成正弦" : "静音"));

    if (StartPool(s, [](const WCHAR* msg) {
            PrintW(msg);
            fputc('\n', stdout);
            fflush(stdout);
        }) != 0) {
        PrintfU8("启动失败\n");
        return 1;
    }

    PrintfU8("\n客户端挂载（配套工具是 C:\\Program Files\\USBip\\usbip.exe）：\n");
    for (int i = 0; i < s.count; i++)
        PrintfU8("  usbip attach -r <本机IP> -b 1-%d      (mic%d)\n", i + 1, i + 1);
    PrintfU8("回车键退出（期间每 5 秒打印一次状态）。\n\n");

    // 状态打印（每 5 秒）：谁 attach 了、谁在播放；按回车退出
    for (;;) {
        while (!_kbhit()) {
            for (size_t i = 0; i < g_mics.size(); i++) {
                const auto& m = g_mics[i];
                PrintfU8("mic%zu attach=%d streaming=%d volume=%d%% muted=%d\n",
                         i + 1, m->clientConnected() ? 1 : 0, m->streaming() ? 1 : 0,
                         m->volumePercent(), m->muted() ? 1 : 0);
            }
            Sleep(5000);
        }
        if (_getch() == 13)   // 回车 = 退出；其它键忽略
            break;
    }

    PrintfU8("退出中...\n");
    StopPool();
    return 0;
}

// ==================================================================
// GUI
// ==================================================================

static HWND MkCtl(HWND parent, const wchar_t* cls, const wchar_t* text,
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
    of.lpstrFilter = L"音频/视频文件\0*.wav;*.mp3;*.aac;*.flac;*.m4a;*.ogg;*.mkv;*.mp4;*.avi;*.ts\0所有文件\0*.*\0";
    of.nFilterIndex = 1;
    of.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
    if (!GetOpenFileNameW(&of)) return;

    SetDlgItemTextW(hwnd, IDC_FILE_EDIT, path);

    /* 【选完文件自动填参数】按文件的音轨采样率/声道回填 —— 设备与文件一致
     * 就不用重采样，音质最保真。 */
    MicSetup tmp;
    SetupAudioSource(hwnd, path, tmp, true, &GuiLogLine);
}

static void OnStart(HWND hwnd)
{
    if (g_server) {
        GuiLogLine(L"服务器已在运行（先点“停止”）");
        return;
    }

    MicSetup s;
    s.port     = (uint16_t)GetInt(hwnd, IDC_PORT_EDIT, 3240);
    s.count    = GetInt(hwnd, IDC_COUNT_EDIT, 1);
    s.rate     = (uint32_t)GetInt(hwnd, IDC_RATE_EDIT, 48000);
    s.channels = GetInt(hwnd, IDC_CH_EDIT, 2);
    s.tone     = GetInt(hwnd, IDC_HZ_EDIT, 440);

    if (s.count < 1)  s.count = 1;
    if (s.count > 16) s.count = 16;
    if (s.rate == 0)     s.rate = 48000;
    if (s.channels <= 0) s.channels = 2;
    if (s.channels > 2)  s.channels = 2;

    {
        wchar_t name[128] = { 0 };
        GetDlgItemTextW(hwnd, IDC_NAME_EDIT, name, 128);
        s.nameUtf8 = WideToUtf8(name);
    }
    {
        wchar_t file[MAX_PATH] = { 0 };
        GetDlgItemTextW(hwnd, IDC_FILE_EDIT, file, MAX_PATH);
        if (file[0] != L'\0') {
            // 统一处理：探测音轨并记住文件；读不出就回退合成音继续启动
            if (!SetupAudioSource(hwnd, file, s, false, &GuiLogLine))
                GuiLogLine(L"警告：仍用合成音");
        }
    }

    const int failed = StartPool(s, &GuiLogLine);
    if (!g_server) {
        GuiLogLine(L"启动失败");
        return;
    }

    WCHAR msg[256];
    _snwprintf_s(msg, 256, _TRUNCATE,
                 L"已启动：%d 台麦克风（%uHz / %dch），音源 = %s。客户端：usbip attach -r <本机IP> -b 1-1",
                 s.count, (unsigned)s.rate, s.channels,
                 !s.audioFileUtf8.empty() ? L"音频文件"
                                          : (s.tone > 0 ? L"合成正弦" : L"静音"));
    GuiLogLine(msg);
    if (failed > 0)
        GuiLogLine(L"警告：部分麦克风注册失败，见日志");
    GuiLogLine(L"录音时请在录音机里选「麦克风 (VCam Net Microphone)」（别选物理麦克风）；"
               L"状态栏“数据=”不动说明主机没在取数据");

    EnableWindow(GetDlgItem(hwnd, IDC_START_BTN), FALSE);
    EnableWindow(GetDlgItem(hwnd, IDC_STOP_BTN), TRUE);
    SetTimer(hwnd, 1, 2000, NULL);   // 状态行每 2 秒刷新
}

static void OnStop(HWND hwnd)
{
    if (!g_server) {
        GuiLogLine(L"服务器未在运行");
        return;
    }
    KillTimer(hwnd, 1);
    StopPool();
    SetDlgItemTextW(hwnd, IDC_STATUS_STATIC, L"已停止");
    EnableWindow(GetDlgItem(hwnd, IDC_START_BTN), TRUE);
    EnableWindow(GetDlgItem(hwnd, IDC_STOP_BTN), FALSE);
    GuiLogLine(L"已停止（麦克风已从服务器池摘除）");
}

static void UpdateStatusLine(HWND hwnd)
{
    if (!g_server) return;
    std::lock_guard<std::mutex> lk(g_poolMx);
    WCHAR st[512];
    size_t off = 0;
    st[0] = L'\0';
    for (size_t i = 0; i < g_mics.size(); i++) {
        const auto& m = g_mics[i];
        uint64_t bytes = 0, urbs = 0;
        m->isoStats(&bytes, &urbs);   // 诊断：数据流累计量（不动 = 没在取数）
        int used = _snwprintf_s(st + off, 512 - off, _TRUNCATE,
                                L"mic%zu: attach=%d 播放=%d 音量=%d%% 数据=%.1fMB%s",
                                i + 1,
                                m->clientConnected() ? 1 : 0,
                                m->streaming() ? 1 : 0,
                                m->volumePercent(),
                                (double)bytes / (1024.0 * 1024.0),
                                m->muted() ? L" [静音]" : L"");
        if (used < 0) break;
        off += (size_t)used;
        if (i + 1 < g_mics.size() && off < 500) {
            _snwprintf_s(st + off, 512 - off, _TRUNCATE, L"    ");
            off += 4;
        }
    }
    if (off == 0)
        _snwprintf_s(st, 512, _TRUNCATE, L"运行中（无麦克风）");
    SetDlgItemTextW(hwnd, IDC_STATUS_STATIC, st);
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_APP_LOG:
        /* 服务器线程投递来的日志（堆拷贝），追加后释放 */
        if (lp) {
            AppendLogLine((const WCHAR*)lp);
            HeapFree(GetProcessHeap(), 0, (LPVOID)lp);
        }
        return 0;

    case WM_CREATE:
        g_hWnd = hwnd;
        MkCtl(hwnd, L"STATIC", L"端口", 0, 20, 24, 34, 18, -1);
        MkCtl(hwnd, L"EDIT",   L"3240", WS_BORDER, 56, 20, 52, 21, IDC_PORT_EDIT);
        MkCtl(hwnd, L"STATIC", L"台数", 0, 122, 24, 34, 18, -1);
        MkCtl(hwnd, L"EDIT",   L"1", WS_BORDER, 158, 20, 34, 21, IDC_COUNT_EDIT);
        MkCtl(hwnd, L"STATIC", L"采样率Hz", 0, 208, 24, 58, 18, -1);
        MkCtl(hwnd, L"EDIT",   L"48000", WS_BORDER, 266, 20, 58, 21, IDC_RATE_EDIT);
        MkCtl(hwnd, L"STATIC", L"声道", 0, 338, 24, 34, 18, -1);
        MkCtl(hwnd, L"EDIT",   L"2", WS_BORDER, 372, 20, 30, 21, IDC_CH_EDIT);
        MkCtl(hwnd, L"STATIC", L"正弦Hz", 0, 416, 24, 48, 18, -1);
        MkCtl(hwnd, L"EDIT",   L"440", WS_BORDER, 464, 20, 44, 21, IDC_HZ_EDIT);

        MkCtl(hwnd, L"STATIC", L"设备名(空=默认)", 0, 20, 56, 100, 18, -1);
        MkCtl(hwnd, L"EDIT",   L"", WS_BORDER, 124, 52, 384, 21, IDC_NAME_EDIT);

        MkCtl(hwnd, L"STATIC", L"音源文件(空=合成音)", 0, 20, 88, 118, 18, -1);
        MkCtl(hwnd, L"EDIT",   L"", WS_BORDER, 142, 84, 296, 21, IDC_FILE_EDIT);
        MkCtl(hwnd, L"BUTTON", L"浏览…", BS_PUSHBUTTON, 448, 82, 60, 24, IDC_BROWSE_BTN);

        MkCtl(hwnd, L"BUTTON", L"启动服务器", BS_PUSHBUTTON, 20, 118, 100, 28, IDC_START_BTN);
        MkCtl(hwnd, L"BUTTON", L"停止",       BS_PUSHBUTTON, 128, 118, 70, 28, IDC_STOP_BTN);
        MkCtl(hwnd, L"STATIC", L"未运行", WS_BORDER | SS_CENTERIMAGE | SS_PATHELLIPSIS,
               210, 120, 298, 24, IDC_STATUS_STATIC);
        EnableWindow(GetDlgItem(hwnd, IDC_STOP_BTN), FALSE);

        g_hLog = MkCtl(hwnd, L"EDIT", L"",
                       WS_BORDER | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL,
                       10, 158, 508, 262, IDC_LOG_EDIT);
        GuiLogLine(L"就绪：填参数后点“启动服务器”；客户端用 usbip attach 挂载，日志与状态显示在这里。");
        return 0;

    case WM_TIMER:
        if (wp == 1)
            UpdateStatusLine(hwnd);
        return 0;

    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDC_BROWSE_BTN: OnBrowse(hwnd); return 0;
        case IDC_START_BTN:  OnStart(hwnd);  return 0;
        case IDC_STOP_BTN:   OnStop(hwnd);   return 0;
        }
        return 0;

    case WM_DESTROY:
        g_hLog = NULL;            // 先停日志投递（服务器线程此后不再 Post）
        g_hWnd = NULL;
        KillTimer(hwnd, 1);
        StopPool();               // 关窗口 = 停服务器、摘掉所有麦克风
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static int GuiMain(HINSTANCE inst, int nShow)
{
    WNDCLASSW wc;
    HWND      hwnd;
    RECT      rc = { 0, 0, 528, 430 };
    MSG       msg;

    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = inst;
    wc.hCursor       = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"VCamUsbipMicAppWnd";
    if (!RegisterClassW(&wc)) return 1;
    g_mainTid = GetCurrentThreadId();   // 日志投递按线程区分（GUI 线程直写）

    AdjustWindowRect(&rc, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE);
    hwnd = CreateWindowW(L"VCamUsbipMicAppWnd", L"USB/IP 网络麦克风",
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

// ==================================================================
// 入口
// ==================================================================

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmdLine, int nShow)
{
    int argc = 0, rc;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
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
