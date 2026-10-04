/* CompositeApp.cpp —— 复合设备媒体源测试程序（GUI + CLI）
 *
 * 运行形态（Win GUI 子系统，manifest 请求管理员）：
 *   双击运行   → GUI 窗口：参数输入 + 开始/停止 + 日志
 *   带参数运行 → CLI 模式（保留原命令行用法）
 *
 * CLI 用法：
 *   CompositeApp <video-file> [w=1920] [h=1080] [fps=30] [uvc=h264|h265|yuy2]
 *                [rate=48000] [ch=2] [seconds=60] [cam=名字] [mic=名字]
 *                [usb=2|3] [uvcv=1.5|1.1|1.0]
 *   usb  = USB 总线版本（2.0 / 3.0）；uvcv = 描述符 UVC 版本。GUI 里同样有这两项。
 *
 * 与 MicApp 同一套路：
 *   摄像头与推流都由【复合库】负责（composite_attach_camera / start_push），
 *   麦克风自己挂（VCamMicAdd），PCM 回调从 composite_get_audio 取 ——
 *   两边吃的是【同一个复合源】，因此音视频同源同步。
 *
 * 音视频同源（一个文件、一个解码循环）+ 复合库内部的推流同步（主时钟 = 音频已播
 * 位置、开麦裁剪对齐、关麦锚点、接入窗口、开播复位），与 FilterGraph 的
 * VideoFileSource 完全一致。
 */
#include <windows.h>
#include <shellapi.h>
#include <commdlg.h>
#include <stdio.h>
#include <string>
#include <vector>
#include <chrono>
#include <thread>
#include <atomic>

#include "vcam_audio.h"          /* 虚拟麦克风（VCamMicAdd / SetPcmProvider） */
#include "composite_source.h"    /* 复合库（设备挂载 + 推流都在它里面，不再直接用 camera 库） */

/* 探测视频文件参数（宽/高/帧率/采样率/声道/编码），供"选文件后自动填参数"用。
 * 与库内一致走 FFmpeg 7：声道取 codecpar->ch_layout.nb_channels。 */
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
}

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "comdlg32.lib")

/* ---------------- 全局状态 ---------------- */

static composite_source_t* g_src = nullptr;
static ULONG g_micPort = 0;
static std::atomic<bool> g_stop{ false };      /* 通知"等待线程"结束（推流在库内） */
static std::atomic<bool> g_pushing{ false };   /* 推流中（按钮互锁用） */
static std::thread g_th;

/* 注：主机开流判断 / 接入窗口 / 推帧背压都在【复合库】里（composite_start_push），
 * 与 FilterGraph 的 UvcSink::Loop 同一位置 —— 这些决定音画同步，不该由调用方
 * 各写一套，详见 SDK 头 composite_attach_camera 的说明。 */

/* ---------------- 端口分配（本程序内，策略同后台的 vcam_port_pool） ----------------
 *
 * 【不能再一股脑传 Port=0】驱动对 Port=0 的处理是"挑最小的、当前设备列表里没人
 * 用的口号"（BusDriver\app_device.cpp 的 VCamAppIoctlAttach），它不记历史 ——
 * 设备 REMOVE 之后驱动立刻认为该口可用，而 PnP 还在收尾，于是自动分配正好复用刚
 * 释放的那个口，新设备起不来（Code10）。本程序反复"开始/停止"时必现。
 *
 * 所以这里自己维护"本进程已占用"的位图 + 环形游标（卸载后游标不回退）：
 * 下次挂载从游标处往后找，不会马上选中刚释放的口。
 * 位图只管本进程；跨进程撞口靠"换口重试"化解（驱动才是全局仲裁者，
 * 撞上时它回 0xC0000035 端口占用）。
 */
static unsigned g_portBusy   = 0;      /* bit(n-1)=1：口号 n 已被本进程占用 */
static int      g_portCursor = 1;      /* 环形游标（1..16，卸载后不回退） */
static int      g_camPort    = 0;      /* 当前摄像头实端口（0 = 未挂载） */

/* 取下一个"本进程未占用"的口号（不标记占用）。16 口全占用返回 0。 */
static int PortTakeNext(void)
{
    for (int i = 0; i < 16; ++i) {
        const int p = g_portCursor;
        g_portCursor = (g_portCursor % 16) + 1;
        if ((g_portBusy & (1u << (p - 1))) == 0) return p;
    }
    return 0;
}

static void PortMarkBusy(int p)
{
    if (p < 1 || p > 16) return;
    g_portBusy |= (1u << (p - 1));
    g_portCursor = (p % 16) + 1;
}

static void PortRelease(int p)
{
    if (p < 1 || p > 16) return;
    g_portBusy &= ~(1u << (p - 1));
}

/* 挂摄像头：挑口 + 撞口换口重试。返回 0 成功（*outPort 收实端口），否则返回失败码。 */
static int AttachCameraEx(int w, int h, int fps, const wchar_t* name,
                          int usb3, int uvcVer, int* outPort)
{
    int lastRc = -1;
    for (int i = 0; i < 16; ++i) {
        const int p = PortTakeNext();
        if (p == 0) break;                       /* 本进程 16 口全占用 */

        COMP_CAM_DESC cd{};
        cd.Name  = name;
        cd.Width = w; cd.Height = h; cd.Fps = fps;
        /* USB 与 UVC 版本一律按调用方显式给的值（不再按宽度猜 USB3）：
         * Usb3 决定 bcdUSB 与带宽档位，UvcVersion 决定描述符 VC Header 的 bcdUVC
         * （0 = 库内默认 1.5，100/110/150 对应 UVC 1.0 / 1.1 / 1.5）。 */
        cd.Usb3       = usb3;
        cd.UvcVersion = uvcVer;
        cd.Port  = p;                            /* 指名要这一口，不用驱动的自动分配 */
        int real = 0;
        const int rc = composite_attach_camera(g_src, &cd, &real);
        if (rc == 0 && real != 0) {
            PortMarkBusy(real);
            if (outPort) *outPort = real;
            return 0;
        }
        lastRc = rc;
        if ((unsigned long)rc != 0xC0000035UL)   /* 非"端口占用"：换口也没意义 */
            break;
    }
    return (lastRc != 0) ? lastRc : -1;
}

/* 挂麦克风：挑一个【与摄像头不同】的口 + 撞口换口重试。返回 0 成功。 */
static LONG AddMicEx(int sampleRate, int channels, const wchar_t* name,
                     int camPort, ULONG* outPort)
{
    LONG lastRc = -1;
    for (int i = 0; i < 16; ++i) {
        const int p = PortTakeNext();
        if (p == 0) break;
        if (p == camPort) continue;              /* 音视频是两台设备，不能同口 */

        VCAM_MIC_DESC md{};
        md.Port       = (ULONG)p;
        md.SampleRate = (ULONG)sampleRate;
        md.Channels   = (ULONG)channels;
        md.Bits       = 16;
        md.IsoMode    = VCAM_MIC_ISO_PUSH;       /* 库内按 1ms 节拍取数 */
        md.ToneHz     = 0;                       /* 0 = 由 PcmProvider 供真实内容 */
        md.Name       = name;

        ULONG real = 0;
        const LONG rc = VCamMicAdd(&md, &real);
        if (rc == 0 && real != 0) {
            PortMarkBusy((int)real);
            if (outPort) *outPort = real;
            return 0;
        }
        lastRc = rc;
        if ((unsigned long)rc != 0xC0000035UL)
            break;
    }
    return (lastRc != 0) ? lastRc : (LONG)0xC0000001;
}

/* 麦克风取数回调：直接从复合源取 PCM（麦克风库是拉取模型，正好对上）
 * 签名见 vcam_audio.h：int (CALLBACK *)(void* ctx, unsigned char* dst, int bytes) */
static int CALLBACK MicPcmFn(void* ctx, unsigned char* dst, int bytes)
{
    (void)ctx;
    if (g_src == nullptr || dst == nullptr || bytes <= 0) return 0;
    return composite_get_audio(g_src, dst, bytes);
}

/* 清理顺序很重要：先摘麦克风（停止它的取数回调），再摘摄像头，最后才关源。
 * 反过来的话麦克风回调可能在源已关闭后仍被调用（悬空 g_src）。 */
static void StopAll(void)
{
    /* 先摘麦克风（停止它的取数回调），再摘摄像头（由库 detach），最后关源。
     * 端口位在设备摘掉【之后】才归还（先归还的话，下一次挂载可能立刻复用同一个
     * 口号，而它还在 PnP 收尾期 → Code10）。 */
    if (g_micPort) { VCamMicRemove(g_micPort); PortRelease((int)g_micPort); g_micPort = 0; }
    if (g_src) {
        composite_detach_camera(g_src);
        composite_stop(g_src); composite_close(g_src); g_src = nullptr;
    }
    if (g_camPort) { PortRelease(g_camPort); g_camPort = 0; }
}

/* ---------------- 日志（GUI 线程与工作线程共用） ---------------- */

#define WM_APP_LOG     (WM_APP + 1)
#define WM_APP_DONE    (WM_APP + 2)

static HWND  g_hMain = nullptr;
static HWND  g_hLog  = nullptr;
static DWORD g_uiThreadId = 0;

static void AppendLog(const wchar_t* text)
{
    if (g_hLog == nullptr) return;
    DWORD len = (DWORD)GetWindowTextLengthW(g_hLog);
    SendMessageW(g_hLog, EM_SETSEL, (WPARAM)len, (LPARAM)len);
    SendMessageW(g_hLog, EM_REPLACESEL, FALSE, (LPARAM)text);
}

/* 已格式化好的一行：GUI 有日志框就追加，否则落 stdout（CLI） */
static void LogText(const wchar_t* text)
{
    if (g_hLog != nullptr) {
        wchar_t line[1100];
        _snwprintf_s(line, _countof(line), _TRUNCATE,
                     L"[%02lu:%02lu:%02lu] %ls\r\n",
                     (GetTickCount() / 3600000) % 24, (GetTickCount() / 60000) % 60,
                     (GetTickCount() / 1000) % 60, text);
        AppendLog(line);
    } else {
        wprintf(L"%ls\n", text);
    }
}

/* 变参日志：工作线程用 PostMessage（绝不用 SendMessage —— 主线程若正在等待该
 * 线程结束就会互相死等），GUI 线程直接追加，CLI 模式落到 stdout。 */
static void Log(const wchar_t* fmt, ...)
{
    wchar_t buf[1024];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);

    if (g_hMain != nullptr && GetCurrentThreadId() != g_uiThreadId) {
        wchar_t* copy = _wcsdup(buf);
        if (copy) PostMessageW(g_hMain, WM_APP_LOG, 0, (LPARAM)copy);
        return;
    }
    LogText(buf);
}

struct Params {
    std::wstring file;
    std::wstring camName;
    std::wstring micName;
    int w = 1920, h = 1080, fps = 30;
    int fmt = COMP_VF_H264;
    int rate = 48000, ch = 2;
    int secs = 0;                 /* 0 = 不限时，直到点"停止" */
    /* 设备描述符版本：USB 总线版本决定 bcdUSB 与带宽档位；UVC 版本决定 VC Header
     * 的 bcdUVC。两者都必须【显式配置】—— 以前 Usb3 是按宽度猜（w>=3000 才算
     * USB3），UVC 版本根本没得选。与后台的 usbVersion / uvcVersion 对齐。 */
    int usb3   = 0;               /* 0 = USB2.0 HS，1 = USB3.0 SS */
    int uvcVer = 150;             /* 150 / 110 / 100（UVC 1.5 / 1.1 / 1.0） */
};

/* 推流主循环。与 FilterGraph 的 UvcSink::Loop 一一对应，三件事缺一不可 ——
 * 缺任何一件都会让音画错开（FilterGraph 同步、本程序不同步的差别全在这里）：
 *
 *  ① 主机没开流就【不取帧、不推】
 *     否则帧堆在驱动的 pending 缓冲里，播放器一打开先把这堆旧帧收完 → 画面
 *     凭空落后"积压深度 × 帧间隔"；同时源侧会误以为画面一直在走，开播时音频
 *     不再等画面（源内 FillAudio 的接入窗口判定失效）。
 *  ② 接入窗口：首帧必须关键帧，并重复推同一个 IDR 300ms
 *     播放器可能在 GOP 中间接入，拿到 P 帧解不出图；从接入到下一个 IDR 这段时间
 *     音频照常走而画面没出来 → 画面落后声音将近一个 GOP（MJPEG 每帧独立所以看
 *     不出来，264/265 直通必现）。
 *  ③ 推帧带背压重试（驱动 pending 满 = ERROR_BUSY 170）
 *     直接丢弃会让压缩流断参考链（花屏），且要一路等到下一个 IDR 才恢复。 */

/* UTF-16 -> UTF-8（复合库 / FFmpeg 的接口都是 UTF-8） */
static std::string Utf8From(const std::wstring& ws)
{
    int nb = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), (int)ws.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t)(nb > 0 ? nb : 0) + 1, '\0');
    if (nb > 0) WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), (int)ws.size(), &s[0], nb, nullptr, nullptr);
    s.resize((size_t)(nb > 0 ? nb : 0));
    return s;
}

/* ---------------- 日志（GUI 线程与工作线程共用） ---------------- */

#define WM_APP_LOG     (WM_APP + 1)
#define WM_APP_DONE    (WM_APP + 2)

/* ---------------- CLI 模式 ---------------- */

/* GUI 子系统拿父控制台输出（从管理员 cmd 启动时 AttachConsole 成功） */
static BOOL CliAttachConsole(void)
{
    if (!AttachConsole(ATTACH_PARENT_PROCESS)) return FALSE;
    freopen("CONOUT$", "w", stdout);
    freopen("CONOUT$", "w", stderr);
    return TRUE;
}

static int CliMain(int argc, wchar_t** argv)
{
    if (argc < 2) {
        wprintf(L"usage: CompositeApp <video-file> [w=1920] [h=1080] [fps=30] "
                L"[uvc=h264|h265|mjpeg|yuy2] [rate=48000] [ch=2] [seconds=60]\n"
                L"       [usb=2|3] [uvcv=1.5|1.1|1.0] [cam=名字] [mic=名字]\n"
                L"       uvc = 输出格式；uvcv = 描述符 UVC 版本（帧基格式 H.264/H.265 在 1.0/1.1 下也可用）\n");
        return 1;
    }

    std::wstring all;
    for (int i = 2; i < argc; ++i) { all += argv[i]; all += L','; }
    auto Arg = [&](const wchar_t* key, const wchar_t* def) -> std::wstring {
        std::wstring k = key; k += L"=";
        auto pos = all.find(k);
        if (pos == std::wstring::npos) return def;
        auto end = all.find(L',', pos);
        return all.substr(pos + k.size(), (end == std::wstring::npos ? all.size() : end) - pos - k.size());
    };

    std::wstring file = argv[1];
    int  w    = _wtoi(Arg(L"w",   L"1920").c_str());
    int  h    = _wtoi(Arg(L"h",   L"1080").c_str());
    int  fps  = _wtoi(Arg(L"fps", L"30").c_str());
    int  rate = _wtoi(Arg(L"rate", L"48000").c_str());
    int  ch   = _wtoi(Arg(L"ch",  L"2").c_str());
    int  secs = _wtoi(Arg(L"seconds", L"60").c_str());
    /* 设备描述符版本：usb=2|3（USB 2.0 / 3.0）、uvcv=1.5|1.1|1.0（UVC 版本）。
     * 注意 uvc= 是【输出格式】（h264/h265/mjpeg/yuy2），别与 uvcv 混。 */
    const int usb3 = (Arg(L"usb", L"2") == L"3") ? 1 : 0;
    const std::wstring uvcv = Arg(L"uvcv", L"1.5");
    const int uvcVer = (uvcv == L"1.0") ? 100 : ((uvcv == L"1.1") ? 110 : 150);
    std::wstring uvc = Arg(L"uvc", L"h264");
    std::wstring camName = Arg(L"cam", L"复合测试摄像头");
    std::wstring micName = Arg(L"mic", L"复合测试麦克风");

    int fmt = COMP_VF_H264;
    if      (uvc == L"h265")  fmt = COMP_VF_H265;
    else if (uvc == L"mjpeg") fmt = COMP_VF_MJPEG;
    else if (uvc == L"yuy2")  fmt = COMP_VF_YUY2;

    std::string path = Utf8From(file);

    /* ---- 打开复合源 ---- */
    g_src = composite_open(path.c_str());
    if (g_src == nullptr) { wprintf(L"[ERR] composite_open failed: %ls\n", file.c_str()); return 1; }
    composite_set_video_out(g_src, w, h, fps, fmt);
    composite_set_audio_out(g_src, rate, ch);
    if (composite_start(g_src) != 1) { wprintf(L"[ERR] composite_start failed\n"); StopAll(); return 1; }
    wprintf(L"复合源已就绪: %ls  (%dx%d@%d, %ls, %dHz %dch) —— 打开摄像头才开始播\n",
            file.c_str(), w, h, fps, uvc.c_str(), rate, ch);

    /* ---- 挂摄像头（推流也由库负责：见 composite_attach_camera 的说明）----
     * 端口由本程序挑（挑口 + 撞口换口重试），不传 0 —— 原因见上面端口分配那一段。 */
    int camPort = 0;
    const int rc = AttachCameraEx(w, h, fps, camName.c_str(), usb3, uvcVer, &camPort);
    if (rc != 0 || camPort == 0) {
        wprintf(L"[ERR] attach_camera failed: 0x%08X\n", (unsigned)rc);
        StopAll();
        return 1;
    }
    g_camPort = camPort;
    wprintf(L"摄像头已挂载 port=%d 名称=%ls\n", camPort, camName.c_str());

    /* ---- 挂麦克风（挑一个与摄像头不同的口）---- */
    const LONG rm = AddMicEx(rate, ch, micName.c_str(), camPort, &g_micPort);
    if (rm != 0 || g_micPort == 0) {
        wprintf(L"[ERR] VCamMicAdd failed: 0x%08lX\n", (ULONG)rm);
        StopAll();
        return 1;
    }
    VCamMicSetPcmProvider(g_micPort, MicPcmFn, nullptr);
    wprintf(L"麦克风已挂载 port=%u 名称=%ls\n", g_micPort, micName.c_str());

    /* 推流由库内的线程跑（开流判断 / 接入窗口 / 背压都在库里），本程序只等时长 */
    if (composite_start_push(g_src) != 0) { wprintf(L"[ERR] start_push failed\n"); StopAll(); return 1; }
    wprintf(L"推流中（seconds=%d，Ctrl+C 退出）\n", secs);
    for (int acc = 0; acc < secs * 1000; acc += 200) Sleep(200);

    composite_stop_push(g_src);
    composite_detach_camera(g_src);
    StopAll();
    return 0;
}

/* ---------------- GUI 模式 ---------------- */

#define IDC_FILE_EDIT    1001
#define IDC_SEL_FILE     1002
#define IDC_W_EDIT       1003
#define IDC_H_EDIT       1004
#define IDC_FPS_EDIT     1005
#define IDC_FMT_CMB      1006
#define IDC_RATE_EDIT    1007
#define IDC_CH_EDIT      1008
#define IDC_CAM_EDIT     1009
#define IDC_MIC_EDIT     1010
#define IDC_SEC_EDIT     1011
#define IDC_START_BTN    1012
#define IDC_STOP_BTN     1013
#define IDC_STATUS       1014
#define IDC_LOG_EDIT     1015
#define IDC_USB2_RADIO   1016
#define IDC_USB3_RADIO   1017
#define IDC_UVCV_CMB     1018

/* 格式组合框：与 FilterGraph 的链路一致 ——
 *   H.264 / H.265：源是同名编码时【直通】（不解码，画质无损、CPU 最省）；
 *   MJPEG：由库内照搬的 MJPEG 编码滤镜从 YUY2 现场编码（FilterGraph 里也是滤镜做）；
 *   YUY2：解码后直接出。 */
static const wchar_t* const kFmtItems[] = { L"H.264", L"H.265", L"MJPEG", L"YUY2" };
static const int            kFmtCode[]  = { COMP_VF_H264, COMP_VF_H265, COMP_VF_MJPEG, COMP_VF_YUY2 };
#define FMT_ITEM_COUNT ((int)(sizeof(kFmtItems) / sizeof(kFmtItems[0])))

/* UVC 版本（描述符 bcdUVC）。与库里的取值一致：150 / 110 / 100。
 * 帧基格式（H.264 / H.265）与版本无关 —— 1.0 / 1.1 下实测同样可用。 */
static const wchar_t* const kUvcItems[] = { L"1.5（默认）", L"1.1", L"1.0" };
static const int            kUvcCode[]  = { 150, 110, 100 };
#define UVC_ITEM_COUNT ((int)(sizeof(kUvcItems) / sizeof(kUvcItems[0])))

static HWND MkCtl(HWND hParent, const wchar_t* cls, const wchar_t* text,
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

static std::wstring GetText(HWND hwnd, int id)
{
    wchar_t buf[MAX_PATH * 2] = { 0 };
    GetDlgItemTextW(hwnd, id, buf, (int)_countof(buf));
    return std::wstring(buf);
}

/* ---- 探测媒体文件：选完文件后把真实参数填进界面（省得手填、也避免填错） ---- */
struct ProbeInfo {
    int  w = 0, h = 0, fps = 0;
    int  rate = 0, ch = 0;
    int  vcodec = 0;             /* AVCodecID；0 = 无视频流 */
    bool hasVideo = false, hasAudio = false;
};

static bool ProbeFile(const std::wstring& file, ProbeInfo& out)
{
    std::string path = Utf8From(file);
    AVFormatContext* fmt = nullptr;
    if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) != 0) return false;
    if (avformat_find_stream_info(fmt, nullptr) < 0) { avformat_close_input(&fmt); return false; }

    int vi = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (vi >= 0) {
        AVStream* vs = fmt->streams[vi];
        out.w = vs->codecpar->width;
        out.h = vs->codecpar->height;
        out.vcodec = (int)vs->codecpar->codec_id;
        /* 与库内 VideoDecoder 一致：优先 avg_frame_rate，退回 r_frame_rate */
        AVRational fr = vs->avg_frame_rate;
        if (fr.num <= 0 || fr.den <= 0) fr = vs->r_frame_rate;
        if (fr.num > 0 && fr.den > 0) out.fps = (int)llround((double)fr.num / (double)fr.den);
        out.hasVideo = true;
    }
    int ai = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (ai >= 0) {
        AVStream* as = fmt->streams[ai];
        out.rate = as->codecpar->sample_rate;
        out.ch   = as->codecpar->ch_layout.nb_channels;
        out.hasAudio = true;
    }
    avformat_close_input(&fmt);
    return out.hasVideo || out.hasAudio;
}

static void SetInt(HWND hwnd, int id, int v)
{
    wchar_t tmp[32];
    _snwprintf_s(tmp, _countof(tmp), _TRUNCATE, L"%d", v);
    SetWindowTextW(GetDlgItem(hwnd, id), tmp);
}

/* 选完文件：宽/高/帧率/采样率/声道按源填；格式按源编码自动选 ——
 * H.264/HEVC 源走【直通】（不解码、画质无损、CPU 最省），其余一律 YUY2
 * （复合库只出直通的 H.264/H.265 或解码后的 YUY2，没有 MJPEG 编码器）。 */
static void AutoFill(HWND hwnd, const std::wstring& file)
{
    ProbeInfo pi;
    if (!ProbeFile(file, pi)) { Log(L"无法探测文件参数（请手动填写）"); return; }

    if (pi.hasVideo && pi.w > 0 && pi.h > 0) {
        SetInt(hwnd, IDC_W_EDIT, pi.w);
        SetInt(hwnd, IDC_H_EDIT, pi.h);
    }
    if (pi.hasVideo && pi.fps > 0) SetInt(hwnd, IDC_FPS_EDIT, pi.fps);
    if (pi.hasAudio && pi.rate > 0) SetInt(hwnd, IDC_RATE_EDIT, pi.rate);
    if (pi.hasAudio && pi.ch > 0)   SetInt(hwnd, IDC_CH_EDIT, pi.ch);

    /* H.264 / HEVC 源选同名格式 → 直通；其余按所选输出（MJPEG 现场编码） */
    int sel = 3;                                  /* 默认 YUY2 */
    const wchar_t* why = L"解码 → YUY2";
    if (pi.vcodec == AV_CODEC_ID_H264)      { sel = 0; why = L"H.264 直通"; }
    else if (pi.vcodec == AV_CODEC_ID_HEVC) { sel = 1; why = L"H.265 直通"; }
    else if (pi.vcodec == AV_CODEC_ID_MJPEG){ sel = 2; why = L"解码 → MJPEG 编码"; }
    SendMessageW(GetDlgItem(hwnd, IDC_FMT_CMB), CB_SETCURSEL, (WPARAM)sel, 0);

    Log(L"已按文件填参: %dx%d@%d, %dHz %dch, %ls",
        pi.w, pi.h, pi.fps, pi.rate, pi.ch, why);
}

/* 工作线程：开源 → 挂设备 → 推流 → 清理。全程不阻塞 UI。 */
static void PushThread(Params p)
{
    auto fail = [&](const wchar_t* what, unsigned long code) {
        if (code) Log(L"%s 失败: 0x%08lX", what, code);
        else      Log(L"%s 失败", what);
        StopAll();
        PostMessageW(g_hMain, WM_APP_DONE, 0, 0);
    };

    std::string path = Utf8From(p.file);
    /* 文件留空 = 彩条模式（库原生支持：未配视频文件出动态彩条，与后台 vcambus
     * 后端同语义），不是错误。 */
    g_src = composite_open(path.empty() ? nullptr : path.c_str());
    if (g_src == nullptr) { fail(L"打开视频文件", 0); return; }
    composite_set_video_out(g_src, p.w, p.h, p.fps, p.fmt);
    composite_set_audio_out(g_src, p.rate, p.ch);
    if (composite_start(g_src) != 1) { fail(L"准备复合源", 0); return; }
    if (path.empty())
        Log(L"复合源已就绪: （未选文件 → 彩条源）（%dx%d@%d, %dHz %dch）—— 打开摄像头才开始播放",
            p.w, p.h, p.fps, p.rate, p.ch);
    else
        Log(L"复合源已就绪: %ls（%dx%d@%d, %dHz %dch）—— 打开摄像头才开始播放",
            p.file.c_str(), p.w, p.h, p.fps, p.rate, p.ch);

    /* 摄像头挂载 + 推流都由库负责（开流判断 / 接入窗口 / 背压在库内，
     * 见 SDK 头 composite_attach_camera 的说明；交给驱动的格式由库按输出格式映射）。
     * 端口由本程序挑（挑口 + 撞口换口重试），不传 0 —— 原因见上面端口分配那一段。 */
    int camPort = 0;
    const int rc = AttachCameraEx(p.w, p.h, p.fps, p.camName.c_str(),
                                  p.usb3, p.uvcVer, &camPort);
    if (rc != 0 || camPort == 0) { fail(L"挂载摄像头", (unsigned long)rc); return; }
    g_camPort = camPort;
    Log(L"摄像头已挂载 port=%d 名称=%ls", camPort, p.camName.c_str());

    /* 麦克风：挑一个与摄像头不同的口（音视频是两台设备） */
    const LONG rm = AddMicEx(p.rate, p.ch, p.micName.c_str(), camPort, &g_micPort);
    if (rm != 0 || g_micPort == 0) { fail(L"挂载麦克风", (unsigned long)rm); return; }
    VCamMicSetPcmProvider(g_micPort, MicPcmFn, nullptr);
    Log(L"麦克风已挂载 port=%u 名称=%ls", g_micPort, p.micName.c_str());

    /* 推流由库内线程跑，本线程只负责"什么时候停"（点停止 / 时长到） */
    if (composite_start_push(g_src) != 0) { fail(L"启动推流", 0); return; }
    Log(L"推流中（usbvideo 将在 2~6 秒内完成枚举）");
    const DWORD t0 = GetTickCount();
    while (!g_stop.load()) {
        if (p.secs > 0 && (int)((GetTickCount() - t0) / 1000) >= p.secs) break;
        Sleep(200);
    }

    composite_stop_push(g_src);
    composite_detach_camera(g_src);
    StopAll();
    PostMessageW(g_hMain, WM_APP_DONE, 0, 0);
}

static void OnStart(HWND hwnd)
{
    if (g_pushing.load()) return;

    Params p;
    p.file    = GetText(hwnd, IDC_FILE_EDIT);
    /* 不强制选文件：留空 = 彩条源（与后台未配视频文件的摄像头同语义） */
    p.camName = GetText(hwnd, IDC_CAM_EDIT);
    p.micName = GetText(hwnd, IDC_MIC_EDIT);
    if (p.camName.empty()) p.camName = L"复合测试摄像头";
    if (p.micName.empty()) p.micName = L"复合测试麦克风";
    p.w    = _wtoi(GetText(hwnd, IDC_W_EDIT).c_str());
    p.h    = _wtoi(GetText(hwnd, IDC_H_EDIT).c_str());
    p.fps  = _wtoi(GetText(hwnd, IDC_FPS_EDIT).c_str());
    p.rate = _wtoi(GetText(hwnd, IDC_RATE_EDIT).c_str());
    p.ch   = _wtoi(GetText(hwnd, IDC_CH_EDIT).c_str());
    p.secs = _wtoi(GetText(hwnd, IDC_SEC_EDIT).c_str());
    /* 设备描述符版本：USB 总线版本 + UVC 版本 */
    p.usb3 = (IsDlgButtonChecked(hwnd, IDC_USB3_RADIO) == BST_CHECKED) ? 1 : 0;
    {
        const int s = (int)SendMessageW(GetDlgItem(hwnd, IDC_UVCV_CMB), CB_GETCURSEL, 0, 0);
        p.uvcVer = (s >= 0 && s < UVC_ITEM_COUNT) ? kUvcCode[s] : 150;
    }
    if (p.w <= 0) p.w = 1920;
    if (p.h <= 0) p.h = 1080;
    if (p.fps <= 0) p.fps = 30;
    if (p.rate <= 0) p.rate = 48000;
    if (p.ch <= 0) p.ch = 2;
    if (p.secs < 0) p.secs = 0;

    int sel = (int)SendMessageW(GetDlgItem(hwnd, IDC_FMT_CMB), CB_GETCURSEL, 0, 0);
    p.fmt = (sel >= 0 && sel < FMT_ITEM_COUNT) ? kFmtCode[sel] : COMP_VF_H264;

    g_stop.store(false);
    g_pushing.store(true);
    EnableWindow(GetDlgItem(hwnd, IDC_START_BTN), FALSE);
    EnableWindow(GetDlgItem(hwnd, IDC_STOP_BTN), TRUE);
    SetWindowTextW(GetDlgItem(hwnd, IDC_STATUS), L"推流中...");

    if (g_th.joinable()) g_th.join();
    g_th = std::thread(PushThread, p);
}

static void OnStop(HWND hwnd)
{
    if (!g_pushing.load()) return;
    g_stop.store(true);
    SetWindowTextW(GetDlgItem(hwnd, IDC_STATUS), L"正在停止…");
    EnableWindow(GetDlgItem(hwnd, IDC_STOP_BTN), FALSE);
    /* 不在这里 join：设备移除可能要好几秒，会卡住 UI。线程结束会发 WM_APP_DONE。 */
}

static void OnDone(HWND hwnd)
{
    if (g_th.joinable()) g_th.join();
    g_pushing.store(false);
    EnableWindow(GetDlgItem(hwnd, IDC_START_BTN), TRUE);
    EnableWindow(GetDlgItem(hwnd, IDC_STOP_BTN), FALSE);
    SetWindowTextW(GetDlgItem(hwnd, IDC_STATUS), L"已停止");
}

static void PickFile(HWND hwnd)
{
    wchar_t path[MAX_PATH] = { 0 };
    OPENFILENAMEW ofn = { 0 };
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd;
    ofn.lpstrFile = path;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrFilter = L"视频文件\0*.mp4;*.avi;*.mkv;*.mov;*.wmv;*.ts\0所有文件\0*.*\0";
    ofn.nFilterIndex = 1;
    ofn.Flags = OFN_PATHMUSTEXIST | OFN_FILEMUSTEXIST;
    if (GetOpenFileNameW(&ofn)) {
        SetWindowTextW(GetDlgItem(hwnd, IDC_FILE_EDIT), path);
        Log(L"已选择视频文件: %ls", path);
        AutoFill(hwnd, path);          /* 宽/高/帧率/采样率/声道/格式 按源自动填 */
    }
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE: {
        HFONT hf = CreateFontW(-13, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                               0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        SendMessageW(hwnd, WM_SETFONT, (WPARAM)hf, TRUE);

        MkCtl(hwnd, L"BUTTON", L"复合源参数", BS_GROUPBOX, 10, 8, 540, 190, 0);

        MkCtl(hwnd, L"STATIC", L"视频文件:", 0, 24, 34, 60, 18, 0);
        MkCtl(hwnd, L"EDIT", L"", WS_BORDER | ES_LEFT, 90, 31, 300, 21, IDC_FILE_EDIT);
        MkCtl(hwnd, L"BUTTON", L"选择...", BS_PUSHBUTTON, 396, 30, 90, 23, IDC_SEL_FILE);

        MkCtl(hwnd, L"STATIC", L"宽:", 0, 24, 64, 26, 18, 0);
        MkCtl(hwnd, L"EDIT", L"1920", WS_BORDER, 62, 61, 60, 21, IDC_W_EDIT);
        MkCtl(hwnd, L"STATIC", L"高:", 0, 140, 64, 26, 18, 0);
        MkCtl(hwnd, L"EDIT", L"1080", WS_BORDER, 172, 61, 60, 21, IDC_H_EDIT);
        MkCtl(hwnd, L"STATIC", L"FPS:", 0, 250, 64, 30, 18, 0);
        MkCtl(hwnd, L"EDIT", L"30", WS_BORDER, 284, 61, 50, 21, IDC_FPS_EDIT);
        MkCtl(hwnd, L"STATIC", L"时长(秒,0=不限):", 0, 350, 64, 100, 18, 0);
        MkCtl(hwnd, L"EDIT", L"0", WS_BORDER, 456, 61, 60, 21, IDC_SEC_EDIT);

        MkCtl(hwnd, L"STATIC", L"格式:", 0, 24, 94, 40, 18, 0);
        {
            HWND hFmt = MkCtl(hwnd, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL,
                              62, 90, 130, 140, IDC_FMT_CMB);
            for (int i = 0; i < FMT_ITEM_COUNT; i++)
                SendMessageW(hFmt, CB_ADDSTRING, 0, (LPARAM)kFmtItems[i]);
            SendMessageW(hFmt, CB_SETCURSEL, 0, 0);
        }
        MkCtl(hwnd, L"STATIC", L"采样率:", 0, 210, 94, 50, 18, 0);
        MkCtl(hwnd, L"EDIT", L"48000", WS_BORDER, 262, 91, 60, 21, IDC_RATE_EDIT);
        MkCtl(hwnd, L"STATIC", L"声道:", 0, 340, 94, 40, 18, 0);
        MkCtl(hwnd, L"EDIT", L"2", WS_BORDER, 382, 91, 40, 21, IDC_CH_EDIT);

        MkCtl(hwnd, L"STATIC", L"摄像头名:", 0, 24, 124, 66, 18, 0);
        MkCtl(hwnd, L"EDIT", L"复合测试摄像头", WS_BORDER, 92, 121, 180, 21, IDC_CAM_EDIT);
        MkCtl(hwnd, L"STATIC", L"麦克风名:", 0, 286, 124, 66, 18, 0);
        MkCtl(hwnd, L"EDIT", L"复合测试麦克风", WS_BORDER, 354, 121, 176, 21, IDC_MIC_EDIT);

        /* 设备描述符版本：USB 总线版本 + UVC 版本（以前只能靠宽度猜 USB3、
         * UVC 版本没得选）。两者都随这次挂载提交给驱动。 */
        MkCtl(hwnd, L"STATIC", L"USB 版本:", 0, 24, 155, 62, 18, 0);
        MkCtl(hwnd, L"BUTTON", L"USB 2.0", BS_AUTORADIOBUTTON | WS_GROUP,
              92, 153, 76, 20, IDC_USB2_RADIO);
        MkCtl(hwnd, L"BUTTON", L"USB 3.0", BS_AUTORADIOBUTTON,
              172, 153, 80, 20, IDC_USB3_RADIO);
        CheckRadioButton(hwnd, IDC_USB2_RADIO, IDC_USB3_RADIO, IDC_USB2_RADIO);
        MkCtl(hwnd, L"STATIC", L"UVC 版本:", 0, 268, 155, 64, 18, 0);
        {
            HWND hUvc = MkCtl(hwnd, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL,
                              336, 151, 120, 130, IDC_UVCV_CMB);
            for (int i = 0; i < UVC_ITEM_COUNT; i++)
                SendMessageW(hUvc, CB_ADDSTRING, 0, (LPARAM)kUvcItems[i]);
            SendMessageW(hUvc, CB_SETCURSEL, 0, 0);            /* 默认 UVC 1.5 */
        }
        MkCtl(hwnd, L"STATIC", L"（H.264/H.265 在 UVC 1.0/1.1 下也可用；Win7 的视频栈只认到 1.1）",
              0, 24, 175, 500, 18, 0);

        MkCtl(hwnd, L"BUTTON", L"开始推流", BS_PUSHBUTTON, 10, 206, 120, 30, IDC_START_BTN);
        MkCtl(hwnd, L"BUTTON", L"停止", BS_PUSHBUTTON, 140, 206, 120, 30, IDC_STOP_BTN);
        MkCtl(hwnd, L"STATIC", L"就绪", 0, 272, 213, 200, 18, IDC_STATUS);

        MkCtl(hwnd, L"STATIC", L"日志:", 0, 10, 244, 60, 18, 0);
        g_hLog = MkCtl(hwnd, L"EDIT", L"",
                       WS_BORDER | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL,
                       10, 262, 540, 212, IDC_LOG_EDIT);

        EnumChildWindows(hwnd, ApplyFontToChildren, (LPARAM)hf);
        EnableWindow(GetDlgItem(hwnd, IDC_STOP_BTN), FALSE);

        Log(L"VCamBus 复合设备控制台（需驱动已安装，管理员运行）");
        return 0;
    }
    case WM_COMMAND: {
        int id = LOWORD(wp), code = HIWORD(wp);
        if (id == IDC_SEL_FILE && code == BN_CLICKED) PickFile(hwnd);
        else if (id == IDC_START_BTN && code == BN_CLICKED) OnStart(hwnd);
        else if (id == IDC_STOP_BTN && code == BN_CLICKED) OnStop(hwnd);
        break;
    }
    case WM_APP_LOG: {
        /* 已是最终文本，不能再当格式串（内容里带 % 会被吃掉） */
        wchar_t* s = (wchar_t*)lp;
        if (s) { LogText(s); free(s); }
        return 0;
    }
    case WM_APP_DONE:
        OnDone(hwnd);
        return 0;
    case WM_DESTROY:
        /* 退出时清理本进程添加的设备，避免残留 */
        g_stop.store(true);
        if (g_th.joinable()) g_th.join();
        StopAll();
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
    wc.lpszClassName = L"VCamCompositeAppWnd";
    RegisterClassW(&wc);

    r.left = 0; r.top = 0; r.right = 560; r.bottom = 500;
    AdjustWindowRect(&r, (WS_OVERLAPPEDWINDOW & ~(WS_THICKFRAME | WS_MAXIMIZEBOX)), FALSE);
    hwnd = CreateWindowW(wc.lpszClassName, L"VCamBus 虚拟摄像头（复合设备）",
                         WS_OVERLAPPEDWINDOW & ~(WS_THICKFRAME | WS_MAXIMIZEBOX),
                         CW_USEDEFAULT, CW_USEDEFAULT,
                         r.right - r.left, r.bottom - r.top,
                         NULL, NULL, hInst, NULL);
    g_hMain = hwnd;
    g_uiThreadId = GetCurrentThreadId();
    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    g_hMain = nullptr;
    return 0;
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE hPrev, PWSTR lpCmdLine, int nCmdShow)
{
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    (void)hPrev; (void)lpCmdLine;

    if (argv != NULL && argc > 1) {
        CliAttachConsole();      /* 从 cmd 启动时把输出接回父控制台 */
        int rc = CliMain(argc, argv);
        LocalFree(argv);
        return rc;               /* CLI 模式不进 GUI */
    }
    if (argv != NULL) LocalFree(argv);

    return GuiMain(hInst, nCmdShow);
}
