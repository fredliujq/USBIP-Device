// vcam_log.cpp —— 库内日志出口实现（见 SDK\Include\vcam_log.h）

#include "vcam_log.h"

#include <cstdarg>
#include <cstdio>

namespace {

VCAM_LOG_CB g_sink = nullptr;
void*       g_ctx  = nullptr;

} // namespace

extern "C" void VCamLogSetSink(VCAM_LOG_CB cb, void* ctx)
{
    g_sink = cb;
    g_ctx  = ctx;
}

extern "C" void VCamLogLine(const char* fmt, ...)
{
    char buf[1024];

    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    if (g_sink != nullptr) {
        g_sink(buf, g_ctx);
        return;
    }

#ifdef _DEBUG
    OutputDebugStringA(buf);
    OutputDebugStringA("\n");
#endif
}
