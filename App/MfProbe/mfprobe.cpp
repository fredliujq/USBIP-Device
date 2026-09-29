/* mfprobe.cpp —— Media Foundation 摄像头取流探针（P0 双格式预研 / 回归用）
 *
 * 用途：对 Windows MF 枚举到的 UVC 虚拟摄像头做自动化验收，回答：
 *   (1) MF 能否枚举到设备并创建 IMFMediaSource / IMFSourceReader（设备未被整机拒绝）；
 *   (2) 原生媒体类型列表是否同时含 MJPEG 与 H.264（两路格式是否都被 usbvideo 暴露）；
 *   (3) 默认媒体类型能否读到帧（= "不指定格式、直接按默认类型取流"这条路径能否出图）；
 *   (4) 信息性：逐个尝试把当前类型切到每种 MJPG/H264 类型并读 1 帧（P0 阶段
 *       H264 通道因内核未按 COMMIT 切换，payload 仍为 MJPEG，读帧结果仅供参照）。
 *
 * 用法：
 *   mfprobe.exe                 列出全部视频捕获设备（编号 + 友好名）
 *   mfprobe.exe <index>         对编号设备做上述深测
 *   mfprobe.exe -name "子串"    对友好名含子串的设备做上述深测
 *
 * 退出码：0=通过（枚举 OK 且默认出帧） 1=失败/未通过 2=参数/使用错误
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <wchar.h>
#include <stdio.h>
#include <locale.h>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mf.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")

#define TEST_TIMEOUT_MS   10000

/* ---- GUID 识别 ---- */
struct GuidMap { const GUID *g; const wchar_t *name; };
static const GuidMap g_guidNames[] = {
    { &MFVideoFormat_YUY2, L"YUY2" },
    { &MFVideoFormat_MJPG, L"MJPEG" },
    { &MFVideoFormat_H264, L"H.264" },
    { &MFVideoFormat_NV12, L"NV12" },
    { &MFVideoFormat_RGB24, L"RGB24" },
    { &MFVideoFormat_RGB32, L"RGB32" },
    { &MFVideoFormat_I420, L"I420" },
    { &MFVideoFormat_UYVY, L"UYVY" },
    { NULL, NULL }
};

static const wchar_t *GuidToName(REFGUID g)
{
    for (int i = 0; g_guidNames[i].g; i++)
        if (IsEqualGUID(g, *g_guidNames[i].g)) return g_guidNames[i].name;
    return L"?";
}

static void PrintGuid(REFGUID g)
{
    const wchar_t *n = GuidToName(g);
    if (wcscmp(n, L"?") != 0) { wprintf(L"%-8s", n); return; }
    OLECHAR s[48];
    StringFromGUID2(g, s, 48);
    wprintf(L"%ls", s);
}

/* ---- 媒体类型描述 ---- */
static void DumpMediaType(IMFMediaType *t, int idx)
{
    GUID sub = GUID_NULL;
    t->GetGUID(MF_MT_SUBTYPE, &sub);
    UINT32 w = 0, h = 0, stride = 0;
    MFGetAttributeSize(t, MF_MT_FRAME_SIZE, &w, &h);
    t->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride);
    UINT32 nr = 0, dr = 0;
    MFGetAttributeRatio(t, MF_MT_FRAME_RATE, &nr, &dr);
    wprintf(L"    [%d] ", idx);
    PrintGuid(sub);
    wprintf(L"  %ux%u @ %u/%u  stride=%d\n", w, h, nr, dr, (int)stride);
}

/* ---- 深测状态 ---- */
struct ReadCtx {
    IMFSourceReader *reader;
    DWORD stream;
    HRESULT hr;
    volatile LONG got;       /* 1 = ReadSample 已返回 */
    volatile LONG flags;
    DWORD bytes;             /* sample buffer 总长 */
    DWORD samplesRead;
};

static DWORD WINAPI ReadThread(LPVOID p)
{
    ReadCtx *c = (ReadCtx *)p;
    for (;;) {
        DWORD si = 0;
        DWORD flags = 0;
        LONGLONG ts = 0;
        IMFSample *s = NULL;
        HRESULT hr = c->reader->ReadSample(c->stream, 0, &si, &flags, &ts, &s);
        InterlockedExchange(&c->got, 1);
        c->hr = hr;
        c->flags = flags;
        if (FAILED(hr)) return 0;
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) return 0;
        if (!s) continue;   /* tick / 无数据帧：继续读到真正的一帧 */
        {
            IMFMediaBuffer *mb = NULL;
            if (SUCCEEDED(s->GetBufferByIndex(0, &mb))) {
                DWORD cur = 0;
                if (SUCCEEDED(mb->GetCurrentLength(&cur))) c->bytes = cur;
                mb->Release();
            }
            s->Release();
        }
        c->samplesRead++;
        if (c->samplesRead >= 1) return 0;   /* 读到 1 帧即视为出帧 */
    }
}

/* 在 worker 线程读 1 帧（带超时）。成功返回 0。 */
static int ReadOneFrame(IMFSourceReader *reader, DWORD stream, const wchar_t *tag)
{
    ReadCtx c;
    ZeroMemory(&c, sizeof(c));
    c.reader = reader;
    c.stream = stream;
    HANDLE h = CreateThread(NULL, 0, ReadThread, &c, 0, NULL);
    if (!h) { wprintf(L"    [%ls] CreateThread 失败\n", tag); return -1; }

    DWORD wait = WaitForSingleObject(h, TEST_TIMEOUT_MS);
    if (wait == WAIT_TIMEOUT) {
        /* 取消挂起的 ReadSample，避免线程泄漏影响后续 */
        reader->Flush(MF_SOURCE_READER_ALL_STREAMS);
        WaitForSingleObject(h, 3000);
        wprintf(L"    [%ls] 超时（%d ms 内未返回帧）\n", tag, TEST_TIMEOUT_MS);
        CloseHandle(h);
        return 1;
    }
    CloseHandle(h);

    if (FAILED(c.hr)) {
        wprintf(L"    [%ls] ReadSample 失败 hr=0x%08X\n", tag, (unsigned)c.hr);
        return 1;
    }
    wprintf(L"    [%ls] OK 读到 %u 帧, sample=%u bytes, flags=0x%X\n",
            tag, c.samplesRead, c.bytes, (unsigned)c.flags);
    return 0;
}

/* ---- 设备深测 ---- */
static int DeepTest(IMFActivate *act, const wchar_t *name)
{
    wprintf(L"=== 深测: %ls ===\n", name);
    HRESULT hr = S_OK;

    IMFMediaSource *src = NULL;
    hr = MFCreateDeviceSource(act, &src);
    if (FAILED(hr)) {
        wprintf(L"  MFCreateDeviceSource 失败 hr=0x%08X\n", (unsigned)hr);
        return 1;
    }

    IMFSourceReader *reader = NULL;
    hr = MFCreateSourceReaderFromMediaSource(src, NULL, &reader);
    src->Release();
    if (FAILED(hr)) {
        wprintf(L"  MFCreateSourceReaderFromMediaSource 失败 hr=0x%08X\n", (unsigned)hr);
        return 1;
    }
    wprintf(L"  源/读取器创建成功\n");

    /* 视频流编号：捕获源单视频流通常为 0 */
    const DWORD stream = 0;

    /* (2) 枚举原生媒体类型 */
    int hasMjpg = 0, hasH264 = 0;
    wprintf(L"  原生媒体类型:\n");
    for (DWORD i = 0;; i++) {
        IMFMediaType *t = NULL;
        hr = reader->GetNativeMediaType(stream, i, &t);
        if (hr == MF_E_NO_MORE_TYPES) break;
        if (FAILED(hr)) { wprintf(L"    [%u] 枚举失败 hr=0x%08X\n", i, (unsigned)hr); break; }
        GUID sub = GUID_NULL;
        t->GetGUID(MF_MT_SUBTYPE, &sub);
        if (IsEqualGUID(sub, MFVideoFormat_MJPG)) hasMjpg = 1;
        if (IsEqualGUID(sub, MFVideoFormat_H264)) hasH264 = 1;
        DumpMediaType(t, (int)i);
        t->Release();
    }
    wprintf(L"  含 MJPEG=%d  含 H.264=%d\n", hasMjpg, hasH264);

    /* (3) 默认路径出帧：不指定类型直接读（SourceReader 自动选默认类型），
     *     与系统相机/设置等“不指定格式的应用”行为对齐。 */
    int ok = 0;
    wprintf(L"  默认路径（不指定类型直接读）:\n");
    ok = (ReadOneFrame(reader, stream, L"默认读帧") == 0);
    {
        IMFMediaType *ct = NULL;
        if (SUCCEEDED(reader->GetCurrentMediaType(stream, &ct)) && ct) {
            GUID sub = GUID_NULL;
            ct->GetGUID(MF_MT_SUBTYPE, &sub);
            wprintf(L"  实际生效类型: ");
            PrintGuid(sub);
            wprintf(L"\n");
            ct->Release();
        }
    }

    /* (4) 信息性：逐个试 MJPG/H264 原生类型（P0 下 H264 通道未切 payload） */
    if (hasMjpg || hasH264) {
        wprintf(L"  逐类型尝试 (参照):\n");
        for (DWORD i = 0;; i++) {
            IMFMediaType *t = NULL;
            hr = reader->GetNativeMediaType(stream, i, &t);
            if (hr == MF_E_NO_MORE_TYPES) break;
            if (FAILED(hr)) break;
            GUID sub = GUID_NULL;
            t->GetGUID(MF_MT_SUBTYPE, &sub);
            if (IsEqualGUID(sub, MFVideoFormat_MJPG) || IsEqualGUID(sub, MFVideoFormat_H264)) {
                hr = reader->SetCurrentMediaType(stream, NULL, t);
                if (FAILED(hr)) {
                    wprintf(L"    [类型%u %ls] Set 失败 hr=0x%08X\n", i, GuidToName(sub), (unsigned)hr);
                } else {
                    const wchar_t *tag = IsEqualGUID(sub, MFVideoFormat_MJPG) ? L"MJPG读帧" : L"H264读帧";
                    ReadOneFrame(reader, stream, tag);
                }
            }
            t->Release();
        }
    }

    reader->Release();
    return ok ? 0 : 1;
}

/* ---- 主入口 ---- */
static int ListDevices(void)
{
    IMFAttributes *cfg = NULL;
    MFCreateAttributes(&cfg, 1);
    if (!cfg) return 1;
    cfg->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);

    IMFActivate **devs = NULL;
    UINT32 count = 0;
    HRESULT hr = MFEnumDeviceSources(cfg, &devs, &count);
    cfg->Release();
    if (FAILED(hr)) {
        wprintf(L"MFEnumDeviceSources 失败 hr=0x%08X\n", (unsigned)hr);
        return 1;
    }
    wprintf(L"视频捕获设备 %u 个:\n", count);
    for (UINT32 i = 0; i < count; i++) {
        LPWSTR fn = NULL;
        UINT32 n = 0;
        devs[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &fn, &n);
        wprintf(L"  [%u] %ls\n", i, fn ? fn : L"(无友好名)");
        if (fn) CoTaskMemFree(fn);
    }
    for (UINT32 i = 0; i < count; i++) devs[i]->Release();
    CoTaskMemFree(devs);
    return count > 0 ? 0 : 1;
}

/* 主流程：解析参数后执行深测，返回退出码。 */
static int RunSelection(int argc, wchar_t **argv)
{
    /* 无参 → 仅列出设备 */
    if (argc < 2) return ListDevices();

    /* 选设备 */
    int wantIndex = -1;
    const wchar_t *nameSub = NULL;
    if (_wcsicmp(argv[1], L"-name") == 0 && argc >= 3) nameSub = argv[2];
    else wantIndex = _wtoi(argv[1]);

    IMFAttributes *cfg = NULL;
    IMFActivate **devs = NULL;
    UINT32 count = 0;
    int rc = 1;
    int hitFound = 0;

    if (FAILED(MFCreateAttributes(&cfg, 1))) {
        wprintf(L"MFCreateAttributes 失败\n");
        return 1;
    }
    cfg->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);

    if (FAILED(MFEnumDeviceSources(cfg, &devs, &count))) {
        wprintf(L"MFEnumDeviceSources 失败\n");
        goto done;
    }

    for (UINT32 i = 0; i < count && !hitFound; i++) {
        LPWSTR fn = NULL;
        UINT32 n = 0;
        devs[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &fn, &n);
        int hit = nameSub ? (fn && wcsstr(fn, nameSub) != NULL) : ((int)i == wantIndex);
        if (hit) {
            hitFound = 1;
            rc = DeepTest(devs[i], fn ? fn : L"(?)");
        }
        if (fn) CoTaskMemFree(fn);
    }
    if (!hitFound) wprintf(L"未找到匹配设备（共 %u 个）\n", count);

done:
    if (cfg) cfg->Release();
    if (devs) {
        for (UINT32 i = 0; i < count; i++) devs[i]->Release();
        CoTaskMemFree(devs);
    }
    return rc;
}

int wmain(int argc, wchar_t **argv)
{
    /* 默认 C locale 下 wprintf 的多字节转换会把中文输出整体吞掉；
     * 置为系统默认（本项目为 936/GBK）。 */
    setlocale(LC_ALL, "");
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(hr)) { wprintf(L"CoInitializeEx 失败 0x%08X\n", (unsigned)hr); return 1; }
    hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
    if (FAILED(hr)) { wprintf(L"MFStartup 失败 0x%08X\n", (unsigned)hr); CoUninitialize(); return 1; }

    int rc = RunSelection(argc, argv);

    MFShutdown();
    CoUninitialize();
    return rc;
}
