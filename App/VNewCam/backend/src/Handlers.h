// Handlers.h - IPC 命令注册
#pragma once

#include "CameraManager.h"
#include "Config.h"
#include "DriverManager.h"
#include "IpcServer.h"

#include <functional>
#include <utility>

namespace vcam {

// 把摄像头当前状态写入配置并保存
void SaveAll(Config& cfg, CameraManager& cams);

// 注册全部 IPC 命令处理
void RegisterHandlers(IpcServer& ipc, Config& cfg, CameraManager& cams, DriverManager& drv);

// 由 main.cpp 注册"请求退出"回调（置 main 的 stop 事件）。
// 这样命令处理层不必知道进程级的事件句柄，只依赖一个 callable。
void SetShutdownHandler(std::function<void()> fn);

} // namespace vcam
