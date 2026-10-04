//
//  vcam_device_common.cpp
//  VNewCamBackend - 本地摄像头后端共用的小工具（实现）
//  代码从 vcambus_device.cpp 原样搬过来，逻辑未改。
//
#include "vcam_device_common.h"

#include "Log.h"          // vcam::LogLine
#include "vcam_log.h"     // VCamLogSetSink

namespace vcam {

std::wstring Utf8ToWide(const std::string& s)
{
    if (s.empty())
        return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    if (n <= 0)
        return {};
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

int HexNibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// 解析 "xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx"（允许花括号）。成功且非全零返回 true。
//
// 【字节序】GUID 结构体的 Data1/Data2/Data3 是【数值】字段，字符串里的前三段就是
// 它们的十六进制数值本身（不是小端字节流）—— 所以这里必须按"数值"解析，绝不能把
// 前 8 个十六进制数字当成 4 个小端字节去拼（那样 Data1 会被字节反转，例如
// 6b91c7bb-… 会被搞成 bbc7916b-…，注册表实例名就和配置字符串对不上）。
// 只有最后的 Data4[8] 是"8 个字节按顺序"。
bool ParseGuidString(const std::string& s, GUID* out)
{
    if (s.empty() || out == nullptr)
        return false;
    unsigned char hex[32];
    int n = 0;
    for (char ch : s) {
        if (ch == '-' || ch == '{' || ch == '}')
            continue;
        const int v = HexNibble(ch);
        if (v < 0 || n >= 32)
            return false;
        hex[n++] = (unsigned char)v;
    }
    if (n != 32)
        return false;

    auto num = [&](int from, int len) -> unsigned long {
        unsigned long x = 0;
        for (int i = 0; i < len; ++i)
            x = (x << 4) | (unsigned long)hex[from + i];
        return x;
    };

    GUID g;
    g.Data1 = (unsigned long)num(0, 8);      // 前三段按数值解析（不反转）
    g.Data2 = (unsigned short)num(8, 4);
    g.Data3 = (unsigned short)num(12, 4);
    for (int i = 0; i < 8; ++i)              // 后 16 位 = Data4[0..7]，按顺序
        g.Data4[i] = (unsigned char)((hex[16 + i * 2] << 4) | hex[16 + i * 2 + 1]);

    if (g.Data1 == 0 && g.Data2 == 0 && g.Data3 == 0) {
        bool allZero = true;
        for (int i = 0; i < 8; ++i)
            if (g.Data4[i] != 0) { allZero = false; break; }
        if (allZero)
            return false;   // 全零 = 未提供，退回随机实例 ID
    }
    *out = g;
    return true;
}

void CALLBACK VcamLogSink(const char* msgUtf8, void* ctx)
{
    (void)ctx;
    if (msgUtf8 != nullptr)
        LogLine("%s", msgUtf8);
}

void RegisterLibLogSink()
{
    VCamLogSetSink(&VcamLogSink, nullptr);
}

} // namespace vcam
