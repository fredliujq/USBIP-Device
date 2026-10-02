/* FgTestApp.cpp —— FilterGraph 测试台（仿 CameraApp：GUI + CLI）
 * GUI：输出设备参数（格式/分辨率/音频）+ 视频文件选择 + 启动/停止 + 日志；
 *      选文件后自动探测媒体参数（宽高/帧率/采样率/声道/格式跟随编码）。
 * CLI：参数与 TestHost 完全一致（uvc=h264|h265|mjpeg|yuy2 ...），便于脚本回归。
 * 框架经 LoadLibrary("fg-D.dll") 动态加载（同 TestHost），不直接链 fg 库。
 */
#include "FgTestApp.h"
#include <shellapi.h>
#include <commdlg.h>
#include <mfapi.h>
#include <mfobjects.h>
#include <mfidl.h>          /* IMFMediaSource 等接口定义（mfreadwrite.h 依赖） */
#include <mfreadwrite.h>
#include <shobjidl.h>       /* 帧率兜底：MF 对 MKV 常不给，退回属性系统 */
#include <propkey.h>
#include <cstdio>
#include <cstdarg>
#include <vector>
#include <algorithm>

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")

/* 媒体文件 FourCC（推断摄像头格式用）：
 * MP4/MKV 里的 HEVC 既可能是 hvc1/hev1，也可能是 MF 报的 'HEVC'。 */
static const UINT32 FGTA_FCC_H264 = 0x34363248;   /* 'H264' */
static const UINT32 FGTA_FCC_HVC1 = 0x31637668;   /* 'hvc1' */
static const UINT32 FGTA_FCC_HEV1 = 0x31766568;   /* 'hev1' */
static const UINT32 FGTA_FCC_HEVC = 0x43564548;   /* 'HEVC' */
static const UINT32 FGTA_FCC_HEVS = 0x53564548;   /* 'HEVS' */
static const UINT32 FGTA_FCC_MJPG = 0x47504a4d;   /* 'MJPG' */

/* 探测出的媒体参数（GUI 自动填充 / CLI probe 共用） */
struct FgMediaInfo {
    unsigned w = 0, h = 0, fps = 0, fcc = 0, rate = 0, ch = 0;
    bool hasVideo = false, hasAudio = false;
};

static bool ProbeMedia(const wchar_t *path, FgMediaInfo &mi);   /* 定义见下 */
static int  FmtSelOfFourCC(unsigned fcc);

/* CLI 输出：GUI 子系统下 CRT 的 stdout 不可靠（重定向时缓冲还会被 ExitProcess 丢掉），
 * 所以直接写句柄 —— 重定向（文件/管道）写 UTF-8 字节，否则挂父控制台写宽字符。 */
static void CliWrite(const wchar_t *s)
{
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD  t = (h == nullptr || h == INVALID_HANDLE_VALUE)
             ? FILE_TYPE_UNKNOWN : GetFileType(h);
    if (t == FILE_TYPE_DISK || t == FILE_TYPE_PIPE) {
        int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
        if (n <= 1) return;
        std::string utf8((size_t)n - 1, '\0');
        WideCharToMultiByte(CP_UTF8, 0, s, -1, utf8.data(), n, nullptr, nullptr);
        DWORD wr = 0;
        WriteFile(h, utf8.data(), (DWORD)utf8.size(), &wr, nullptr);
        return;
    }
    if (AttachConsole(ATTACH_PARENT_PROCESS) || GetConsoleWindow() != nullptr) {
        HANDLE hc = CreateFileW(L"CONOUT$", GENERIC_WRITE | GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_EXISTING, 0, nullptr);
        if (hc != INVALID_HANDLE_VALUE) {
            DWORD wr = 0;
            WriteConsoleW(hc, s, (DWORD)wcslen(s), &wr, nullptr);
            CloseHandle(hc);
        }
    }
}

static void CliOut(const wchar_t *fmt, ...)
{
    wchar_t buf[2048];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    CliWrite(buf);
}

/* ==================== 公用小工具 ==================== */

/* 从 "k=v,k=v" 串里取值（TestHost 同款） */
static std::wstring ArgValue(const std::wstring &all, const wchar_t *key, const wchar_t *def)
{
    std::wstring k = key; k += L"=";
    auto pos = all.find(k);
    if (pos == std::wstring::npos) return def;
    auto end = all.find(L',', pos);
    return all.substr(pos + k.size(), (end == std::wstring::npos ? all.size() : end) - pos - k.size());
}

/* 摄像头格式名 → FgVF_*（h265/hevc 都认；未知按 MJPEG，与 TestHost 一致） */
static int MapFormat(const std::wstring &s)
{
    if      (s == L"h264")                    return FgVF_H264;
    else if (s == L"h265" || s == L"hevc")    return FgVF_H265;
    else if (s == L"yuy2")                    return FgVF_YUY2;
    else                                      return FgVF_MJPEG;
}

static HWND MkCtl(HWND hParent, const wchar_t *cls, const wchar_t *text,
                  DWORD style, int x, int y, int w, int h, int id)
{
    return CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style,
                           x, y, w, h, hParent, (HMENU)(INT_PTR)id, NULL, NULL);
}

/* ==================== 图链控制 ==================== */

bool CFgTestApp::StartGraph(const std::wstring &file, int w, int h, int fps, int eFmt,
                            int rate, int ch, int vol)
{
    if (m_running) { Log(L"已在运行，先停止再启动"); return true; }

    m_hFg = LoadLibraryW(FGTA_FRAMEWORK_DLL);
    if (m_hFg == nullptr) { Log(L"加载 %ls 失败", FGTA_FRAMEWORK_DLL); return false; }
    typedef void *(*CREATE_FN)();
    CREATE_FN create = (CREATE_FN)GetProcAddress(m_hFg, "FgCreateMain");
    if (create == nullptr) {
        Log(L"%ls 没有导出 FgCreateMain", FGTA_FRAMEWORK_DLL);
        FreeLibrary(m_hFg); m_hFg = nullptr;
        return false;
    }
    m_pMain = (IFgMain *)create();

    int n = m_pMain->Initialize();
    Log(L"plugins loaded = %d", n);

    m_pMain->SetVideoDevice(w, h, fps, eFmt, FGTA_CAM_NAME);
    m_pMain->SetAudioDevice(rate, ch, 16, vol, FGTA_MIC_NAME);

    /* 找视频文件源（Fg_Complex）并设为源 */
    GUID srcGuid {};
    bool found = false;
    for (int i = 0; i < m_pMain->GetPluginCount(); ++i) {
        CFgPluginInfo info;
        if (!m_pMain->GetPluginInfo(i, info)) continue;
        if (info.m_eMainType & Fg_Complex) { srcGuid = info.m_PluginID; found = true; break; }
    }
    if (!found || m_pMain->SetSource(srcGuid, file.c_str()) != 1) {
        Log(L"SetSource FAILED（文件不存在？）: %ls", file.c_str());
        StopGraph();
        return false;
    }
    Log(L"source = %ls", file.c_str());

    /* MJPEG 摄像头：挂编码效果插件（H264/H265 直通，不需要） */
    if (eFmt == FgVF_MJPEG) {
        for (int i = 0; i < m_pMain->GetPluginCount(); ++i) {
            CFgPluginInfo info;
            if (!m_pMain->GetPluginInfo(i, info)) continue;
            if (info.m_eMainType & Fg_VE) {
                m_pMain->AddEffect(info.m_PluginID);
                Log(L"effect added: %ls", info.m_strName);
                break;
            }
        }
    }

    if (m_pMain->Start() != 1) { Log(L"start FAILED"); StopGraph(); return false; }
    m_running = true;
    Log(L"运行中 —— 摄像头=%ls（%dx%d@%d），麦克风=%ls", FGTA_CAM_NAME, w, h, fps, FGTA_MIC_NAME);
    return true;
}

void CFgTestApp::StopGraph()
{
    if (m_pMain != nullptr) { m_pMain->Stop(); delete m_pMain; m_pMain = nullptr; }
    if (m_hFg != nullptr)   { FreeLibrary(m_hFg); m_hFg = nullptr; }
    if (m_running)          { m_running = false; Log(L"已停止"); }
}

/* ==================== 日志 ==================== */

void CFgTestApp::Log(const wchar_t *fmt, ...)
{
    wchar_t buf[1024], line[1100];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);

    if (m_hLog == nullptr) {                    /* CLI 模式：控制台/重定向 */
        CliOut(L"%ls\r\n", buf);
        return;
    }
    int len = GetWindowTextLengthW(m_hLog);
    SendMessageW(m_hLog, EM_SETSEL, len, len);
    _snwprintf_s(line, _countof(line), _TRUNCATE, L"[%02lu:%02lu:%02lu] %ls\r\n",
                 (GetTickCount() / 3600000) % 24, (GetTickCount() / 60000) % 60,
                 (GetTickCount() / 1000) % 60, buf);
    SendMessageW(m_hLog, EM_REPLACESEL, FALSE, (LPARAM)line);
}

/* ==================== CLI 模式 ==================== */

int CFgTestApp::CliMain(int argc, wchar_t **argv)
{
    /* 诊断子命令：probe <file> —— 打印探测到的媒体参数（验证自动填充用） */
    if (argc >= 3 && _wcsicmp(argv[1], L"probe") == 0) {
        FgMediaInfo mi;
        if (!ProbeMedia(argv[2], mi)) { CliOut(L"[probe] 探测失败: %ls\r\n", argv[2]); return 2; }
        int sel = FmtSelOfFourCC(mi.fcc);
        CliOut(L"[probe] %ls\r\n", argv[2]);
        CliOut(L"[probe] video=%ux%u@%u fps  fourcc=0x%08X  audio=%uHz x%u ch\r\n",
               mi.w, mi.h, mi.fps, mi.fcc, mi.rate, mi.ch);
        CliOut(L"[probe] camera-format=%ls\r\n", (sel >= 0) ? FGTA_FMT_ITEMS[sel] : L"(unknown)");
        return 0;
    }

    std::wstring all;
    for (int i = 2; i < argc; ++i) { all += argv[i]; all += L','; }
    std::wstring file = argv[1];
    int seconds = _wtoi(ArgValue(all, L"seconds", L"30").c_str());
    int w    = _wtoi(ArgValue(all, L"w",   L"1920").c_str());
    int h    = _wtoi(ArgValue(all, L"h",   L"1080").c_str());
    int fps  = _wtoi(ArgValue(all, L"fps", L"30").c_str());
    int rate = _wtoi(ArgValue(all, L"rate", L"44100").c_str());
    int ch   = _wtoi(ArgValue(all, L"ch",   L"2").c_str());
    int vol  = _wtoi(ArgValue(all, L"volume", L"100").c_str());
    int eFmt = MapFormat(ArgValue(all, L"uvc", L"h264"));

    if (!StartGraph(file, w, h, fps, eFmt, rate, ch, vol)) return 1;
    for (int t = 0; t < seconds; ++t) Sleep(1000);
    StopGraph();
    CliOut(L"[host] done\r\n");
    return 0;
}

/* ==================== GUI 模式 ==================== */

bool CFgTestApp::CreateControls(HWND hwnd)
{
    HFONT hf = CreateFontW(-13, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                           0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    SendMessageW(hwnd, WM_SETFONT, (WPARAM)hf, TRUE);

    /* ---- 输出设备参数 ---- */
    MkCtl(hwnd, L"BUTTON", L"输出设备（FG测试摄像头 / FG测试麦克风）",
          BS_GROUPBOX, 10, 8, 494, 118, 0);
    MkCtl(hwnd, L"STATIC", L"摄像头格式:", 0, 24, 28, 70, 18, 0);
    {
        HWND hFmt = MkCtl(hwnd, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL,
                          98, 24, 110, 120, FGTA_ID_FMT_CMB);
        for (int i = 0; i < FGTA_FMT_COUNT; ++i)
            SendMessageW(hFmt, CB_ADDSTRING, 0, (LPARAM)FGTA_FMT_ITEMS[i]);
        SendMessageW(hFmt, CB_SETCURSEL, FGTA_FMT_DEFAULT_SEL, 0);
    }
    MkCtl(hwnd, L"STATIC", L"宽:", 0, 24, 56, 26, 18, 0);
    MkCtl(hwnd, L"EDIT", L"1920", WS_BORDER, 52, 52, 56, 21, FGTA_ID_W_EDIT);
    MkCtl(hwnd, L"STATIC", L"高:", 0, 122, 56, 26, 18, 0);
    MkCtl(hwnd, L"EDIT", L"1080", WS_BORDER, 148, 52, 56, 21, FGTA_ID_H_EDIT);
    MkCtl(hwnd, L"STATIC", L"FPS:", 0, 218, 56, 32, 18, 0);
    MkCtl(hwnd, L"EDIT", L"30", WS_BORDER, 250, 52, 44, 21, FGTA_ID_FPS_EDIT);
    MkCtl(hwnd, L"STATIC", L"采样率:", 0, 24, 84, 56, 18, 0);
    MkCtl(hwnd, L"EDIT", L"44100", WS_BORDER, 80, 82, 56, 21, FGTA_ID_RATE_EDIT);
    MkCtl(hwnd, L"STATIC", L"声道:", 0, 150, 84, 38, 18, 0);
    MkCtl(hwnd, L"EDIT", L"2", WS_BORDER, 188, 82, 32, 21, FGTA_ID_CH_EDIT);
    MkCtl(hwnd, L"STATIC", L"音量:", 0, 232, 84, 38, 18, 0);
    MkCtl(hwnd, L"EDIT", L"100", WS_BORDER, 268, 82, 44, 21, FGTA_ID_VOL_EDIT);

    /* ---- 源 ---- */
    MkCtl(hwnd, L"BUTTON", L"视频源", BS_GROUPBOX, 10, 132, 494, 54, 0);
    MkCtl(hwnd, L"STATIC", L"视频文件:", 0, 24, 154, 62, 18, 0);
    MkCtl(hwnd, L"EDIT", L"", WS_BORDER | ES_LEFT, 90, 150, 288, 21, FGTA_ID_FILE_EDIT);
    MkCtl(hwnd, L"BUTTON", L"选择...", BS_PUSHBUTTON, 384, 149, 90, 23, FGTA_ID_FILE_BTN);

    /* ---- 启停 ---- */
    MkCtl(hwnd, L"BUTTON", L"启动", BS_PUSHBUTTON, 10, 194, 110, 30, FGTA_ID_START_BTN);
    MkCtl(hwnd, L"BUTTON", L"停止", BS_PUSHBUTTON, 130, 194, 110, 30, FGTA_ID_STOP_BTN);

    /* ---- 日志 ---- */
    MkCtl(hwnd, L"STATIC", L"日志:", 0, 10, 230, 60, 18, 0);
    m_hLog = MkCtl(hwnd, L"EDIT", L"",
                   WS_BORDER | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL |
                   WS_VSCROLL, 10, 248, 494, 200, FGTA_ID_LOG_EDIT);

    EnumChildWindows(hwnd, [](HWND h, LPARAM lp) -> BOOL {
        SendMessageW(h, WM_SETFONT, (WPARAM)lp, TRUE);
        return TRUE;
    }, (LPARAM)hf);
    return true;
}

void CFgTestApp::OnSelectFile(HWND hwnd)
{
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
        SetWindowTextW(GetDlgItem(hwnd, FGTA_ID_FILE_EDIT), path);
        Log(L"已选择视频文件: %ls", path);
        AutoFillParams(hwnd, path);
    }
}

/* 帧率兜底：读 System.Video.FrameRate（单位是“每千秒帧数”，如 24000 = 24fps） */
static unsigned FpsFromPropertyStore(const wchar_t *path)
{
    IShellItem2 *item = nullptr;
    if (FAILED(SHCreateItemFromParsingName(path, nullptr, IID_PPV_ARGS(&item)))) return 0;
    ULONG v = 0;
    unsigned fps = SUCCEEDED(item->GetUInt32(PKEY_Video_FrameRate, &v)) ? (unsigned)((v + 500) / 1000) : 0;
    item->Release();
    return fps;
}

/* MKV 兜底：容器头部 TrackEntry 的 DefaultDuration（EBML 元素 ID 0x23E383，
 * 单位纳秒）—— MF 与属性系统对 MKV 都不给帧率，只能读容器。 */
static unsigned FpsFromMkvHeader(const wchar_t *path)
{
    static const size_t SCAN_BYTES = 256 * 1024;   /* 只看文件头，避开簇数据 */
    FILE *f = nullptr;
    if (_wfopen_s(&f, path, L"rb") != 0 || f == nullptr) return 0;
    std::vector<uint8_t> buf(SCAN_BYTES);
    size_t n = fread(buf.data(), 1, buf.size(), f);
    fclose(f);

    for (size_t i = 0; i + 3 < n; ++i) {
        if (buf[i] != 0x23 || buf[i+1] != 0xE3 || buf[i+2] != 0x83) continue;
        size_t p = i + 3;
        uint8_t b0 = buf[p];
        if (b0 == 0) continue;
        int lenBytes = 1;                          /* vint：首字节前导零数决定长度 */
        for (uint8_t m = 0x80; (b0 & m) == 0; m >>= 1) ++lenBytes;
        if (p + (size_t)lenBytes > n) continue;
        uint64_t sz = b0 & (0xFF >> lenBytes);
        for (int k = 1; k < lenBytes; ++k) sz = (sz << 8) | buf[p + k];
        if (sz == 0 || sz > 8 || p + lenBytes + sz > n) continue;
        uint64_t dur = 0;
        for (size_t k = 0; k < sz; ++k) dur = (dur << 8) | buf[p + lenBytes + k];
        if (dur > 0) {
            unsigned fps = (unsigned)((1000000000ULL + dur / 2) / dur);
            if (fps >= 1 && fps <= 240) return fps;
        }
    }
    return 0;
}

/* 帧率兜底：解复用前 60 个视频包，按时间戳算间隔中位数（只拆包不解码，很轻）。
 * MKV 这类容器既没有 DefaultDuration、MF 也不给帧率时，这是唯一实测办法。 */
static unsigned FpsFromSamples(IMFSourceReader *reader, DWORD vStream)
{
    static const int SAMPLE_COUNT = 60;
    static const double HNS_PER_SEC = 10000000.0;      /* MF 时间戳单位 100ns */
    std::vector<LONGLONG> ts;
    ts.reserve(SAMPLE_COUNT);
    for (int i = 0; i < SAMPLE_COUNT * 2 && (int)ts.size() < SAMPLE_COUNT; ++i) {
        DWORD flags = 0;
        LONGLONG t = 0;
        IMFSample *s = nullptr;
        if (FAILED(reader->ReadSample(vStream, 0, nullptr, &flags, &t, &s))) break;
        if ((flags & MF_SOURCE_READERF_ENDOFSTREAM) != 0) { if (s) s->Release(); break; }
        if (s != nullptr) { ts.push_back(t); s->Release(); }
    }
    if (ts.size() < 4) return 0;
    /* B 帧下 PTS 乱序、个别长间隔（VFR/首帧）会带偏包络 —— 排序后取间隔中位数 */
    std::sort(ts.begin(), ts.end());
    std::vector<LONGLONG> d;
    d.reserve(ts.size() - 1);
    for (size_t i = 1; i < ts.size(); ++i)
        if (ts[i] > ts[i-1]) d.push_back(ts[i] - ts[i-1]);
    if (d.empty()) return 0;
    std::sort(d.begin(), d.end());
    const double delta = (double)d[d.size() / 2];
    if (delta <= 0) return 0;
    const unsigned fps = (unsigned)(HNS_PER_SEC / delta + 0.5);
    return (fps >= 1 && fps <= 240) ? fps : 0;
}

/* 用 Media Foundation 源读取器直读流信息 —— 属性系统不可靠：帧率存的是千分帧
 * （60fps→60000），音频/编码字段常缺；MF 读到的是容器里的真值。 */
static bool ProbeMedia(const wchar_t *path, FgMediaInfo &mi)
{
    HRESULT hr = MFStartup(MF_VERSION);
    if (FAILED(hr)) return false;
    IMFSourceReader *reader = nullptr;
    hr = MFCreateSourceReaderFromURL(path, nullptr, &reader);
    if (SUCCEEDED(hr)) {
        DWORD aStream = (DWORD)-1, vStream = (DWORD)-1;
        for (DWORD i = 0;; ++i) {
            IMFMediaType *mt = nullptr;
            if (FAILED(reader->GetNativeMediaType(i, 0, &mt))) break;   /* 流数到头 */
            GUID major {};
            mt->GetMajorType(&major);
            if (major == MFMediaType_Video && !mi.hasVideo) {
                UINT32 n = 0, d = 1;
                GUID sub {};
                MFGetAttributeSize(mt, MF_MT_FRAME_SIZE, &mi.w, &mi.h);
                MFGetAttributeRatio(mt, MF_MT_FRAME_RATE, &n, &d);
                /* 变帧率/容器不给精确帧率时退到上下限（MKV 常见只有区间） */
                if (n == 0) MFGetAttributeRatio(mt, MF_MT_FRAME_RATE_RANGE_MAX, &n, &d);
                if (n == 0) MFGetAttributeRatio(mt, MF_MT_FRAME_RATE_RANGE_MIN, &n, &d);
                mt->GetGUID(MF_MT_SUBTYPE, &sub);
                mi.fps = d ? (n + d / 2) / d : 0;    /* 四舍五入到整数帧率 */
                mi.fcc = sub.Data1;                  /* 压缩格式的 Data1 即 FourCC */
                mi.hasVideo = true;
                vStream = i;
            } else if (major == MFMediaType_Audio && !mi.hasAudio) {
                mi.rate = MFGetAttributeUINT32(mt, MF_MT_AUDIO_SAMPLES_PER_SECOND, 0);
                mi.ch   = MFGetAttributeUINT32(mt, MF_MT_AUDIO_NUM_CHANNELS, 0);
                mi.hasAudio = true;
                aStream = i;
            }
            mt->Release();
            if (mi.hasVideo && mi.hasAudio) break;
        }
        /* HE-AAC 等格式的原生类型报的是核心参数（如 22050Hz 单声道），
         * 实际输出是 44100Hz 双声道 —— 让解码器协商一次 PCM 拿真实值。 */
        if (mi.hasAudio && aStream != (DWORD)-1) {
            IMFMediaType *pcm = nullptr;
            if (SUCCEEDED(MFCreateMediaType(&pcm))) {
                pcm->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
                pcm->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
                if (SUCCEEDED(reader->SetCurrentMediaType(aStream, nullptr, pcm))) {
                    IMFMediaType *cur = nullptr;
                    if (SUCCEEDED(reader->GetCurrentMediaType(aStream, &cur))) {
                        UINT32 r = MFGetAttributeUINT32(cur, MF_MT_AUDIO_SAMPLES_PER_SECOND, 0);
                        UINT32 c = MFGetAttributeUINT32(cur, MF_MT_AUDIO_NUM_CHANNELS, 0);
                        if (r > 0) mi.rate = r;
                        if (c > 0) mi.ch = c;
                        cur->Release();
                    }
                }
                pcm->Release();
            }
        }
        /* 容器不给帧率（MKV 常见）：实测前 60 个包的时间戳间隔 */
        if (mi.hasVideo && mi.fps == 0 && vStream != (DWORD)-1)
            mi.fps = FpsFromSamples(reader, vStream);
        reader->Release();
    }
    MFShutdown();

    /* 还拿不到就退属性系统（千分帧），最后读 MKV 容器头 */
    if (mi.hasVideo && mi.fps == 0)
        mi.fps = FpsFromPropertyStore(path);
    if (mi.hasVideo && mi.fps == 0)
        mi.fps = FpsFromMkvHeader(path);

    return mi.hasVideo || mi.hasAudio;
}

/* FourCC → 格式组合框下标（H264→H.264、hvc1/hev1→H.265、MJPG→MJPEG；否则 -1） */
static int FmtSelOfFourCC(unsigned fcc)
{
    if (fcc == FGTA_FCC_H264) return 0;
    if (fcc == FGTA_FCC_HVC1 || fcc == FGTA_FCC_HEV1 ||
        fcc == FGTA_FCC_HEVC || fcc == FGTA_FCC_HEVS) return 1;
    if (fcc == FGTA_FCC_MJPG) return 2;
    return -1;
}

void CFgTestApp::AutoFillParams(HWND hwnd, const wchar_t *path)
{
    FgMediaInfo mi;
    if (!ProbeMedia(path, mi)) {
        Log(L"读取媒体参数失败，保留手填值");
        return;
    }
    const unsigned w = mi.w, h = mi.h, fps = mi.fps, rate = mi.rate, ch = mi.ch;

    wchar_t tmp[32];
    if (w > 0)   { _snwprintf_s(tmp, _TRUNCATE, L"%u", w);   SetWindowTextW(GetDlgItem(hwnd, FGTA_ID_W_EDIT), tmp); }
    if (h > 0)   { _snwprintf_s(tmp, _TRUNCATE, L"%u", h);   SetWindowTextW(GetDlgItem(hwnd, FGTA_ID_H_EDIT), tmp); }
    if (fps > 0) { _snwprintf_s(tmp, _TRUNCATE, L"%u", fps); SetWindowTextW(GetDlgItem(hwnd, FGTA_ID_FPS_EDIT), tmp); }
    if (rate > 0){ _snwprintf_s(tmp, _TRUNCATE, L"%u", rate);SetWindowTextW(GetDlgItem(hwnd, FGTA_ID_RATE_EDIT), tmp); }
    if (ch > 0)  { _snwprintf_s(tmp, _TRUNCATE, L"%u", ch);  SetWindowTextW(GetDlgItem(hwnd, FGTA_ID_CH_EDIT), tmp); }

    /* 摄像头格式跟随文件编码：能直通就直通 */
    int fmtSel = FmtSelOfFourCC(mi.fcc);
    if (fmtSel >= 0)
        SendMessageW(GetDlgItem(hwnd, FGTA_ID_FMT_CMB), CB_SETCURSEL, fmtSel, 0);

    Log(L"自动填充: %ux%u@%u, 音频 %uHz x%u声道, 摄像头格式=%ls",
        w, h, fps, rate, ch,
        (fmtSel >= 0) ? FGTA_FMT_ITEMS[fmtSel] : L"(保持)");
    if (mi.fps == 0)
        Log(L"注意：该容器的帧率无法探测（MKV 未写 DefaultDuration），FPS 请手工确认");
}

void CFgTestApp::OnStart(HWND hwnd)
{
    wchar_t file[MAX_PATH] = { 0 }, tmp[64];
    GetDlgItemTextW(hwnd, FGTA_ID_FILE_EDIT, file, MAX_PATH);
    if (file[0] == 0) { Log(L"请先选择视频文件"); return; }

    GetDlgItemTextW(hwnd, FGTA_ID_W_EDIT, tmp, 64);     int w    = _wtoi(tmp);
    GetDlgItemTextW(hwnd, FGTA_ID_H_EDIT, tmp, 64);     int h    = _wtoi(tmp);
    GetDlgItemTextW(hwnd, FGTA_ID_FPS_EDIT, tmp, 64);   int fps  = _wtoi(tmp);
    GetDlgItemTextW(hwnd, FGTA_ID_RATE_EDIT, tmp, 64);  int rate = _wtoi(tmp);
    GetDlgItemTextW(hwnd, FGTA_ID_CH_EDIT, tmp, 64);    int ch   = _wtoi(tmp);
    GetDlgItemTextW(hwnd, FGTA_ID_VOL_EDIT, tmp, 64);   int vol  = _wtoi(tmp);
    int sel = (int)SendMessageW(GetDlgItem(hwnd, FGTA_ID_FMT_CMB), CB_GETCURSEL, 0, 0);
    int eFmt = (sel >= 0 && sel < FGTA_FMT_COUNT) ? FGTA_FMT_CODES[sel] : FgVF_H264;

    if (StartGraph(file, w, h, fps, eFmt, rate, ch, vol)) UpdateButtons();
}

void CFgTestApp::OnStop()
{
    StopGraph();
    UpdateButtons();
}

void CFgTestApp::UpdateButtons()
{
    if (m_hwnd == nullptr) return;
    EnableWindow(GetDlgItem(m_hwnd, FGTA_ID_START_BTN), !m_running);
    EnableWindow(GetDlgItem(m_hwnd, FGTA_ID_STOP_BTN),  m_running);
}

LRESULT CALLBACK CFgTestApp::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    CFgTestApp *self = (CFgTestApp *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    switch (msg) {
    case WM_NCCREATE:
        SetWindowLongPtrW(hwnd, GWLP_USERDATA,
            (LONG_PTR)((CREATESTRUCTW *)lp)->lpCreateParams);
        return DefWindowProcW(hwnd, msg, wp, lp);
    case WM_CREATE:
        self = (CFgTestApp *)((CREATESTRUCTW *)lp)->lpCreateParams;
        self->m_hwnd = hwnd;
        self->CreateControls(hwnd);
        self->UpdateButtons();
        self->Log(L"FilterGraph 测试台：选文件 → 启动，用相机/录音应用打开 FG 虚拟设备观察");
        return 0;
    case WM_COMMAND: {
        int id = LOWORD(wp), code = HIWORD(wp);
        if (code != BN_CLICKED || self == nullptr) break;
        if      (id == FGTA_ID_FILE_BTN)  self->OnSelectFile(hwnd);
        else if (id == FGTA_ID_START_BTN) self->OnStart(hwnd);
        else if (id == FGTA_ID_STOP_BTN)  self->OnStop();
        break;
    }
    case WM_DESTROY:
        if (self != nullptr) self->StopGraph();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int CFgTestApp::Run(HINSTANCE hInst, int nCmdShow, int argc, wchar_t **argv)
{
    if (argc > 1) {                     /* CLI 模式（参数与 TestHost 一致） */
        int rc = CliMain(argc, argv);   /* 输出走 CliOut，不需要 freopen */
        return rc;
    }

    WNDCLASSW wc;
    memset(&wc, 0, sizeof(wc));
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);   /* 属性系统/文件对话框需要 COM */
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = FGTA_FRAME_CLASS;
    RegisterClassW(&wc);

    RECT r = { 0, 0, FGTA_WIN_W, FGTA_WIN_H };
    AdjustWindowRect(&r, (WS_OVERLAPPEDWINDOW & ~(WS_THICKFRAME | WS_MAXIMIZEBOX)), FALSE);
    HWND hwnd = CreateWindowW(FGTA_FRAME_CLASS, FGTA_WINDOW_TITLE,
                              WS_OVERLAPPEDWINDOW & ~(WS_THICKFRAME | WS_MAXIMIZEBOX),
                              CW_USEDEFAULT, CW_USEDEFAULT,
                              r.right - r.left, r.bottom - r.top,
                              NULL, NULL, hInst, this);
    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    CoUninitialize();
    return 0;
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE hPrev, PWSTR lpCmdLine, int nCmdShow)
{
    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    (void)hPrev; (void)lpCmdLine;

    CFgTestApp app;
    int rc = app.Run(hInst, nCmdShow, argc, argv);
    if (argv != NULL) LocalFree(argv);
    return rc;
}
