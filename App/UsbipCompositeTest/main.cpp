/* UsbipCompositeTest —— USB/IP【复合设备】（摄像头 + 麦克风）测试程序
 *
 * GUI：选媒体文件 → 自动填宽/高/帧率/采样率/声道 → 启动服务 → 自动检测。
 * CLI：
 *   --self  <file> [--report <path>]  内置 USB/IP 协议客户端自测（不需要管理员，
 *                                     直接按 usbip 协议把设备"喂"一遍：枚举、
 *                                     取描述符、开流、拉视频与音频等时数据）
 *   --auto  <file> [--report <path>]  真实挂载：usbip.exe attach → WASAPI 录麦
 *                                     → ffmpeg/dshow 抓视频 → detach（需要管理员）
 *
 * 两种模式判的是同一件事：复合设备是否【同时】出画面与出声音，以及音画是否
 * 来自同一个复合源（同一个文件、同一个解码循环）。
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <commdlg.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>
#include <ksmedia.h>
#include <propvarutil.h>
#include <shellapi.h>

#include "usbip_composite.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <functional>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "propsys.lib")
#pragma comment(lib, "ws2_32.lib")

namespace {

constexpr UINT WM_LOG_LINE  = WM_APP + 1;
constexpr UINT WM_TEST_DONE = WM_APP + 2;
constexpr wchar_t kDeviceName[] = L"QV USB/IP Composite Camera";
constexpr wchar_t kMicName[]    = L"QV USB/IP Composite Camera";

enum ControlId {
    IdFile = 1001,
    IdBrowse,
    IdWidth,
    IdHeight,
    IdFps,
    IdFormat,
    IdRate,
    IdChannels,
    IdDuration,
    IdCodec,
    IdPort,
    IdNoVideo,
    IdNoAudio,
    IdStart,
    IdTest,
    IdStatus,
    IdLog
};

/* ---------------- 小工具 ---------------- */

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
    MultiByteToWideChar(CP_UTF8, 0, input.data(),
                        static_cast<int>(input.size()), output.data(), count);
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
    WideCharToMultiByte(CP_UTF8, 0, input.data(),
                        static_cast<int>(input.size()), output.data(), count,
                        nullptr, nullptr);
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
    SendMessageW(edit, EM_REPLACESEL, FALSE,
                 reinterpret_cast<LPARAM>(line.c_str()));
    SendMessageW(edit, EM_SCROLLCARET, 0, 0);
}

/* ---------------- 动态库接口 ---------------- */

struct Api {
    HMODULE module = nullptr;
    decltype(&UsbipCompProbeFile) probe = nullptr;
    decltype(&UsbipCompCreate) create = nullptr;
    decltype(&UsbipCompDestroy) destroy = nullptr;
    decltype(&UsbipCompStart) start = nullptr;
    decltype(&UsbipCompStop) stop = nullptr;
    decltype(&UsbipCompGetStats) stats = nullptr;
    decltype(&UsbipCompVersion) version = nullptr;

    bool load(std::wstring& error)
    {
#ifdef _DEBUG
        const wchar_t* libraryName = L"usbip_composite-D.dll";
#else
        const wchar_t* libraryName = L"usbip_composite-R.dll";
#endif
        const std::wstring path = executableDirectory() + L"\\" + libraryName;
        module = LoadLibraryW(path.c_str());
        if (module == nullptr) {
            error = L"无法加载 " + path + L"，错误码 " +
                    std::to_wstring(GetLastError());
            return false;
        }
#define LOAD_API(member, symbol) member = reinterpret_cast<decltype(member)>(GetProcAddress(module, symbol))
        LOAD_API(probe, "UsbipCompProbeFile");
        LOAD_API(create, "UsbipCompCreate");
        LOAD_API(destroy, "UsbipCompDestroy");
        LOAD_API(start, "UsbipCompStart");
        LOAD_API(stop, "UsbipCompStop");
        LOAD_API(stats, "UsbipCompGetStats");
        LOAD_API(version, "UsbipCompVersion");
#undef LOAD_API
        if (probe == nullptr || create == nullptr || destroy == nullptr ||
            start == nullptr || stop == nullptr || stats == nullptr ||
            version == nullptr) {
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

/* ---------------- 内置 USB/IP 协议客户端 ----------------
 * 直接用 socket 走 usbip v1.1.1，把一台"主机"该做的事做一遍：
 * DEVLIST / IMPORT → 取描述符 → SET_CONFIGURATION → UVC PROBE/COMMIT →
 * SET_INTERFACE(alt1) → 交替拉视频与音频等时数据。
 * 这样即使机器上没有管理员权限（无法 usbip attach）也能验证服务端实现。 */

struct UsbipClient {
    SOCKET socket = INVALID_SOCKET;
    uint32_t seqnum = 1;

    bool connectTo(uint16_t port, std::wstring& error)
    {
        WSADATA data{};
        static bool wsaStarted = false;
        if (!wsaStarted) {
            if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
                error = L"WSAStartup 失败";
                return false;
            }
            wsaStarted = true;
        }
        socket = ::socket(AF_INET, SOCK_STREAM, 0);
        if (socket == INVALID_SOCKET) {
            error = L"创建 socket 失败";
            return false;
        }
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(port);
        address.sin_addr.s_addr = inet_addr("127.0.0.1");
        if (::connect(socket, reinterpret_cast<sockaddr*>(&address),
                      sizeof(address)) != 0) {
            error = L"连接 127.0.0.1:" + std::to_wstring(port) + L" 失败";
            closesocket(socket);
            socket = INVALID_SOCKET;
            return false;
        }
        return true;
    }

    void close()
    {
        if (socket != INVALID_SOCKET) {
            closesocket(socket);
            socket = INVALID_SOCKET;
        }
    }

    bool sendBytes(const void* data, int length)
    {
        const char* cursor = static_cast<const char*>(data);
        while (length > 0) {
            const int sent = send(socket, cursor, length, 0);
            if (sent <= 0)
                return false;
            cursor += sent;
            length -= sent;
        }
        return true;
    }

    bool recvBytes(void* data, int length)
    {
        char* cursor = static_cast<char*>(data);
        while (length > 0) {
            const int received = recv(socket, cursor, length, 0);
            if (received <= 0)
                return false;
            cursor += received;
            length -= received;
        }
        return true;
    }

    static void put32(uint8_t* output, uint32_t value)
    {
        value = htonl(value);
        std::memcpy(output, &value, sizeof(value));
    }

    static uint32_t get32(const uint8_t* input)
    {
        uint32_t value = 0;
        std::memcpy(&value, input, sizeof(value));
        return ntohl(value);
    }

    bool requestOperation(uint16_t code, const void* payload, int payloadLength,
                          std::vector<uint8_t>& reply)
    {
        std::vector<uint8_t> request(8 + (payloadLength > 0 ? payloadLength : 0), 0);
        request[0] = 0x01; request[1] = 0x11;      /* version 0x0111 */
        request[2] = static_cast<uint8_t>(code >> 8);
        request[3] = static_cast<uint8_t>(code & 0xFFu);
        if (payload != nullptr && payloadLength > 0)
            std::memcpy(request.data() + 8, payload, payloadLength);
        if (!sendBytes(request.data(), static_cast<int>(request.size())))
            return false;
        uint8_t header[8] = {};
        if (!recvBytes(header, sizeof(header)))
            return false;
        if ((header[2] << 8 | header[3]) != (code & 0x7FFF))
            return false;
        reply.assign(header, header + sizeof(header));
        return true;
    }

    bool importDevice(std::vector<uint8_t>& deviceInfo, std::wstring& error)
    {
        std::vector<uint8_t> listReply;
        if (!requestOperation(0x8005, nullptr, 0, listReply)) {
            error = L"OP_REQ_DEVLIST 失败";
            return false;
        }
        uint32_t deviceCount = 0;
        if (!recvBytes(&deviceCount, 4)) {
            error = L"读取设备数量失败";
            return false;
        }
        deviceCount = ntohl(deviceCount);
        if (deviceCount == 0) {
            error = L"DEVLIST 返回 0 台设备";
            return false;
        }
        /* 接口数组的条目数【不是】固定的 4 —— 取决于设备开了几个功能
         * （只挂麦克风时是 2）。必须先读 312 字节的 usb_device 拿到
         * bNumInterfaces（偏移 311），再按它读接口数组；按固定 4 个读会在
         * 单功能模式下多读 8 个字节，而服务端不会再发 —— 永远等下去。 */
        std::vector<uint8_t> device(312);
        if (!recvBytes(device.data(), 312)) {
            error = L"读取 DEVLIST 设备项失败";
            return false;
        }
        const uint8_t interfaceCount = device[311];
        if (interfaceCount > 0) {
            std::vector<uint8_t> interfaces(static_cast<size_t>(interfaceCount) * 4u);
            if (!recvBytes(interfaces.data(),
                           static_cast<int>(interfaces.size()))) {
                error = L"读取 DEVLIST 接口数组失败";
                return false;
            }
        }

        char busId[32] = {};
        std::memcpy(busId, "1-1", 3);
        std::vector<uint8_t> importReply;
        if (!requestOperation(0x8003, busId, 32, importReply)) {
            error = L"OP_REQ_IMPORT 失败";
            return false;
        }
        deviceInfo.resize(312);
        if (!recvBytes(deviceInfo.data(), 312)) {
            error = L"读取 OP_REP_IMPORT 失败";
            return false;
        }
        return true;
    }

    /* 一次控制传输。setup 为 8 字节；outData 为 OUT 阶段的数据。 */
    bool control(const uint8_t setup[8], const uint8_t* outData,
                 size_t outLength, std::vector<uint8_t>& data, int& status)
    {
        const bool incoming = (setup[0] & 0x80u) != 0;
        const uint16_t length = static_cast<uint16_t>(setup[6] | (setup[7] << 8));
        std::vector<uint8_t> header(48, 0);
        put32(header.data() + 0, 1);                     /* CMD_SUBMIT */
        put32(header.data() + 4, seqnum++);
        put32(header.data() + 8, 0);                     /* devid */
        put32(header.data() + 12, incoming ? 1u : 0u);   /* direction */
        put32(header.data() + 16, 0);                    /* ep0 */
        put32(header.data() + 20, 0);                    /* transfer_flags */
        put32(header.data() + 24, static_cast<uint32_t>(length));
        put32(header.data() + 32, 0);                    /* number_of_packets */
        std::memcpy(header.data() + 40, setup, 8);
        if (!sendBytes(header.data(), 48))
            return false;
        if (!incoming && outLength > 0) {
            if (!sendBytes(outData, static_cast<int>(outLength)))
                return false;
        }
        std::vector<uint8_t> reply(48, 0);
        if (!recvBytes(reply.data(), 48))
            return false;
        status = static_cast<int>(get32(reply.data() + 20));
        const int32_t actual = static_cast<int32_t>(get32(reply.data() + 24));
        if (actual > 0) {
            data.resize(static_cast<size_t>(actual));
            if (!recvBytes(data.data(), actual))
                return false;
        } else {
            data.clear();
        }
        return true;
    }

    /* 一次等时 IN 传输。返回每个包的实际长度。 */
    bool isoIn(uint32_t endpoint, int packetCount, uint32_t packetLength,
               std::vector<uint8_t>& payload,
               std::vector<uint32_t>& packetActual)
    {
        std::vector<uint8_t> header(48, 0);
        put32(header.data() + 0, 1);                     /* CMD_SUBMIT */
        put32(header.data() + 4, seqnum++);
        put32(header.data() + 8, 0);
        put32(header.data() + 12, 1);                    /* IN */
        put32(header.data() + 16, endpoint);
        put32(header.data() + 20, 0);
        put32(header.data() + 24, packetLength * static_cast<uint32_t>(packetCount));
        put32(header.data() + 32, static_cast<uint32_t>(packetCount));
        put32(header.data() + 36, 1);                    /* interval */
        if (!sendBytes(header.data(), 48))
            return false;
        std::vector<uint8_t> descriptors(
            static_cast<size_t>(packetCount) * 16u, 0);
        for (int i = 0; i < packetCount; ++i) {
            uint8_t* descriptor = descriptors.data() + static_cast<size_t>(i) * 16u;
            put32(descriptor + 0, packetLength * static_cast<uint32_t>(i));
            put32(descriptor + 4, packetLength);
        }
        if (!sendBytes(descriptors.data(), static_cast<int>(descriptors.size())))
            return false;

        std::vector<uint8_t> reply(48, 0);
        if (!recvBytes(reply.data(), 48))
            return false;
        const int32_t actual = static_cast<int32_t>(get32(reply.data() + 24));
        const uint32_t returned = get32(reply.data() + 32);
        if (actual > 0) {
            payload.resize(static_cast<size_t>(actual));
            if (!recvBytes(payload.data(), actual))
                return false;
        } else {
            payload.clear();
        }
        packetActual.clear();
        if (returned > 0 && returned <= 1024u) {
            std::vector<uint8_t> iso(static_cast<size_t>(returned) * 16u, 0);
            if (!recvBytes(iso.data(), static_cast<int>(iso.size())))
                return false;
            for (uint32_t i = 0; i < returned; ++i) {
                const uint8_t* descriptor =
                    iso.data() + static_cast<size_t>(i) * 16u;
                packetActual.push_back(get32(descriptor + 8));
            }
        }
        return true;
    }
};

/* 解析配置描述符，返回人类可读的结构摘要 + 关键校验结果 */
struct ConfigSummary {
    bool ok = false;
    int interfaceCount = 0;
    int iadCount = 0;
    std::wstring text;
};

ConfigSummary parseConfigDescriptor(const std::vector<uint8_t>& config)
{
    ConfigSummary result;
    if (config.size() < 9) {
        result.text = L"配置描述符过短";
        return result;
    }
    result.interfaceCount = config[4];
    std::wostringstream text;
    size_t offset = 0;
    int currentInterface = -1;
    int currentAlt = -1;
    while (offset + 2 <= config.size()) {
        const uint8_t length = config[offset];
        if (length == 0 || offset + length > config.size())
            break;
        const uint8_t type = config[offset + 1];
        if (type == 0x04) {
            currentInterface = config[offset + 2];
            currentAlt = config[offset + 3];
            text << L"  接口 " << currentInterface << L" alt" << currentAlt
                 << L" class=" << static_cast<int>(config[offset + 5])
                 << L"/" << static_cast<int>(config[offset + 6]) << L"\r\n";
        } else if (type == 0x0B) {
            ++result.iadCount;
            text << L"  IAD first=" << static_cast<int>(config[offset + 2])
                 << L" count=" << static_cast<int>(config[offset + 3])
                 << L" class=" << static_cast<int>(config[offset + 4])
                 << L"\r\n";
        } else if (type == 0x05) {
            text << L"    端点 0x" << std::hex << std::setw(2)
                 << std::setfill(L'0') << static_cast<int>(config[offset + 2])
                 << std::dec << L" attr="
                 << static_cast<int>(config[offset + 3]) << L" 最大包="
                 << static_cast<int>(config[offset + 4] |
                                     (config[offset + 5] << 8)) << L"\r\n";
        }
        offset += length;
    }
    result.text = text.str();
    result.ok = (result.interfaceCount == 4 && result.iadCount == 2);
    return result;
}

/* ---------------- 自测（内置协议客户端） ---------------- */

struct SelfTestResult {
    bool passed = false;
    std::wstring text;
};

SelfTestResult runSelfTest(Api& api, USBIP_COMP_HANDLE handle,
                           const USBIP_COMP_FILE_INFO& info,
                           int width, int height, int fps, uint32_t rate,
                           uint32_t channels, uint16_t port,
                           const std::function<void(const std::wstring&)>*
                               progress = nullptr)
{
    SelfTestResult result;
    std::wostringstream report;
    report << std::fixed << std::setprecision(2);
    const auto step = [progress](const std::wstring& text) {
        if (progress != nullptr)
            (*progress)(text);
    };

    /* 视频 URB 的响应延迟统计（⑥a 并发测试用，声明在此以越过下面的块作用域） */
    double maxVideoLatency = 0.0;
    int latencySamples = 0;

    step(L"[step] connect");
    UsbipClient client;
    std::wstring error;
    if (!client.connectTo(port, error)) {
        report << L"自测失败：" << error;
        result.text = report.str();
        return result;
    }

    step(L"[step] import");
    std::vector<uint8_t> deviceInfo;
    if (!client.importDevice(deviceInfo, error)) {
        report << L"自测失败：" << error << L"\r\n";
        result.text = report.str();
        client.close();
        return result;
    }
    const char* busId = reinterpret_cast<const char*>(deviceInfo.data()) + 256;
    report << L"已挂载：" << utf8ToWide(std::string(busId, 3))
           << L"，接口数 " << static_cast<int>(deviceInfo[311])
           << L"，设备类 0x" << std::hex << std::setw(2) << std::setfill(L'0')
           << static_cast<int>(deviceInfo[306]) << std::dec << L"\r\n";

    /* ① 设备描述符 */
    uint8_t setup[8] = {0x80, 0x06, 0x00, 0x01, 0x00, 0x00, 0x12, 0x00};
    std::vector<uint8_t> data;
    int status = 0;
    if (!client.control(setup, nullptr, 0, data, status) || data.size() < 18) {
        report << L"自测失败：取设备描述符失败\r\n";
        result.text = report.str();
        client.close();
        return result;
    }
    const bool iadDevice = data[4] == 0xEF && data[5] == 0x02 && data[6] == 0x01;
    report << L"设备描述符：VID=0x" << std::hex << std::setw(4)
           << std::setfill(L'0')
           << static_cast<int>(data[8] | (data[9] << 8)) << L" PID=0x"
           << std::setw(4) << std::setfill(L'0')
           << static_cast<int>(data[10] | (data[11] << 8)) << std::dec
           << L"，IAD 设备=" << (iadDevice ? L"是" : L"否") << L"\r\n";

    /* ② 配置描述符（先取长度，再取全量） */
    uint8_t lengthOnly[8] = {0x80, 0x06, 0x00, 0x02, 0x00, 0x00, 0x09, 0x00};
    std::vector<uint8_t> head;
    if (!client.control(lengthOnly, nullptr, 0, head, status) || head.size() < 9) {
        report << L"自测失败：取配置描述符长度失败\r\n";
        result.text = report.str();
        client.close();
        return result;
    }
    const uint16_t total = static_cast<uint16_t>(head[2] | (head[3] << 8));
    uint8_t fullConfig[8] = {0x80, 0x06, 0x00, 0x02, 0x00, 0x00,
                             static_cast<uint8_t>(total & 0xFFu),
                             static_cast<uint8_t>(total >> 8)};
    std::vector<uint8_t> config;
    if (!client.control(fullConfig, nullptr, 0, config, status)) {
        report << L"自测失败：取配置描述符失败\r\n";
        result.text = report.str();
        client.close();
        return result;
    }
    const ConfigSummary summary = parseConfigDescriptor(config);
    report << L"配置描述符：" << total << L" 字节，" << summary.interfaceCount
           << L" 接口，" << summary.iadCount << L" 个 IAD\r\n" << summary.text;

    /* ③ SET_CONFIGURATION */
    uint8_t setConfig[8] = {0x00, 0x09, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00};
    client.control(setConfig, nullptr, 0, data, status);

    /* ④ UVC：GET_CUR(VS_PROBE) → SET_CUR(VS_COMMIT)，模拟 usbvideo.sys 开流 */
    uint8_t probeGet[8] = {0xA1, 0x81, 0x00, 0x01, 0x01, 0x00, 0x30, 0x00};
    std::vector<uint8_t> probeData;
    client.control(probeGet, nullptr, 0, probeData, status);
    report << L"UVC PROBE/COMMIT：GET_CUR 返回 " << probeData.size()
           << L" 字节，状态 " << status << L"\r\n";

    std::vector<uint8_t> commit(48, 0);
    if (probeData.size() == 48)
        commit = probeData;
    uint8_t probeSet[8] = {0x21, 0x01, 0x00, 0x01, 0x01, 0x00, 0x30, 0x00};
    client.control(probeSet, commit.data(), commit.size(), data, status);
    uint8_t commitSet[8] = {0x21, 0x01, 0x00, 0x02, 0x01, 0x00, 0x30, 0x00};
    client.control(commitSet, commit.data(), commit.size(), data, status);

    /* ⑤ SET_INTERFACE：视频 alt1、音频 alt1 */
    uint8_t videoAlt[8] = {0x01, 0x0B, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00};
    client.control(videoAlt, nullptr, 0, data, status);
    uint8_t audioAlt[8] = {0x01, 0x0B, 0x01, 0x00, 0x03, 0x00, 0x00, 0x00};
    client.control(audioAlt, nullptr, 0, data, status);
    Sleep(1500);   /* 等复合源开播、解码线程把环灌上 */

    /* ⑥ 交替拉视频与音频等时数据（按实时节奏，避免把缓冲掏空） */
    const uint32_t videoPacket = 3072;
    const uint32_t audioPacket = 1024;
    uint64_t videoPayloadBytes = 0;
    uint64_t videoCompleteFrames = 0;
    uint64_t audioPayloadBytes = 0;
    long double audioSumSquares = 0.0;
    uint64_t audioSamples = 0;
    double audioPeak = 0.0;

    const int iterations = 100;               /* 100 × 20ms ≈ 2 秒 */
    for (int i = 0; i < iterations; ++i) {
        std::vector<uint8_t> payload;
        std::vector<uint32_t> actual;
        if (client.isoIn(2, 8, videoPacket, payload, actual) &&
            !payload.empty()) {
            videoPayloadBytes += payload.size();
            /* 按回包的 iso descriptor 切包，读每包前 2 字节的 UVC 头：
             * bit1 = EOF（帧末）→ 数到一帧完整送出 */
            size_t offset = 0;
            for (uint32_t packet : actual) {
                if (packet >= 2 && offset + 2 <= payload.size()) {
                    const uint8_t headerLength = payload[offset];
                    const uint8_t info = payload[offset + 1];
                    if (headerLength >= 2 && (info & 0x02u) != 0)
                        ++videoCompleteFrames;
                }
                offset += packet;
            }
        }
        std::vector<uint8_t> audio;
        std::vector<uint32_t> audioActual;
        if (client.isoIn(1, 10, audioPacket, audio, audioActual) &&
            !audio.empty()) {
            audioPayloadBytes += audio.size();
            const size_t samples = audio.size() / 2;
            const int16_t* pcm = reinterpret_cast<const int16_t*>(audio.data());
            for (size_t s = 0; s < samples; ++s) {
                const double value = static_cast<double>(pcm[s]) / 32768.0;
                audioSumSquares += value * value;
                audioPeak = std::max(audioPeak, std::abs(value));
            }
            audioSamples += samples;
        }
        Sleep(10);
    }

    /* ⑥a 【音频不阻塞视频】这是"画面不连续 / 绿屏"的直接回归检查。
     * 一条 TCP 连接上视频与音频的等时 URB 是串行读的：旧实现把音频的 1ms/包
     * 节拍放在读线程里 sleep，于是一个 100 包的音频 URB 就把读循环堵住 100ms，
     * 视频一帧要多个连续包才能组装完，被拖这么久 usbvideo 直接判帧超时 →
     * 画面不连续、绿屏。现在音频回包走延迟发送线程，视频响应应该始终很快。 */
    step(L"[step] 并发延迟测试");
    UsbipClient audioClient;
    if (audioClient.connectTo(port, error)) {
        std::vector<uint8_t> secondDevice;
        std::wstring secondError;
        if (audioClient.importDevice(secondDevice, secondError)) {
            std::atomic<bool> audioDone{false};
            std::thread audioThread([&audioClient, &audioDone, audioPacket]() {
                while (!audioDone.load()) {
                    std::vector<uint8_t> audio;
                    std::vector<uint32_t> actual;
                    if (!audioClient.isoIn(1, 100, audioPacket, audio, actual))
                        break;
                }
            });
            double totalVideoLatency = 0.0;
            for (int i = 0; i < 40; ++i) {
                const auto start = std::chrono::steady_clock::now();
                std::vector<uint8_t> payload;
                std::vector<uint32_t> actual;
                if (client.isoIn(2, 8, videoPacket, payload, actual)) {
                    const double milliseconds = std::chrono::duration<double,
                        std::milli>(std::chrono::steady_clock::now() -
                                    start).count();
                    maxVideoLatency = std::max(maxVideoLatency, milliseconds);
                    totalVideoLatency += milliseconds;
                    ++latencySamples;
                }
            }
            audioDone.store(true);
            audioThread.join();
            audioClient.close();
            report << L"并发（音频持续提交 100 包/URB）：视频 URB 平均延迟 "
                   << (latencySamples != 0
                           ? totalVideoLatency / latencySamples : 0.0)
                   << L" ms，最大 " << maxVideoLatency << L" ms\r\n";
            step(L"[step] 并发延迟测试完成");
        } else {
            audioClient.close();
            report << L"并发测试跳过（第二条连接 import 失败）\r\n";
        }
    }

    /* ⑥b 【实时节拍回归】主机以最快速度连续提交音频 URB，验证服务端是"按真实
     * 时间"给数据，而不是一次性把缓冲里的音频全倒出去。
     * 这一条正是"声音一卡一卡 + 反复显示音频关闭"的根因检查：不限速的话，
     * 30×10 包（300ms 音频）会在几十毫秒内被拉完，之后长时间无数据。 */
    const auto paceStart = std::chrono::steady_clock::now();
    uint64_t paceBytes = 0;
    for (int i = 0; i < 30; ++i) {
        std::vector<uint8_t> audio;
        std::vector<uint32_t> audioActual;
        if (client.isoIn(1, 10, audioPacket, audio, audioActual))
            paceBytes += audio.size();
    }
    const auto paceElapsedMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - paceStart).count();
    const double paceAudioMs = static_cast<double>(paceBytes) /
        (static_cast<double>(channels) * 2.0) /
        (static_cast<double>(rate) / 1000.0);

    USBIP_COMP_STATS stats{};
    stats.structSize = sizeof(stats);
    api.stats(handle, &stats);

    report << L"节拍：快速提交 30×10 包，实耗 " << paceElapsedMs
           << L" ms，送出 " << paceAudioMs << L" ms 音频\r\n";

    const double expectedAudioSeconds =
        10.0 / 1000.0 * static_cast<double>(iterations);
    const uint64_t expectedAudioBytes = static_cast<uint64_t>(
        static_cast<double>(rate) * channels * 2.0 * expectedAudioSeconds);
    const double audioSeconds = audioSamples != 0
        ? static_cast<double>(audioSamples) /
          (static_cast<double>(channels) * static_cast<double>(rate))
        : 0.0;
    const double rms = audioSamples != 0
        ? std::sqrt(static_cast<double>(audioSumSquares /
                                        static_cast<long double>(audioSamples)))
        : 0.0;
    const double rmsDbfs = 20.0 * std::log10(std::max(rms, 1.0e-12));

    report << L"视频：" << videoCompleteFrames << L" 帧完整送出，"
           << videoPayloadBytes << L" 字节等时负载\r\n"
           << L"音频：" << audioSeconds << L" 秒，"
           << audioPayloadBytes << L" 字节（期望约 " << expectedAudioBytes
           << L"），RMS " << rmsDbfs << L" dBFS，峰值 "
           << 20.0 * std::log10(std::max(audioPeak, 1.0e-12)) << L" dBFS\r\n"
           << L"服务端：视频流=" << stats.videoStreaming
           << L" 音频流=" << stats.audioStreaming
           << L" 已开播=" << stats.playing
           << L"，帧=" << stats.videoFrames
           << L"，音频欠载=" << stats.audioUnderruns << L"\r\n";

    /* ⑦ 关流（SET_INTERFACE alt0） */
    uint8_t videoOff[8] = {0x01, 0x0B, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00};
    client.control(videoOff, nullptr, 0, data, status);
    uint8_t audioOff[8] = {0x01, 0x0B, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00};
    client.control(audioOff, nullptr, 0, data, status);
    Sleep(300);
    client.close();

    const bool videoOk = videoCompleteFrames >= 10 && videoPayloadBytes > 4096;
    const bool audioOk = audioSeconds >= expectedAudioSeconds * 0.7 &&
                         rmsDbfs > -65.0 && rmsDbfs < 0.5;
    /* 送出的音频时长不能明显超过实耗时间（否则就是"把音频一次性倒出去"）。
     * 允许 +35% 与 30ms 的绝对误差，覆盖调度抖动与开流预送。 */
    const bool pacingOk = paceElapsedMs > 0 &&
                          paceAudioMs <= static_cast<double>(paceElapsedMs) * 1.35 + 30.0;
    /* 视频 URB 的最大响应延迟。25fps 的帧间隔是 40ms；只要音频不再占住读
     * 循环，视频响应应在毫秒级。旧实现下这里会等于音频 URB 的 sleep 时长
     * （100 包 = 100ms），直接导致 usbvideo 帧组装超时。 */
    const bool latencyOk = latencySamples > 0 && maxVideoLatency < 25.0;
    const bool structureOk = summary.ok && iadDevice &&
                             deviceInfo[311] == 4;
    result.passed = videoOk && audioOk && structureOk && pacingOk && latencyOk;

    report << L"判定：结构=" << (structureOk ? L"通过" : L"未通过")
           << L"，视频=" << (videoOk ? L"通过" : L"未通过")
           << L"，音频=" << (audioOk ? L"通过" : L"未通过")
           << L"，节拍=" << (pacingOk ? L"通过" : L"未通过")
           << L"，不阻塞视频=" << (latencyOk ? L"通过" : L"未通过") << L"\r\n"
           << (result.passed
                   ? L"结论：通过，复合设备同时出画面与出声音且指标正常。"
                   : L"结论：未通过，存在结构错误、无画面、静音或时长异常。");
    result.text = report.str();
    return result;
}

/* ---------------- 真实挂载模式：WASAPI 录麦 + ffmpeg/dshow 抓视频 ---------------- */

struct CaptureMetrics {
    bool ok = false;
    std::wstring deviceName;
    uint32_t sampleRate = 0;
    uint32_t channels = 0;
    uint64_t frames = 0;
    uint64_t silentPackets = 0;
    double durationSeconds = 0.0;
    double rmsDbfs = -240.0;
    double peakDbfs = -240.0;
    std::wstring error;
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

CaptureMetrics captureMicrophone(const std::wstring& wanted, int seconds,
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
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
                                  CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                  reinterpret_cast<void**>(&enumerator));
    if (FAILED(hr) || enumerator == nullptr) {
        result.error = L"无法创建音频设备枚举器";
        if (uninitialize) CoUninitialize();
        return result;
    }

    IMMDevice* device = nullptr;
    const ULONGLONG deadline =
        GetTickCount64() + static_cast<ULONGLONG>(waitSeconds) * 1000u;
    while (GetTickCount64() < deadline && device == nullptr) {
        IMMDeviceCollection* collection = nullptr;
        if (SUCCEEDED(enumerator->EnumAudioEndpoints(eCapture,
                                                     DEVICE_STATE_ACTIVE,
                                                     &collection)) &&
            collection != nullptr) {
            UINT count = 0;
            collection->GetCount(&count);
            for (UINT i = 0; i < count && device == nullptr; ++i) {
                IMMDevice* candidate = nullptr;
                if (FAILED(collection->Item(i, &candidate)) ||
                    candidate == nullptr)
                    continue;
                IPropertyStore* store = nullptr;
                std::wstring name;
                if (SUCCEEDED(candidate->OpenPropertyStore(STGM_READ, &store)) &&
                    store != nullptr) {
                    name = propertyString(store, PKEY_Device_FriendlyName);
                    store->Release();
                }
                if (containsInsensitive(name, wanted)) {
                    result.deviceName = name;
                    device = candidate;
                    break;
                }
                candidate->Release();
            }
            collection->Release();
        }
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
    IAudioCaptureClient* capture = nullptr;
    if (SUCCEEDED(hr))
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 10000000, 0,
                                format, nullptr);
    if (SUCCEEDED(hr))
        hr = client->GetService(__uuidof(IAudioCaptureClient),
                                reinterpret_cast<void**>(&capture));
    if (FAILED(hr) || capture == nullptr || format == nullptr) {
        result.error = L"WASAPI 无法打开麦克风";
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
    double peak = 0.0;
    hr = client->Start();
    const ULONGLONG captureDeadline =
        GetTickCount64() + static_cast<ULONGLONG>(seconds) * 1000u;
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
        if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0)
            ++result.silentPackets;
        if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) == 0 && data != nullptr) {
            const int16_t* pcm = reinterpret_cast<const int16_t*>(data);
            const size_t count = static_cast<size_t>(frames) *
                                 static_cast<size_t>(format->nChannels);
            for (size_t i = 0; i < count; ++i) {
                const double value = static_cast<double>(pcm[i]) / 32768.0;
                sumSquares += value * value;
                peak = std::max(peak, std::abs(value));
            }
        }
        result.frames += frames;
        capture->ReleaseBuffer(frames);
    }
    client->Stop();

    if (result.frames != 0) {
        const size_t total = static_cast<size_t>(result.frames) *
                             static_cast<size_t>(format->nChannels);
        const double rms = std::sqrt(static_cast<double>(
            sumSquares / static_cast<long double>(total)));
        result.durationSeconds = static_cast<double>(result.frames) /
                                 static_cast<double>(result.sampleRate);
        result.rmsDbfs = 20.0 * std::log10(std::max(rms, 1.0e-12));
        result.peakDbfs = 20.0 * std::log10(std::max(peak, 1.0e-12));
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

std::wstring runProcessCapture(const std::wstring& command)
{
    SECURITY_ATTRIBUTES attributes{sizeof(attributes), nullptr, TRUE};
    HANDLE readPipe = nullptr;
    HANDLE writePipe = nullptr;
    if (!CreatePipe(&readPipe, &writePipe, &attributes, 0))
        return {};
    STARTUPINFOW startup{sizeof(startup)};
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdOutput = writePipe;
    startup.hStdError = writePipe;
    PROCESS_INFORMATION process{};
    std::wstring mutableCommand = command;
    if (!CreateProcessW(nullptr, mutableCommand.data(), nullptr, nullptr, TRUE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &startup,
                        &process)) {
        CloseHandle(readPipe);
        CloseHandle(writePipe);
        return {};
    }
    CloseHandle(writePipe);
    std::string output;
    char buffer[4096];
    for (;;) {
        DWORD read = 0;
        if (!ReadFile(readPipe, buffer, sizeof(buffer), &read, nullptr) ||
            read == 0)
            break;
        output.append(buffer, read);
    }
    WaitForSingleObject(process.hProcess, 5000);
    CloseHandle(readPipe);
    CloseHandle(process.hProcess);
    CloseHandle(process.hThread);
    return utf8ToWide(output);
}

struct AttachResult {
    bool ok = false;
    int port = -1;
    std::wstring detail;
};

AttachResult usbipAttach(const std::wstring& usbipPath, uint16_t tcpPort)
{
    AttachResult result;
    const std::wstring command = L"\"" + usbipPath + L"\" attach -r 127.0.0.1 " +
                                 L"--tcp-port " + std::to_wstring(tcpPort) +
                                 L" -b 1-1";
    std::wstring output = runProcessCapture(command);
    if (output.empty())
        output = runProcessCapture(L"\"" + usbipPath +
                                   L"\" attach -r 127.0.0.1 -b 1-1");
    result.detail = output;
    /* usbip-win2 attach 成功时输出里含 "port" 与口号 */
    const std::wstring lower = output;
    std::wstring copy = lower;
    std::transform(copy.begin(), copy.end(), copy.begin(), towlower);
    const size_t at = copy.find(L"port");
    if (at != std::wstring::npos) {
        std::wstring digits;
        for (size_t i = at + 4; i < copy.size(); ++i) {
            if (iswdigit(copy[i]))
                digits += copy[i];
            else if (!digits.empty())
                break;
        }
        if (!digits.empty()) {
            result.port = _wtoi(digits.c_str());
            result.ok = true;
        }
    }
    if (!result.ok && (copy.find(L"succeed") != std::wstring::npos ||
                       copy.find(L"success") != std::wstring::npos ||
                       copy.find(L"attached") != std::wstring::npos)) {
        result.ok = true;
        result.port = 0;
    }
    return result;
}

void usbipDetach(const std::wstring& usbipPath, int port)
{
    if (port < 0)
        return;
    runProcessCapture(L"\"" + usbipPath + L"\" detach -p " +
                      std::to_wstring(port));
}

struct VideoMetrics {
    bool ok = false;
    std::wstring detail;
};

VideoMetrics captureCameraFrames(const std::wstring& ffmpegPath,
                                 const std::wstring& deviceName,
                                 int width, int height,
                                 const std::wstring& outputPath)
{
    VideoMetrics result;
    const std::wstring command =
        L"\"" + ffmpegPath + L"\" -hide_banner -loglevel error -y -f dshow " +
        L"-video_size " + std::to_wstring(width) + L"x" +
        std::to_wstring(height) + L" -i video=\"" + deviceName +
        L"\" -frames:v 20 -c:v copy \"" + outputPath + L"\"";
    const std::wstring output = runProcessCapture(command);
    WIN32_FILE_ATTRIBUTE_DATA attributes{};
    if (GetFileAttributesExW(outputPath.c_str(), GetFileExInfoStandard,
                             &attributes) &&
        attributes.nFileSizeHigh == 0 && attributes.nFileSizeLow == 0) {
        result.detail = L"ffmpeg/dshow 抓帧失败：" + output;
        return result;
    }
    const std::wstring probe = L"\"" + ffmpegPath + L"\" -hide_banner " +
                               L"-loglevel error -show_entries " +
                               L"stream=width,height,nb_read_frames " +
                               L"-of default=noprint_wrappers=1 -count_frames " +
                               L"-i \"" + outputPath + L"\"";
    const std::wstring probeOutput = runProcessCapture(probe);
    result.ok = probeOutput.find(L"width=") != std::wstring::npos;
    result.detail = probeOutput.empty() ? output : probeOutput;
    return result;
}

struct AutoTestResult {
    bool passed = false;
    std::wstring text;
};

AutoTestResult runAutoTest(Api& api, USBIP_COMP_HANDLE handle, int width,
                           int height, uint32_t rate, uint32_t channels,
                           uint16_t tcpPort, int captureSeconds)
{
    AutoTestResult result;
    std::wostringstream report;
    report << std::fixed << std::setprecision(2);

    const std::wstring directory = executableDirectory();
    std::wstring usbipPath = directory + L"\\usbip.exe";
    if (GetFileAttributesW(usbipPath.c_str()) == INVALID_FILE_ATTRIBUTES)
        usbipPath = L"D:\\Project\\VCam\\usbip-win2\\bin\\usbip.exe";
    std::wstring ffmpegPath = directory + L"\\..\\..\\..\\..\\third_party\\ffmpeg\\bin\\ffmpeg.exe";
    if (GetFileAttributesW(ffmpegPath.c_str()) == INVALID_FILE_ATTRIBUTES)
        ffmpegPath = directory + L"\\ffmpeg.exe";

    const AttachResult attach = usbipAttach(usbipPath, tcpPort);
    report << L"挂载：" << attach.detail << L"\r\n";
    if (!attach.ok) {
        result.text = report.str();
        return result;
    }

    const std::wstring framePath = directory + L"\\usbip_composite_capture.mkv";
    const VideoMetrics video = captureCameraFrames(ffmpegPath, kDeviceName,
                                                   width, height, framePath);
    const CaptureMetrics audio = captureMicrophone(kMicName, captureSeconds, 25);

    USBIP_COMP_STATS stats{};
    stats.structSize = sizeof(stats);
    api.stats(handle, &stats);

    report << L"视频：" << (video.ok ? L"抓到帧" : L"未抓到帧") << L" "
           << video.detail << L"\r\n"
           << L"音频端点：" << audio.deviceName << L"\r\n"
           << L"音频：" << audio.durationSeconds << L" 秒，RMS "
           << audio.rmsDbfs << L" dBFS，峰值 " << audio.peakDbfs
           << L" dBFS，静音包 " << audio.silentPackets << L"\r\n"
           << L"服务端：视频流=" << stats.videoStreaming
           << L" 音频流=" << stats.audioStreaming
           << L" 已开播=" << stats.playing
           << L"，帧=" << stats.videoFrames
           << L"，音频欠载=" << stats.audioUnderruns << L"\r\n";

    const bool audioOk = audio.ok && audio.durationSeconds >= captureSeconds * 0.7 &&
                         audio.rmsDbfs > -65.0 && audio.rmsDbfs < 0.5;
    result.passed = video.ok && audioOk;
    report << (result.passed ? L"结论：通过，复合设备同时出画面与出声音。"
                             : L"结论：未通过。");
    result.text = report.str();

    DeleteFileW(framePath.c_str());
    usbipDetach(usbipPath, attach.port);
    return result;
}

/* ---------------- GUI ---------------- */

struct AppState {
    Api api;
    HWND window = nullptr;
    HWND fileEdit = nullptr;
    HWND logEdit = nullptr;
    USBIP_COMP_HANDLE handle = nullptr;
    uint16_t tcpPort = 3240;
    int width = 640;
    int height = 480;
    int fps = 30;
    int format = USBIP_COMP_VF_MJPEG;
    uint32_t rate = 48000;
    uint32_t channels = 2;
    bool disableVideo = false;      /* 诊断用：描述符里不含 UVC */
    bool disableAudio = false;      /* 诊断用：描述符里不含 UAC */
    std::wstring filePath;
    std::atomic<bool> busy{false};
    std::thread worker;
};

AppState* g_app = nullptr;

void USBIP_COMP_CALL uiLogCallback(const char* message, void* context)
{
    AppState* app = static_cast<AppState*>(context);
    if (app == nullptr || app->window == nullptr || message == nullptr)
        return;
    auto* line = new std::wstring(utf8ToWide(message));
    PostMessageW(app->window, WM_LOG_LINE, 0, reinterpret_cast<LPARAM>(line));
}

bool probeSelectedFile(AppState& app, const std::wstring& filePath)
{
    USBIP_COMP_FILE_INFO info{};
    info.structSize = sizeof(info);
    if (app.api.probe(filePath.c_str(), &info) != USBIP_COMP_OK) {
        MessageBoxW(app.window, L"文件打不开或既无视频也无音频流。",
                    L"媒体文件无效", MB_ICONERROR);
        return false;
    }
    app.filePath = filePath;
    if (info.hasVideo) {
        app.width = info.width > 0 ? info.width : 640;
        app.height = info.height > 0 ? info.height : 480;
        app.fps = info.fps > 0 ? info.fps : 30;
    }
    if (info.hasAudio) {
        app.rate = std::clamp<uint32_t>(info.sampleRate, 8000, 96000);
        app.channels = std::clamp<uint32_t>(info.channels, 1, 2);
    }
    SetWindowTextW(app.fileEdit, filePath.c_str());
    SetDlgItemTextW(app.window, IdWidth, std::to_wstring(app.width).c_str());
    SetDlgItemTextW(app.window, IdHeight, std::to_wstring(app.height).c_str());
    SetDlgItemTextW(app.window, IdFps, std::to_wstring(app.fps).c_str());
    SetDlgItemTextW(app.window, IdRate, std::to_wstring(app.rate).c_str());
    SetDlgItemTextW(app.window, IdChannels,
                    std::to_wstring(app.channels).c_str());
    SetDlgItemTextW(app.window, IdFormat, L"MJPEG");
    SetDlgItemTextW(app.window, IdCodec,
                    (utf8ToWide(info.videoCodec) + L" / " +
                     utf8ToWide(info.audioCodec)).c_str());
    std::wostringstream duration;
    duration << std::fixed << std::setprecision(2)
             << info.durationMs / 1000.0 << L" 秒";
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
        MessageBoxW(app.window, L"请先选择一个媒体文件。", L"提示",
                    MB_ICONINFORMATION);
        return false;
    }
    if (entered != app.filePath && !probeSelectedFile(app, entered))
        return false;

    BOOL translated = FALSE;
    const UINT port = GetDlgItemInt(app.window, IdPort, &translated, FALSE);
    if (!translated || port < 1024 || port > 65535) {
        MessageBoxW(app.window, L"TCP 端口必须在 1024 到 65535 之间。",
                    L"参数错误", MB_ICONERROR);
        return false;
    }
    app.tcpPort = static_cast<uint16_t>(port);
    app.disableVideo = IsDlgButtonChecked(app.window, IdNoVideo) == BST_CHECKED;
    app.disableAudio = IsDlgButtonChecked(app.window, IdNoAudio) == BST_CHECKED;
    if (app.disableVideo && app.disableAudio) {
        MessageBoxW(app.window, L"两个功能不能同时关掉。", L"参数错误",
                    MB_ICONERROR);
        return false;
    }
    app.handle = app.api.create();
    if (app.handle == nullptr)
        return false;

    USBIP_COMP_CONFIG config{};
    config.structSize = sizeof(config);
    config.tcpPort = app.tcpPort;
    config.idVendor = 0xBB20;
    config.idProduct = 0xCD10;
    config.width = app.width;
    config.height = app.height;
    config.fps = app.fps;
    config.videoFormat = app.format;
    config.sampleRate = static_cast<int>(app.rate);
    config.channels = static_cast<int>(app.channels);
    config.mjpegQuality = 95;
    config.loop = 1;
    config.deviceName = kDeviceName;
    config.filePath = app.filePath.c_str();
    config.disableVideo = app.disableVideo ? 1 : 0;
    config.disableAudio = app.disableAudio ? 1 : 0;
    config.logCallback = uiLogCallback;
    config.logContext = &app;
    if (app.api.start(app.handle, &config) != USBIP_COMP_OK) {
        app.api.destroy(app.handle);
        app.handle = nullptr;
        MessageBoxW(app.window, L"复合设备服务启动失败，请查看日志。",
                    L"启动失败", MB_ICONERROR);
        return false;
    }
    SetDlgItemTextW(app.window, IdStatus, L"服务运行中 · 等待客户端开流");
    EnableWindow(GetDlgItem(app.window, IdStart), FALSE);
    EnableWindow(GetDlgItem(app.window, IdTest), TRUE);
    appendEditLine(app.logEdit,
        L"服务已启动；主机打开视频或音频流时自动开播，两者都关即停播。");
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

HWND addControl(HWND parent, const wchar_t* cls, const wchar_t* text,
                DWORD style, int x, int y, int w, int h, int id, HFONT font)
{
    HWND control = CreateWindowExW(0, cls, text, style | WS_CHILD | WS_VISIBLE,
        x, y, w, h, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
        GetModuleHandleW(nullptr), nullptr);
    SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
    return control;
}

LRESULT CALLBACK windowProc(HWND window, UINT message, WPARAM wParam,
                            LPARAM lParam)
{
    AppState& app = *g_app;
    switch (message) {
    case WM_CREATE: {
        app.window = window;
        HFONT font = CreateFontW(-15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        HFONT titleFont = CreateFontW(-24, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE,
            FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        addControl(window, L"STATIC", L"USB/IP 复合设备测试工具（摄像头 + 麦克风）",
                   0, 24, 16, 640, 32, 0, titleFont);
        addControl(window, L"STATIC",
                   L"一台 USB 设备同时提供视频与音频：同一个文件、同一个解码循环。",
                   0, 24, 50, 700, 24, 0, font);
        addControl(window, L"STATIC", L"媒体文件", 0, 24, 88, 90, 22, 0, font);
        app.fileEdit = addControl(window, L"EDIT", L"",
                   WS_BORDER | ES_AUTOHSCROLL | WS_TABSTOP, 24, 112, 600, 30,
                   IdFile, font);
        addControl(window, L"BUTTON", L"选择文件…",
                   BS_PUSHBUTTON | WS_TABSTOP, 636, 111, 105, 32, IdBrowse,
                   font);

        const wchar_t* labels[] = {L"宽", L"高", L"FPS", L"视频格式",
                                   L"采样率", L"声道"};
        const int ids[] = {IdWidth, IdHeight, IdFps, IdFormat, IdRate,
                           IdChannels};
        for (int i = 0; i < 6; ++i) {
            const int x = 24 + i * 118;
            addControl(window, L"STATIC", labels[i], 0, x, 158, 110, 21, 0,
                       font);
            addControl(window, L"STATIC", L"—", WS_BORDER | SS_CENTERIMAGE,
                       x, 180, 108, 29, ids[i], font);
        }
        const wchar_t* labels2[] = {L"时长", L"源编码"};
        const int ids2[] = {IdDuration, IdCodec};
        for (int i = 0; i < 2; ++i) {
            const int x = 24 + i * 300;
            addControl(window, L"STATIC", labels2[i], 0, x, 222, 120, 21, 0,
                       font);
            addControl(window, L"STATIC", L"—", WS_BORDER | SS_CENTERIMAGE,
                       x, 244, 280, 29, ids2[i], font);
        }
        addControl(window, L"STATIC", L"TCP 端口", 0, 24, 288, 80, 22, 0, font);
        addControl(window, L"EDIT", L"3240",
                   WS_BORDER | ES_NUMBER | ES_AUTOHSCROLL | WS_TABSTOP,
                   104, 283, 90, 30, IdPort, font);
        /* 诊断开关：只挂其中一个功能，用于隔离定位主机侧驱动问题 */
        addControl(window, L"BUTTON", L"不挂摄像头（只麦克风）",
                   BS_AUTOCHECKBOX | WS_TABSTOP, 210, 285, 180, 24, IdNoVideo,
                   font);
        addControl(window, L"BUTTON", L"不挂麦克风（只摄像头）",
                   BS_AUTOCHECKBOX | WS_TABSTOP, 400, 285, 180, 24, IdNoAudio,
                   font);

        addControl(window, L"BUTTON", L"启动服务",
                   BS_DEFPUSHBUTTON | WS_TABSTOP, 24, 330, 140, 38, IdStart,
                   font);
        HWND test = addControl(window, L"BUTTON", L"自动检测",
                   BS_PUSHBUTTON | WS_TABSTOP, 176, 330, 140, 38, IdTest, font);
        EnableWindow(test, FALSE);
        addControl(window, L"STATIC", L"服务未启动", SS_CENTERIMAGE, 336, 330,
                   400, 38, IdStatus, font);
        addControl(window, L"STATIC", L"运行日志与检测结果", 0, 24, 386, 200,
                   22, 0, font);
        app.logEdit = addControl(window, L"EDIT", L"",
                   WS_BORDER | ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY |
                   WS_VSCROLL, 24, 410, 717, 175, IdLog, font);
        appendEditLine(app.logEdit, L"动态库版本：" +
                       utf8ToWide(app.api.version()));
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
            dialog.lpstrFilter =
                L"音视频文件\0*.mp4;*.mkv;*.mov;*.avi;*.wmv;*.ts;*.wav;*.mp3;*.m4a;*.flac\0所有文件\0*.*\0";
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
            SetDlgItemTextW(window, IdStatus, L"正在自动检测…");
            if (app.worker.joinable())
                app.worker.join();
            app.worker = std::thread([&app]() {
                USBIP_COMP_FILE_INFO info{};
                info.structSize = sizeof(info);
                app.api.probe(app.filePath.c_str(), &info);
                SelfTestResult result = runSelfTest(app.api, app.handle, info,
                    app.width, app.height, app.fps, app.rate, app.channels,
                    app.tcpPort);
                auto* posted = new SelfTestResult(std::move(result));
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
        auto* result = reinterpret_cast<SelfTestResult*>(lParam);
        if (app.worker.joinable())
            app.worker.join();
        app.busy.store(false);
        EnableWindow(GetDlgItem(window, IdTest), TRUE);
        if (result != nullptr) {
            appendEditLine(app.logEdit, result->text);
            SetDlgItemTextW(window, IdStatus,
                result->passed ? L"检测通过 · 有声有画面" : L"检测未通过 · 查看日志");
            delete result;
        }
        return 0;
    }
    case WM_CLOSE:
        if (app.busy.load()) {
            MessageBoxW(window, L"自动检测正在进行，请等待结束。", L"提示",
                        MB_ICONINFORMATION);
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

int guiMain(HINSTANCE instance, int showCommand)
{
    WNDCLASSW windowClass{};
    windowClass.lpfnWndProc = windowProc;
    windowClass.hInstance = instance;
    windowClass.hCursor = LoadCursor(nullptr, IDC_ARROW);
    windowClass.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    windowClass.lpszClassName = L"UsbipCompositeTestWnd";
    if (!RegisterClassW(&windowClass))
        return 1;
    HWND window = CreateWindowExW(0, windowClass.lpszClassName,
        L"USB/IP 复合设备（摄像头 + 麦克风）",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT, 780, 640, nullptr, nullptr, instance,
        nullptr);
    if (window == nullptr)
        return 1;
    ShowWindow(window, showCommand);
    UpdateWindow(window);
    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return 0;
}

int runCommandLine(Api& api, bool selfMode, const std::wstring& filePath,
                   const std::wstring& reportPath, int forcedWidth,
                   int forcedHeight, int forcedFps, bool disableVideo,
                   bool disableAudio)
{
    std::ofstream report(reportPath, std::ios::trunc | std::ios::binary);
    const auto write = [&report](const std::wstring& text) {
        report << wideToUtf8(text);
        report.flush();
    };

    USBIP_COMP_FILE_INFO info{};
    info.structSize = sizeof(info);
    if (api.probe(filePath.c_str(), &info) != USBIP_COMP_OK) {
        write(L"FAIL: 媒体文件探测失败\n");
        return 2;
    }
    /* 分辨率默认跟随源；命令行可用 w=/h=/fps= 覆盖 —— 高分辨率（如 1080x1920）
     * 编成 MJPEG 后单帧数百 KB，会超出 USB2 HS 等时的 ~3MB/s，测试时通常显式
     * 指定一个较小的输出尺寸。 */
    const int width = forcedWidth > 0 ? forcedWidth
        : (info.hasVideo && info.width > 0 ? info.width : 640);
    const int height = forcedHeight > 0 ? forcedHeight
        : (info.hasVideo && info.height > 0 ? info.height : 480);
    const int fps = forcedFps > 0 ? forcedFps
        : (info.hasVideo && info.fps > 0 ? info.fps : 30);
    const uint32_t rate = info.hasAudio && info.sampleRate > 0
        ? std::clamp<uint32_t>(info.sampleRate, 8000, 96000) : 48000u;
    const uint32_t channels = info.hasAudio && info.channels > 0
        ? std::clamp<uint32_t>(info.channels, 1, 2) : 2u;

    USBIP_COMP_HANDLE handle = api.create();
    if (handle == nullptr)
        return 3;
    USBIP_COMP_CONFIG config{};
    config.structSize = sizeof(config);
    config.tcpPort = 3240;
    config.idVendor = 0xBB20;
    config.idProduct = 0xCD10;
    config.width = width;
    config.height = height;
    config.fps = fps;
    config.videoFormat = USBIP_COMP_VF_MJPEG;
    config.sampleRate = static_cast<int>(rate);
    config.channels = static_cast<int>(channels);
    config.mjpegQuality = 95;
    config.loop = 1;
    config.deviceName = kDeviceName;
    config.filePath = filePath.c_str();
    config.disableVideo = disableVideo ? 1 : 0;
    config.disableAudio = disableAudio ? 1 : 0;
    if (api.start(handle, &config) != USBIP_COMP_OK) {
        write(L"FAIL: 复合设备服务启动失败\n");
        api.destroy(handle);
        return 4;
    }

    std::wstring text;
    bool passed = false;
    if (selfMode) {
        /* 进度逐行落盘：卡死时能直接看出停在哪一步 */
        std::function<void(const std::wstring&)> progress =
            [&write](const std::wstring& s) { write(s + L"\n"); };
        write(L"[step] 服务已启动，开始协议自测\n");
        SelfTestResult result = runSelfTest(api, handle, info, width, height,
                                            fps, rate, channels,
                                            config.tcpPort, &progress);
        text = result.text;
        /* 关掉某一半时，那一半的检查自然不成立，只判断剩下的那一半 */
        if (disableVideo && disableAudio)
            passed = false;
        else if (disableVideo)
            passed = result.text.find(L"音频=通过") != std::wstring::npos;
        else if (disableAudio)
            passed = result.text.find(L"视频=通过") != std::wstring::npos;
        else
            passed = result.passed;
    } else {
        AutoTestResult result = runAutoTest(api, handle, width, height, rate,
                                            channels, config.tcpPort, 5);
        text = result.text;
        passed = result.passed;
    }
    write(L"文件：" + filePath + L"\n");
    write(text + L"\n");
    write(L"[step] 开始停止服务\n");
    api.stop(handle);
    api.destroy(handle);
    write(L"[step] 服务已停止\n");
    return passed ? 0 : 6;
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR commandLine,
                    int showCommand)
{
    AppState app;
    g_app = &app;
    std::wstring error;
    if (!app.api.load(error)) {
        MessageBoxW(nullptr, error.c_str(), L"无法加载复合设备动态库",
                    MB_ICONERROR);
        return 1;
    }

    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::wstring mode;
    std::wstring file;
    std::wstring reportPath;
    int forcedWidth = 0;
    int forcedHeight = 0;
    int forcedFps = 0;
    bool disableVideo = false;
    bool disableAudio = false;
    if (argv != nullptr) {
        for (int i = 1; i < argc; ++i) {
            const std::wstring argument = argv[i];
            if (argument == L"--self" || argument == L"--auto") {
                mode = argument;
            } else if (argument == L"--no-video") {
                disableVideo = true;
            } else if (argument == L"--no-audio") {
                disableAudio = true;
            } else if (argument == L"--report" && i + 1 < argc) {
                reportPath = argv[++i];
            } else if (argument.rfind(L"w=", 0) == 0) {
                forcedWidth = _wtoi(argument.substr(2).c_str());
            } else if (argument.rfind(L"h=", 0) == 0) {
                forcedHeight = _wtoi(argument.substr(2).c_str());
            } else if (argument.rfind(L"fps=", 0) == 0) {
                forcedFps = _wtoi(argument.substr(4).c_str());
            } else if (!argument.empty() && argument[0] != L'-') {
                file = argument;
            }
        }
        LocalFree(argv);
    }

    if (!mode.empty() && !file.empty()) {
        if (reportPath.empty())
            reportPath = executableDirectory() + L"\\usbip_composite_test_report.txt";
        return runCommandLine(app.api, mode == L"--self", file, reportPath,
                              forcedWidth, forcedHeight, forcedFps,
                              disableVideo, disableAudio);
    }

    return guiMain(instance, showCommand);
}
