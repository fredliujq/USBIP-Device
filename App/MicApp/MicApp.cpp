/* MicApp.exe —— 虚拟麦克风（UAC1）测试程序
 *
 * 定位与 CameraApp 一样：只做"挂载 → 观察 → 卸载"，不进后台、不改配置，
 * 用来验证 USBDeviceLib\Audio 这条链路本身对不对。
 *
 * 用法（需要管理员权限，VCamBus 驱动）：
 *   MicApp.exe                      默认：USB2.0 / 48kHz / 2ch / 16bit / 440Hz 30%，挂 10 秒
 *   MicApp.exe -stay                一直挂载，Ctrl+C 退出（推荐，便于在声音设置里观察）
 *   MicApp.exe -usb3                USB3.0(SuperSpeed) 总线
 *   MicApp.exe -rate 48000 -ch 2 -bits 16
 *   MicApp.exe -hz 440 -vol 30      正弦音 440Hz、30% 音量
 *   MicApp.exe -hz 0                静音
 *   MicApp.exe -pull                PULL 模式（由主机 URB 驱动取数，而非库内 1ms 节拍）
 *   MicApp.exe -port N              指定端口（0 = 自动）
 *   MicApp.exe -file "D:\test.mp3"   用音频文件作音源（自动重采样、循环播放）；
 *                                    不给 -file 则为库内合成音（正弦/静音）
 *   MicApp.exe -name "我的麦克风"    设备名
 *   MicApp.exe -run N               挂 N 秒后自动卸载（默认 10）
 *   MicApp.exe -?                   帮助
 *
 * 验证是否成功：
 *   1) Windows 声音设置 → 录音 → 出现新设备（名为 iProduct）；
 *   2) 对着它"听设备/测试"或直接用 ffmpeg/录音机录制，能看到电平（有正弦音）；
 *   3) 本程序会打印 SET_INTERFACE 开流 / 推流统计。
 */
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>

#include "vcam_audio.h"
#include "vcam_log.h"

#pragma comment(lib, "winmm.lib")

static volatile LONG g_quit = 0;

/* 控制台默认代码页是 936(GBK)，而库内日志与本程序字符串都是 UTF-8
 * （工程统一 /utf-8 编译）—— 直接 printf 会乱码。
 * 所以输出前先把 UTF-8 转成【控制台当前代码页】再写 stdout，
 * 这样 Win7(936) / Win10(936 或 65001) 都能正确显示中文。 */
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
    char    buf[2048];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    PrintU8(buf);
}

static void CALLBACK PrintLog(const char *msgUtf8, void *ctx)
{
    (void)ctx;
    if (msgUtf8) { PrintU8(msgUtf8); fputc('\n', stdout); fflush(stdout); }
}

static BOOL WINAPI OnCtrl(DWORD type)
{
    (void)type;
    InterlockedExchange(&g_quit, 1);
    return TRUE;
}

static void Usage(void)
{
    PrintfU8("MicApp —— 虚拟麦克风(UAC1) 测试程序（需管理员）\n"
           "  -port N    端口（0=自动，默认 0）\n"
           "  -usb2/-usb3 总线版本（默认 -usb2）\n"
           "  -rate N    采样率（默认 48000）\n"
           "  -ch N      声道数（默认 2）\n"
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

int wmain(int argc, wchar_t **argv)
{
    VCAM_MIC_DESC d;
    ULONG port = 0;
    int   usb3 = 0, pull = 0, stay = 0, runSec = 10;
    int   hz = 440, vol = 30;
    /* 默认单声道：立体声在本链路下暂不可用（见 vam_audio.c 的说明） */
    ULONG rate = 48000, ch = 1, bits = 16;
    const wchar_t *name = NULL;
    const wchar_t *file = NULL;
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

    VCamLogSetSink(&PrintLog, NULL);

    memset(&d, 0, sizeof(d));
    d.Port        = port;
    d.Usb3        = usb3 ? 1 : 0;
    d.SampleRate  = rate;
    d.Channels    = ch;
    d.Bits        = bits;
    d.IsoMode     = pull ? VCAM_MIC_ISO_PULL : VCAM_MIC_ISO_PUSH;
    d.ToneHz      = hz;
    d.TonePercent = vol;
    d.Name        = name;

    LONG r = VCamMicAdd(&d, &port);
    if (r != 0) {
        PrintfU8("挂载失败：0x%08lX（0xC0000035=端口被占用，0xC0000001=驱动不可用）\n",
               (unsigned long)r);
        return 1;
    }
    PrintfU8("已挂载：port=%lu  %luHz/%luch/%lubit  %lu B/ms  %s  tone=%dHz/%d%%\n",
           port, rate, ch, bits, VCamMicBytesPerMs(port),
           usb3 ? "USB3.0" : "USB2.0", hz, vol);
    if (file != NULL && file[0] != L'\0') {
        LONG rf = VCamMicSetFile(port, file);
        if (rf != 0)
            PrintfU8("警告：音源文件打不开（0x%08lX），仍用合成音。\n", (unsigned long)rf);
        else
            PrintfU8("音源：文件 %ls（循环播放）\n", file);
    }
    PrintfU8("请在 Windows 声音设置 → 录音 里查看设备；Ctrl+C 或等待自动卸载。\n");

    SetConsoleCtrlHandler(OnCtrl, TRUE);
    if (stay) {
        while (InterlockedCompareExchange(&g_quit, 0, 0) == 0) Sleep(250);
    } else {
        int t;
        for (t = 0; t < runSec * 4 && InterlockedCompareExchange(&g_quit, 0, 0) == 0; t++) {
            Sleep(250);
            if ((t % 4) == 0)
                PrintfU8("  [t=%d s] 主机开流 = %ld\n", t / 4, (long)VCamMicIsStreaming(port));
        }
    }

    PrintfU8("卸载 port=%lu ...\n", port);
    VCamMicRemove(port);
    PrintfU8("完成。\n");
    return 0;
}
