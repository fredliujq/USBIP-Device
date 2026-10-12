#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commdlg.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>
#include <ksmedia.h>
#include <propvarutil.h>
#include <shellapi.h>

#include "usbip_mic.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "propsys.lib")

namespace {

constexpr UINT WM_LOG_LINE = WM_APP + 1;
constexpr UINT WM_TEST_DONE = WM_APP + 2;
constexpr wchar_t kDeviceName[] = L"QV USB/IP Virtual Microphone";

enum ControlId {
    IdFile = 1001,
    IdBrowse,
    IdRate,
    IdChannels,
    IdBits,
    IdCodec,
    IdDuration,
    IdPort,
    IdStart,
    IdTest,
    IdStatus,
    IdLog
};

std::wstring executableDirectory()
{
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring value(path);
    const size_t slash = value.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"." : value.substr(0, slash);
}

std::wstring utf8ToWide(const std::string& input)
{
    if (input.empty())
        return {};
    const int count = MultiByteToWideChar(CP_UTF8, 0, input.data(),
                                           static_cast<int>(input.size()),
                                           nullptr, 0);
    std::wstring output(static_cast<size_t>(count), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, input.data(), static_cast<int>(input.size()),
                        output.data(), count);
    return output;
}

std::string wideToUtf8(const std::wstring& input)
{
    if (input.empty())
        return {};
    const int count = WideCharToMultiByte(CP_UTF8, 0, input.data(),
                                           static_cast<int>(input.size()),
                                           nullptr, 0, nullptr, nullptr);
    std::string output(static_cast<size_t>(count), '\0');
    WideCharToMultiByte(CP_UTF8, 0, input.data(), static_cast<int>(input.size()),
                        output.data(), count, nullptr, nullptr);
    return output;
}

std::wstring windowText(HWND window)
{
    const int length = GetWindowTextLengthW(window);
    std::wstring text(static_cast<size_t>(length + 1), L'\0');
    if (length != 0)
        GetWindowTextW(window, text.data(), length + 1);
    text.resize(static_cast<size_t>(length));
    return text;
}

void appendEditLine(HWND edit, const std::wstring& text)
{
    if (edit == nullptr)
        return;
    const int length = GetWindowTextLengthW(edit);
    SendMessageW(edit, EM_SETSEL, length, length);
    std::wstring line = text;
    line += L"\r\n";
    SendMessageW(edit, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(line.c_str()));
    SendMessageW(edit, EM_SCROLLCARET, 0, 0);
}

struct Api {
    HMODULE module = nullptr;
    decltype(&UsbipMicProbeFile) probe = nullptr;
    decltype(&UsbipMicAnalyzeFile) analyze = nullptr;
    decltype(&UsbipMicCreate) create = nullptr;
    decltype(&UsbipMicDestroy) destroy = nullptr;
    decltype(&UsbipMicStart) start = nullptr;
    decltype(&UsbipMicStop) stop = nullptr;
    decltype(&UsbipMicGetStats) stats = nullptr;
    decltype(&UsbipMicVersion) version = nullptr;

    bool load(std::wstring& error)
    {
#ifdef _DEBUG
        const wchar_t* libraryName = L"usbip_mic-D.dll";
#else
        const wchar_t* libraryName = L"usbip_mic-R.dll";
#endif
        const std::wstring path = executableDirectory() + L"\\" + libraryName;
        module = LoadLibraryW(path.c_str());
        if (module == nullptr) {
            error = L"无法加载 " + path + L"，错误码 " + std::to_wstring(GetLastError());
            return false;
        }
#define LOAD_API(member, symbol) member = reinterpret_cast<decltype(member)>(GetProcAddress(module, symbol))
        LOAD_API(probe, "UsbipMicProbeFile");
        LOAD_API(analyze, "UsbipMicAnalyzeFile");
        LOAD_API(create, "UsbipMicCreate");
        LOAD_API(destroy, "UsbipMicDestroy");
        LOAD_API(start, "UsbipMicStart");
        LOAD_API(stop, "UsbipMicStop");
        LOAD_API(stats, "UsbipMicGetStats");
        LOAD_API(version, "UsbipMicVersion");
#undef LOAD_API
        if (probe == nullptr || analyze == nullptr || create == nullptr ||
            destroy == nullptr || start == nullptr || stop == nullptr ||
            stats == nullptr || version == nullptr) {
            error = L"动态库导出表不完整";
            FreeLibrary(module);
            module = nullptr;
            return false;
        }
        return true;
    }

    ~Api()
    {
        if (module != nullptr)
            FreeLibrary(module);
    }
};

bool containsInsensitive(std::wstring text, std::wstring value)
{
    std::transform(text.begin(), text.end(), text.begin(), towlower);
    std::transform(value.begin(), value.end(), value.begin(), towlower);
    return text.find(value) != std::wstring::npos;
}

std::wstring propertyString(IPropertyStore* store, REFPROPERTYKEY key)
{
    PROPVARIANT value;
    PropVariantInit(&value);
    std::wstring result;
    if (SUCCEEDED(store->GetValue(key, &value)) && value.vt == VT_LPWSTR &&
        value.pwszVal != nullptr)
        result = value.pwszVal;
    PropVariantClear(&value);
    return result;
}

IMMDevice* findCaptureDevice(IMMDeviceEnumerator* enumerator,
                             const std::wstring& wanted,
                             std::wstring& actualName)
{
    IMMDeviceCollection* collection = nullptr;
    if (FAILED(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE,
                                               &collection)) || collection == nullptr)
        return nullptr;
    UINT count = 0;
    collection->GetCount(&count);
    IMMDevice* found = nullptr;
    for (UINT i = 0; i < count; ++i) {
        IMMDevice* device = nullptr;
        if (FAILED(collection->Item(i, &device)) || device == nullptr)
            continue;
        IPropertyStore* store = nullptr;
        std::wstring name;
        if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &store)) && store != nullptr) {
            name = propertyString(store, PKEY_Device_FriendlyName);
            store->Release();
        }
        if (containsInsensitive(name, wanted)) {
            actualName = name;
            found = device;
            break;
        }
        device->Release();
    }
    collection->Release();
    return found;
}

struct CaptureMetrics {
    bool ok = false;
    std::wstring deviceName;
    uint32_t sampleRate = 0;
    uint32_t channels = 0;
    uint64_t frames = 0;
    uint64_t discontinuities = 0;
    uint64_t silentPackets = 0;
    double durationSeconds = 0.0;
    double rmsDbfs = -240.0;
    double peakDbfs = -240.0;
    double dcOffset = 0.0;
    double zeroCrossingRate = 0.0;
    double clippingRatio = 0.0;
    std::wstring error;
};

double readSample(const BYTE* frame, WORD formatTag, WORD bits,
                  WORD validBits, UINT channel)
{
    const unsigned bytes = bits / 8u;
    const BYTE* source = frame + static_cast<size_t>(channel) * bytes;
    if (formatTag == WAVE_FORMAT_IEEE_FLOAT && bits == 32) {
        float value = 0.0f;
        std::memcpy(&value, source, sizeof(value));
        return std::clamp<double>(value, -1.5, 1.5);
    }
    if (formatTag != WAVE_FORMAT_PCM)
        return 0.0;
    if (bits == 16) {
        int16_t value = 0;
        std::memcpy(&value, source, sizeof(value));
        return static_cast<double>(value) / 32768.0;
    }
    if (bits == 24) {
        int32_t value = source[0] | (source[1] << 8) | (source[2] << 16);
        if ((value & 0x800000) != 0)
            value |= ~0xFFFFFF;
        return static_cast<double>(value) / 8388608.0;
    }
    if (bits == 32) {
        int32_t value = 0;
        std::memcpy(&value, source, sizeof(value));
        const int shift = validBits > 0 && validBits < 32 ? 32 - validBits : 0;
        if (shift != 0)
            value >>= shift;
        const double scale = std::ldexp(1.0, validBits > 0 ? validBits - 1 : 31);
        return static_cast<double>(value) / scale;
    }
    return 0.0;
}

CaptureMetrics captureMicrophone(const std::wstring& deviceName, int seconds,
                                 int waitSeconds)
{
    CaptureMetrics result;
    HRESULT initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool uninitialize = SUCCEEDED(initialized);
    if (FAILED(initialized) && initialized != RPC_E_CHANGED_MODE) {
        result.error = L"COM 初始化失败";
        return result;
    }

    IMMDeviceEnumerator* enumerator = nullptr;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                   __uuidof(IMMDeviceEnumerator),
                                   reinterpret_cast<void**>(&enumerator));
    if (FAILED(hr) || enumerator == nullptr) {
        result.error = L"无法创建音频设备枚举器";
        if (uninitialize) CoUninitialize();
        return result;
    }

    IMMDevice* device = nullptr;
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(waitSeconds) * 1000u;
    while (GetTickCount64() < deadline && device == nullptr) {
        device = findCaptureDevice(enumerator, deviceName, result.deviceName);
        if (device == nullptr)
            Sleep(250);
    }
    if (device == nullptr) {
        result.error = L"Windows 未枚举出目标麦克风端点";
        enumerator->Release();
        if (uninitialize) CoUninitialize();
        return result;
    }

    IAudioClient* client = nullptr;
    hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                           reinterpret_cast<void**>(&client));
    WAVEFORMATEX* format = nullptr;
    if (SUCCEEDED(hr))
        hr = client->GetMixFormat(&format);

    WORD tag = format != nullptr ? format->wFormatTag : 0;
    WORD validBits = format != nullptr ? format->wBitsPerSample : 0;
    if (format != nullptr && tag == WAVE_FORMAT_EXTENSIBLE && format->cbSize >= 22) {
        const auto* extensible = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(format);
        validBits = extensible->Samples.wValidBitsPerSample;
        if (IsEqualGUID(extensible->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT))
            tag = WAVE_FORMAT_IEEE_FLOAT;
        else if (IsEqualGUID(extensible->SubFormat, KSDATAFORMAT_SUBTYPE_PCM))
            tag = WAVE_FORMAT_PCM;
    }
    if (SUCCEEDED(hr) && tag != WAVE_FORMAT_PCM && tag != WAVE_FORMAT_IEEE_FLOAT)
        hr = AUDCLNT_E_UNSUPPORTED_FORMAT;
    if (SUCCEEDED(hr))
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 10000000, 0,
                                format, nullptr);

    IAudioCaptureClient* capture = nullptr;
    if (SUCCEEDED(hr))
        hr = client->GetService(__uuidof(IAudioCaptureClient),
                                reinterpret_cast<void**>(&capture));
    if (FAILED(hr) || capture == nullptr) {
        result.error = L"WASAPI 无法打开麦克风，HRESULT=0x";
        wchar_t code[16];
        swprintf_s(code, L"%08X", static_cast<unsigned>(hr));
        result.error += code;
        if (format) CoTaskMemFree(format);
        if (client) client->Release();
        device->Release();
        enumerator->Release();
        if (uninitialize) CoUninitialize();
        return result;
    }

    result.sampleRate = format->nSamplesPerSec;
    result.channels = format->nChannels;
    long double sumSquares = 0.0;
    long double sum = 0.0;
    double peak = 0.0;
    uint64_t crossings = 0;
    uint64_t clipped = 0;
    double previous = 0.0;
    bool havePrevious = false;

    hr = client->Start();
    const ULONGLONG captureDeadline = GetTickCount64() + static_cast<ULONGLONG>(seconds) * 1000u;
    while (SUCCEEDED(hr) && GetTickCount64() < captureDeadline) {
        UINT32 packetFrames = 0;
        hr = capture->GetNextPacketSize(&packetFrames);
        if (FAILED(hr))
            break;
        if (packetFrames == 0) {
            Sleep(3);
            continue;
        }
        BYTE* data = nullptr;
        UINT32 frames = 0;
        DWORD flags = 0;
        hr = capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
        if (FAILED(hr))
            break;
        if ((flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) != 0)
            ++result.discontinuities;
        if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0)
            ++result.silentPackets;
        for (UINT32 frameIndex = 0; frameIndex < frames; ++frameIndex) {
            double mono = 0.0;
            if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) == 0 && data != nullptr) {
                const BYTE* frame = data + static_cast<size_t>(frameIndex) * format->nBlockAlign;
                for (WORD channel = 0; channel < format->nChannels; ++channel)
                    mono += readSample(frame, tag, format->wBitsPerSample,
                                       validBits, channel);
                mono /= std::max<WORD>(format->nChannels, 1);
            }
            sumSquares += mono * mono;
            sum += mono;
            peak = std::max(peak, std::abs(mono));
            if (std::abs(mono) >= 0.999)
                ++clipped;
            if (havePrevious && ((previous < 0.0 && mono >= 0.0) ||
                                 (previous >= 0.0 && mono < 0.0)))
                ++crossings;
            previous = mono;
            havePrevious = true;
        }
        result.frames += frames;
        capture->ReleaseBuffer(frames);
    }
    client->Stop();

    if (result.frames != 0) {
        const double rms = std::sqrt(static_cast<double>(sumSquares / result.frames));
        result.durationSeconds = static_cast<double>(result.frames) / result.sampleRate;
        result.rmsDbfs = 20.0 * std::log10(std::max(rms, 1.0e-12));
        result.peakDbfs = 20.0 * std::log10(std::max(peak, 1.0e-12));
        result.dcOffset = static_cast<double>(sum / result.frames);
        result.zeroCrossingRate = result.frames > 1
            ? static_cast<double>(crossings) / static_cast<double>(result.frames - 1) : 0.0;
        result.clippingRatio = static_cast<double>(clipped) / result.frames;
        result.ok = SUCCEEDED(hr);
    } else {
        result.error = L"WASAPI 未捕获到任何音频帧";
    }

    capture->Release();
    CoTaskMemFree(format);
    client->Release();
    device->Release();
    enumerator->Release();
    if (uninitialize) CoUninitialize();
    return result;
}

struct QualityResult {
    bool passed = false;
    std::wstring text;
};

QualityResult evaluateQuality(Api& api, USBIP_MIC_HANDLE handle,
                              const std::wstring& filePath,
                              uint32_t rate, uint32_t channels,
                              int captureSeconds)
{
    QualityResult result;
    USBIP_MIC_AUDIO_METRICS expected{};
    expected.structSize = sizeof(expected);
    const int analyzeResult = api.analyze(filePath.c_str(), rate, channels,
                                           captureSeconds, &expected);
    CaptureMetrics captured = captureMicrophone(kDeviceName, captureSeconds, 20);
    USBIP_MIC_STATS stats{};
    stats.structSize = sizeof(stats);
    api.stats(handle, &stats);

    std::wostringstream report;
    report << std::fixed << std::setprecision(2);
    if (!captured.ok) {
        report << L"自动测试失败：" << captured.error;
        result.text = report.str();
        return result;
    }
    report << L"端点：" << captured.deviceName << L"\r\n"
           << L"捕获：" << captured.sampleRate << L" Hz / " << captured.channels
           << L" ch，" << captured.durationSeconds << L" 秒\r\n"
           << L"电平：RMS " << captured.rmsDbfs << L" dBFS，峰值 "
           << captured.peakDbfs << L" dBFS，过零率 "
           << captured.zeroCrossingRate << L"，直流 " << captured.dcOffset << L"\r\n"
           << L"连续性：不连续标记 " << captured.discontinuities
           << L"，静音包 " << captured.silentPackets << L"，削波率 "
           << captured.clippingRatio * 100.0 << L"%\r\n"
           << L"传输：" << stats.isoRequests << L" URB，" << stats.isoPackets
           << L" 包，" << stats.audioBytes << L" 字节，欠载 "
           << stats.sourceUnderruns << L"\r\n";

    bool passed = captured.durationSeconds >= captureSeconds * 0.75 &&
                  captured.rmsDbfs > -65.0 &&
                  captured.peakDbfs < 0.5 &&
                  std::abs(captured.dcOffset) < 0.15 &&
                  captured.clippingRatio < 0.05 &&
                  captured.discontinuities <= static_cast<uint64_t>(captureSeconds * 25) &&
                  stats.audioBytes >= static_cast<uint64_t>(rate) * channels * 2u *
                                      static_cast<uint64_t>(captureSeconds) / 2u &&
                  stats.sourceUnderruns <= 2;
    if (analyzeResult == USBIP_MIC_OK) {
        const double rmsDifference = std::abs(captured.rmsDbfs - expected.rmsDbfs);
        bool spectralShape = true;
        if (expected.zeroCrossingRate > 0.002) {
            const double ratio = captured.zeroCrossingRate / expected.zeroCrossingRate;
            spectralShape = ratio >= 0.25 && ratio <= 4.0;
        }
        passed = passed && rmsDifference <= 12.0 && spectralShape;
        report << L"源文件：RMS " << expected.rmsDbfs << L" dBFS，峰值 "
               << expected.peakDbfs << L" dBFS，过零率 "
               << expected.zeroCrossingRate << L"\r\n"
               << L"RMS 差值：" << rmsDifference << L" dB\r\n";
    } else {
        passed = false;
        report << L"源文件基准分析失败\r\n";
    }
    report << (passed ? L"结论：通过，虚拟麦克风有声且音频指标正常。"
                      : L"结论：未通过，存在静音、欠载、失真或时长异常。 ");
    result.passed = passed;
    result.text = report.str();
    return result;
}

struct AppState {
    Api api;
    HWND window = nullptr;
    HWND fileEdit = nullptr;
    HWND logEdit = nullptr;
    USBIP_MIC_HANDLE handle = nullptr;
    uint16_t tcpPort = 3240;
    uint32_t rate = 48000;
    uint32_t channels = 1;
    std::wstring filePath;
    std::atomic<bool> busy{false};
    std::thread worker;
};

AppState* g_app = nullptr;

void USBIP_MIC_CALL uiLogCallback(const char* message, void* context)
{
    AppState* app = static_cast<AppState*>(context);
    if (app == nullptr || app->window == nullptr || message == nullptr)
        return;
    auto* line = new std::wstring(utf8ToWide(message));
    PostMessageW(app->window, WM_LOG_LINE, 0, reinterpret_cast<LPARAM>(line));
}

bool probeSelectedFile(AppState& app, const std::wstring& filePath)
{
    USBIP_MIC_FILE_INFO info{};
    info.structSize = sizeof(info);
    if (app.api.probe(filePath.c_str(), &info) != USBIP_MIC_OK) {
        MessageBoxW(app.window, L"文件打不开或不包含音频流。", L"音频文件无效",
                    MB_ICONERROR);
        return false;
    }
    app.filePath = filePath;
    app.rate = std::clamp<uint32_t>(info.sampleRate, 8000, 96000);
    app.channels = std::clamp<uint32_t>(info.channels, 1, 2);
    SetWindowTextW(app.fileEdit, filePath.c_str());
    SetDlgItemTextW(app.window, IdRate, std::to_wstring(app.rate).c_str());
    SetDlgItemTextW(app.window, IdChannels,
                    (std::to_wstring(app.channels) + (info.channels > 2 ? L"（自动下混）" : L"")).c_str());
    SetDlgItemTextW(app.window, IdBits, L"16（USB PCM）");
    SetDlgItemTextW(app.window, IdCodec, utf8ToWide(info.codec).c_str());
    std::wostringstream duration;
    duration << std::fixed << std::setprecision(2) << info.durationMs / 1000.0 << L" 秒";
    SetDlgItemTextW(app.window, IdDuration, duration.str().c_str());
    appendEditLine(app.logEdit, L"已读取文件参数并自动填充设备格式。");
    return true;
}

bool startCurrent(AppState& app)
{
    if (app.handle != nullptr)
        return true;
    const std::wstring entered = windowText(app.fileEdit);
    if (entered.empty()) {
        MessageBoxW(app.window, L"请先选择一个包含音频的文件。", L"提示", MB_ICONINFORMATION);
        return false;
    }
    if (entered != app.filePath && !probeSelectedFile(app, entered))
        return false;

    BOOL translated = FALSE;
    UINT port = GetDlgItemInt(app.window, IdPort, &translated, FALSE);
    if (!translated || port < 1024 || port > 65535) {
        MessageBoxW(app.window, L"TCP 端口必须在 1024 到 65535 之间。", L"参数错误", MB_ICONERROR);
        return false;
    }
    app.tcpPort = static_cast<uint16_t>(port);
    app.handle = app.api.create();
    if (app.handle == nullptr)
        return false;

    USBIP_MIC_CONFIG config{};
    config.structSize = sizeof(config);
    config.tcpPort = app.tcpPort;
    config.idVendor = 0xBB20;
    config.idProduct = 0xCC20;
    config.sampleRate = app.rate;
    config.channels = app.channels;
    config.bitsPerSample = 16;
    config.loop = 1;
    config.initialVolumePercent = 100;
    config.deviceName = kDeviceName;
    config.filePath = app.filePath.c_str();
    config.logCallback = uiLogCallback;
    config.logContext = &app;
    const int started = app.api.start(app.handle, &config);
    if (started != USBIP_MIC_OK) {
        app.api.destroy(app.handle);
        app.handle = nullptr;
        MessageBoxW(app.window, L"麦克风服务启动失败，请查看日志。", L"启动失败", MB_ICONERROR);
        return false;
    }

    SetDlgItemTextW(app.window, IdStatus, L"服务运行中 · 等待客户端开流");
    EnableWindow(GetDlgItem(app.window, IdStart), FALSE);
    EnableWindow(GetDlgItem(app.window, IdTest), TRUE);
    EnableWindow(GetDlgItem(app.window, IdBrowse), FALSE);
    EnableWindow(GetDlgItem(app.window, IdPort), FALSE);
    EnableWindow(app.fileEdit, FALSE);
    appendEditLine(app.logEdit,
        L"服务和设备已注册；客户端开流时自动打开文件，停流时自动关闭文件。");
    return true;
}

void shutdownCurrent(AppState& app)
{
    if (app.handle == nullptr)
        return;
    app.api.stop(app.handle);
    app.api.destroy(app.handle);
    app.handle = nullptr;
}

HWND addControl(HWND parent, DWORD exStyle, const wchar_t* cls,
                const wchar_t* text, DWORD style, int x, int y, int w, int h,
                int id, HFONT font)
{
    HWND control = CreateWindowExW(exStyle, cls, text, style | WS_CHILD | WS_VISIBLE,
        x, y, w, h, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
        GetModuleHandleW(nullptr), nullptr);
    SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
    return control;
}

LRESULT CALLBACK windowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    AppState& app = *g_app;
    switch (message) {
    case WM_CREATE: {
        app.window = window;
        HFONT font = CreateFontW(-16, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        HFONT titleFont = CreateFontW(-25, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        addControl(window, 0, L"STATIC", L"USB/IP 虚拟麦克风测试工具",
                   SS_LEFT, 24, 18, 500, 34, 0, titleFont);
        addControl(window, 0, L"STATIC",
                   L"服务和设备保持运行；客户端开流才打开文件推流，停流自动关闭文件。",
                   SS_LEFT, 24, 52, 700, 24, 0, font);
        addControl(window, 0, L"STATIC", L"音频文件", SS_LEFT,
                   24, 91, 90, 24, 0, font);
        app.fileEdit = addControl(window, WS_EX_CLIENTEDGE, L"EDIT", L"",
                   ES_AUTOHSCROLL | WS_TABSTOP, 24, 116, 610, 30, IdFile, font);
        addControl(window, 0, L"BUTTON", L"选择文件…", BS_PUSHBUTTON | WS_TABSTOP,
                   646, 115, 105, 32, IdBrowse, font);

        const wchar_t* labels[] = {L"采样率", L"声道", L"传输位深", L"源编码", L"时长"};
        const int ids[] = {IdRate, IdChannels, IdBits, IdCodec, IdDuration};
        for (int i = 0; i < 5; ++i) {
            const int x = 24 + i * 145;
            addControl(window, 0, L"STATIC", labels[i], SS_LEFT,
                       x, 162, 120, 21, 0, font);
            addControl(window, WS_EX_CLIENTEDGE, L"STATIC", L"—",
                       SS_LEFT | SS_CENTERIMAGE, x, 184, 130, 29, ids[i], font);
        }
        addControl(window, 0, L"STATIC", L"TCP 端口", SS_LEFT,
                   24, 231, 80, 22, 0, font);
        addControl(window, WS_EX_CLIENTEDGE, L"EDIT", L"3240",
                   ES_NUMBER | ES_AUTOHSCROLL | WS_TABSTOP,
                   104, 226, 90, 30, IdPort, font);
        addControl(window, 0, L"STATIC", L"设备名：QV USB/IP Virtual Microphone",
                   SS_LEFT | SS_CENTERIMAGE, 220, 226, 400, 30, 0, font);

        addControl(window, 0, L"BUTTON", L"启动服务", BS_DEFPUSHBUTTON | WS_TABSTOP,
                   24, 273, 140, 38, IdStart, font);
        HWND test = addControl(window, 0, L"BUTTON", L"检测已连接设备", BS_PUSHBUTTON | WS_TABSTOP,
                   176, 273, 160, 38, IdTest, font);
        EnableWindow(test, FALSE);
        addControl(window, 0, L"STATIC", L"服务未启动", SS_LEFT | SS_CENTERIMAGE,
                   470, 273, 280, 38, IdStatus, font);
        addControl(window, 0, L"STATIC", L"运行日志与检测结果", SS_LEFT,
                   24, 330, 200, 22, 0, font);
        app.logEdit = addControl(window, WS_EX_CLIENTEDGE, L"EDIT", L"",
                   ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY | WS_VSCROLL,
                   24, 354, 727, 185, IdLog, font);
        appendEditLine(app.logEdit, L"动态库版本：" + utf8ToWide(app.api.version()));
        return 0;
    }
    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case IdBrowse: {
            wchar_t file[MAX_PATH] = {};
            OPENFILENAMEW dialog{sizeof(dialog)};
            dialog.hwndOwner = window;
            dialog.lpstrFile = file;
            dialog.nMaxFile = MAX_PATH;
            dialog.lpstrFilter = L"音频和视频文件\0*.wav;*.mp3;*.aac;*.m4a;*.flac;*.ogg;*.opus;*.wma;*.mp4;*.mkv;*.mov;*.avi\0所有文件\0*.*\0";
            dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_EXPLORER;
            if (GetOpenFileNameW(&dialog))
                probeSelectedFile(app, file);
            return 0;
        }
        case IdStart:
            startCurrent(app);
            return 0;
        case IdTest:
            if (app.handle == nullptr || app.busy.exchange(true))
                return 0;
            EnableWindow(GetDlgItem(window, IdTest), FALSE);
            SetDlgItemTextW(window, IdStatus, L"正在自动采集并分析…");
            if (app.worker.joinable())
                app.worker.join();
            app.worker = std::thread([&app]() {
                QualityResult result = evaluateQuality(app.api, app.handle,
                    app.filePath, app.rate, app.channels, 5);
                auto* posted = new QualityResult(std::move(result));
                PostMessageW(app.window, WM_TEST_DONE, 0,
                             reinterpret_cast<LPARAM>(posted));
            });
            return 0;
        }
        break;
    case WM_LOG_LINE: {
        auto* line = reinterpret_cast<std::wstring*>(lParam);
        if (line != nullptr) {
            appendEditLine(app.logEdit, *line);
            delete line;
        }
        return 0;
    }
    case WM_TEST_DONE: {
        auto* result = reinterpret_cast<QualityResult*>(lParam);
        if (app.worker.joinable())
            app.worker.join();
        app.busy.store(false);
        EnableWindow(GetDlgItem(window, IdTest), TRUE);
        if (result != nullptr) {
            appendEditLine(app.logEdit, result->text);
            SetDlgItemTextW(window, IdStatus,
                result->passed ? L"检测通过 · 有声且指标正常" : L"检测未通过 · 查看日志");
            MessageBoxW(window, result->text.c_str(),
                        result->passed ? L"自动检测通过" : L"自动检测未通过",
                        result->passed ? MB_ICONINFORMATION : MB_ICONWARNING);
            delete result;
        }
        return 0;
    }
    case WM_CLOSE:
        if (app.busy.load()) {
            MessageBoxW(window, L"自动检测正在进行，请等待检测结束。", L"提示", MB_ICONINFORMATION);
            return 0;
        }
        shutdownCurrent(app);
        DestroyWindow(window);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

int runAutomatic(Api& api, const std::wstring& filePath,
                 const std::wstring& reportPath)
{
    std::ofstream report(reportPath, std::ios::trunc | std::ios::binary);
    const auto writeReport = [&report](const std::wstring& text) {
        report << wideToUtf8(text);
        report.flush();
    };
    USBIP_MIC_FILE_INFO info{};
    info.structSize = sizeof(info);
    if (api.probe(filePath.c_str(), &info) != USBIP_MIC_OK) {
        writeReport(L"FAIL: 音频文件探测失败\n");
        return 2;
    }
    const uint32_t rate = std::clamp<uint32_t>(info.sampleRate, 8000, 96000);
    const uint32_t channels = std::clamp<uint32_t>(info.channels, 1, 2);
    USBIP_MIC_HANDLE handle = api.create();
    if (handle == nullptr)
        return 3;
    USBIP_MIC_CONFIG config{};
    config.structSize = sizeof(config);
    config.tcpPort = 3240;
    config.idVendor = 0xBB20;
    config.idProduct = 0xCC20;
    config.sampleRate = rate;
    config.channels = channels;
    config.bitsPerSample = 16;
    config.loop = 1;
    config.initialVolumePercent = 100;
    config.deviceName = kDeviceName;
    config.filePath = filePath.c_str();
    if (api.start(handle, &config) != USBIP_MIC_OK) {
        writeReport(L"FAIL: USB/IP 麦克风服务启动失败\n");
        api.destroy(handle);
        return 4;
    }
    writeReport(L"USB/IP 麦克风服务已启动，客户端开流后自动打开文件。\n");
    QualityResult quality = evaluateQuality(api, handle, filePath, rate, channels, 5);
    writeReport(quality.text + L"\n");
    api.stop(handle);
    api.destroy(handle);
    return quality.passed ? 0 : 6;
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR commandLine, int showCommand)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    AppState app;
    g_app = &app;
    std::wstring loadError;
    if (!app.api.load(loadError)) {
        MessageBoxW(nullptr, loadError.c_str(), L"USB/IP 麦克风测试工具", MB_ICONERROR);
        return 1;
    }

    int argumentCount = 0;
    LPWSTR* arguments = CommandLineToArgvW(GetCommandLineW(), &argumentCount);
    if (arguments != nullptr && argumentCount >= 3 &&
        _wcsicmp(arguments[1], L"--auto") == 0) {
        std::wstring reportPath = executableDirectory() + L"\\usbip_mic_test_report.txt";
        if (argumentCount >= 5 && _wcsicmp(arguments[3], L"--report") == 0)
            reportPath = arguments[4];
        const int result = runAutomatic(app.api, arguments[2], reportPath);
        LocalFree(arguments);
        return result;
    }
    if (arguments != nullptr)
        LocalFree(arguments);

    WNDCLASSEXW windowClass{sizeof(windowClass)};
    windowClass.hInstance = instance;
    windowClass.lpfnWndProc = windowProc;
    windowClass.lpszClassName = L"UsbipMicTestWindow";
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    windowClass.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    if (!RegisterClassExW(&windowClass))
        return 1;

    HWND window = CreateWindowExW(0, windowClass.lpszClassName,
        L"USB/IP 虚拟麦克风测试工具", WS_OVERLAPPED | WS_CAPTION |
        WS_SYSMENU | WS_MINIMIZEBOX, CW_USEDEFAULT, CW_USEDEFAULT, 795, 595,
        nullptr, nullptr, instance, nullptr);
    if (window == nullptr)
        return 1;
    ShowWindow(window, showCommand);
    UpdateWindow(window);

    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    if (app.worker.joinable())
        app.worker.join();
    return static_cast<int>(message.wParam);
}
