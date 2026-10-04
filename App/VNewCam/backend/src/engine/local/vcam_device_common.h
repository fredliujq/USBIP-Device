//
//  vcam_device_common.h
//  VNewCamBackend - 本地摄像头后端共用的小工具
//
//  原先这些函数住在 vcambus_device.cpp 的匿名 namespace 里；现在有第二个本地后端
//  （CompositeDevice，走复合库推流）要用同一套，抽出来避免各抄一份。
//
#pragma once

#include <windows.h>
#include <string>

namespace vcam {

// UTF-8 -> UTF-16（设备名等传给库的 wchar_t* 字段）
std::wstring Utf8ToWide(const std::string& s);

// "xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx"（允许花括号）-> GUID。
// 前三段按【数值】解析（不是小端字节流），与设备实例 ID 一致；空/全零返回 false。
bool ParseGuidString(const std::string& s, GUID* out);

// 库内日志出口 -> 本进程日志（不注册时库走 OutputDebugStringA，日志会丢在 backend 之外）
void CALLBACK VcamLogSink(const char* msgUtf8, void* ctx);

// 把上面的 sink 注册进库（VCamLogSetSink）。两个后端 start 时都调一次。
void RegisterLibLogSink();

} // namespace vcam
