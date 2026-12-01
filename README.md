# USBIP-Device

把普通视频源（文件 / 屏幕 / 直播流 / OBS 共享内存）虚拟成 USB 摄像头的 Windows 工具，基于 USB/IP 协议与复合设备框架。

## 功能

- 多种视频源：本地视频文件、屏幕采集、网络直播流、OBS 共享内存输出
- 麦克风与音频透传
- 配套管理界面 `VNewCam`：添加/编辑摄像头、选择流地址、探测与状态监控
- OBS 插件：把 OBS 合成画面写入共享内存供虚拟摄像头读取

## 目录结构

```
App/VNewCam/          管理界面（WPF）与后端服务
USBDeviceLib/         虚拟设备 SDK、USB/IP 复合设备、媒体管线
QVDEviceAll.sln       完整解决方案
```

## 构建

使用 Visual Studio 2022（需安装 C++ 桌面开发、.NET Framework 4.8 工作负载）打开 `QVDEviceAll.sln`，选择 `x64` 配置编译。

运行/部署目录由各工程 PostBuild 生成到 `RunFiles/`，该目录不入版本库。

## 许可

MIT License，详见 [LICENSE](LICENSE)。
