/* FgTestApp.h —— FilterGraph 测试台（仿 CameraApp：GUI 参数面板 + CLI 模式）
 * 所有声明集中在此：常量、控件 ID、CFgTestApp。实现见 FgTestApp.cpp。
 *
 * CLI 用法（与 TestHost 完全兼容）：
 *   FgTestApp <video-file> [uvc=h264|h265|mjpeg|yuy2] [seconds=30]
 *            [w=1920] [h=1080] [fps=30] [rate=44100] [ch=2] [volume=100]
 *   另附诊断子命令：FgTestApp probe <video-file>（打印探测到的媒体参数）
 * GUI：无参数启动，选文件/格式/分辨率/音频参数 → 启动/停止，日志窗口看过程。
 */
#pragma once
#include "vcam_fg.h"
#include <windows.h>
#include <string>

/* ---- 默认参数（CLI 缺省 + 控件初值） ---- */
static const int FGTA_DEFAULT_W      = 1920;
static const int FGTA_DEFAULT_H      = 1080;
static const int FGTA_DEFAULT_FPS    = 30;
static const int FGTA_DEFAULT_RATE   = 44100;
static const int FGTA_DEFAULT_CH     = 2;
static const int FGTA_DEFAULT_VOLUME = 100;
static const int FGTA_DEFAULT_SECONDS = 30;

static const wchar_t FGTA_CAM_NAME[]     = L"FG测试摄像头";
static const wchar_t FGTA_MIC_NAME[]     = L"FG测试麦克风";
static const wchar_t FGTA_FRAME_CLASS[]  = L"FgTestAppWnd";
static const wchar_t FGTA_WINDOW_TITLE[] = L"FilterGraph 测试台";
/* 框架 DLL 名随配置不同（Debug → -D，Release → -R）。
 * 【必须随配置切换】写死 fg-D.dll 时，Release 程序在按配置分目录后会直接加载
 * 失败（各目录只有自己那一套）；混在同一个目录时更隐蔽 —— 会静默加载 Debug
 * 框架，改了框架代码却测不到。 */
#ifdef _DEBUG
static const wchar_t FGTA_FRAMEWORK_DLL[] = L"fg-D.dll";
#else
static const wchar_t FGTA_FRAMEWORK_DLL[] = L"fg-R.dll";
#endif

/* ---- 窗口尺寸（客户区） ---- */
static const int FGTA_WIN_W = 514;
static const int FGTA_WIN_H = 460;

/* ---- 控件 ID ---- */
#define FGTA_ID_FILE_EDIT   1001
#define FGTA_ID_FILE_BTN    1002
#define FGTA_ID_FMT_CMB     1003
#define FGTA_ID_W_EDIT      1004
#define FGTA_ID_H_EDIT      1005
#define FGTA_ID_FPS_EDIT    1006
#define FGTA_ID_RATE_EDIT   1007
#define FGTA_ID_CH_EDIT     1008
#define FGTA_ID_VOL_EDIT    1009
#define FGTA_ID_START_BTN   1010
#define FGTA_ID_STOP_BTN    1011
#define FGTA_ID_LOG_EDIT    1012

/* 格式组合框：显示项 + FgVF_* 值（下标一一对应） */
static const wchar_t *const FGTA_FMT_ITEMS[] = { L"H.264", L"H.265", L"MJPEG", L"YUY2" };
static const int FGTA_FMT_CODES[] = { FgVF_H264, FgVF_H265, FgVF_MJPEG, FgVF_YUY2 };
static const int FGTA_FMT_COUNT = 4;
static const int FGTA_FMT_DEFAULT_SEL = 0;   /* 默认 H.264 */

/* 测试台主体：框架的加载/组链/启停 + GUI 交互 + CLI 解析 */
class CFgTestApp {
public:
    int Run(HINSTANCE hInst, int nCmdShow, int argc, wchar_t **argv);

private:
    /* ---- 图链控制（CLI/GUI 共用） ---- */
    bool StartGraph(const std::wstring &file, int w, int h, int fps, int eFmt,
                    int rate, int ch, int vol);
    void StopGraph();
    void Log(const wchar_t *fmt, ...);

    /* ---- CLI ---- */
    int  CliMain(int argc, wchar_t **argv);

    /* ---- GUI ---- */
    bool CreateControls(HWND hwnd);
    void OnStart(HWND hwnd);
    void OnStop();
    void OnSelectFile(HWND hwnd);
    void AutoFillParams(HWND hwnd, const wchar_t *path);   /* 读文件媒体参数自动填充 */
    void UpdateButtons();

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    HMODULE  m_hFg = nullptr;      /* fg-D.dll 句柄（动态加载，同 TestHost） */
    IFgMain *m_pMain = nullptr;    /* 框架主接口 */
    bool     m_running = false;
    HWND     m_hwnd = nullptr;
    HWND     m_hLog = nullptr;     /* 日志框（CLI 模式为空 → 打到控制台） */
};
