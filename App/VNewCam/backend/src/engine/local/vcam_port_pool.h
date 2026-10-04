//
//  vcam_port_pool.h
//  VNewCamBackend - vcambus 端口分配器（进程级共享）
//
//  原先内聚在 vcambus_device.cpp 的匿名 namespace 里；现在有两个本地后端要用
//  （VcamBusDevice 走 camera 库自己的源引擎，CompositeDevice 走复合库推流），
//  抽出来共用，避免各维护一份"哪些口本进程已占用"的位图。
//
//  为什么需要它：驱动在 REMOVE 后就认为端口可复用，但 PnP 仍在收尾，立即复用
//  同一口会 Code10。所以要记住本进程已占用的口，挂载时从环形游标起挑一个空闲口。
#pragma once

namespace vcam {

// 取下一个"本进程未占用"的口号（不标记占用）。16 口全占用返回 0。
int  PortNextFree();

// 标记端口占用并把游标推到它之后（卸载后不立即复用，避开 PnP 收尾期）。
void PortMarkBusy(int port);

// 归还端口位。
void PortRelease(int port);

// 再取一个空闲口（同一摄像头的音频设备用），保证 != camPort。无空闲返回 0。
int  PortPickExtra(unsigned long camPort);

} // namespace vcam
