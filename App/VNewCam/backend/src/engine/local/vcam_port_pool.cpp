//
//  vcam_port_pool.cpp
//  VNewCamBackend - vcambus 端口分配器（实现；原在 vcambus_device.cpp 的匿名
//  namespace 里，为让复合后端共用而抽出，逻辑一字未改）。
//
#include "vcam_port_pool.h"

#include <cstdint>
#include <mutex>

namespace vcam {
namespace {

std::mutex g_portMx;
uint32_t   g_portBusy   = 0;   // bit(n-1)=1：port n 已被本进程占用
int        g_portCursor = 1;   // 环形游标（1..16，卸载后不回退）

// 取下一个"本进程未占用"的口号（不标记占用）。须持有 g_portMx。
int NextFreePortLocked()
{
    for (int i = 0; i < 16; ++i) {
        const int p = g_portCursor;
        g_portCursor = (g_portCursor % 16) + 1;
        if ((g_portBusy & (1u << (p - 1))) == 0)
            return p;
    }
    return 0;   // 16 口全被本进程占用
}

} // namespace

int PortNextFree()
{
    std::lock_guard<std::mutex> lk(g_portMx);
    return NextFreePortLocked();
}

void PortMarkBusy(int port)
{
    if (port < 1 || port > 16) return;
    std::lock_guard<std::mutex> lk(g_portMx);
    g_portBusy |= (1u << (port - 1));
    g_portCursor = (port % 16) + 1;
}

void PortRelease(int port)
{
    if (port < 1 || port > 16) return;
    std::lock_guard<std::mutex> lk(g_portMx);
    g_portBusy &= ~(1u << (port - 1));
}

int PortPickExtra(unsigned long camPort)
{
    std::lock_guard<std::mutex> lk(g_portMx);
    // 相机口是在 start() 里挂载成功后才标记占用的，这里必须显式排除 camPort，
    // 否则可能选到相机自己的口。
    for (int i = 0; i < 16; ++i) {
        const int p = NextFreePortLocked();
        if (p == 0)
            return 0;
        if ((unsigned long)p != camPort)
            return p;
    }
    return 0;
}

} // namespace vcam
