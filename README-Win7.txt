VNewCam 构建说明（Windows 7 / VS2019 与 Win10/11 统一口径）

【一套配置，两个方案】
  全树现在只有一套配置：C++ 工程 PlatformToolset = v142、CRT 全静态（Release /MT、Debug /MTd）、
  第三方 ffmpeg 走树内 USBDeviceLib\third_party\ffmpeg（版本锁定 7.0），不引用 D:\Project 下的
  任何其它目录；C# UI（VNewCam）目标框架 .NET Framework 4.8、语言级别 C# 9。
  Win7 用 VS2019 编、Win10/11 用 VS2019 或 VS2022（C++ 需勾选 v142 工具集组件）编，产物一致。

  1) VNewCamBackend.sln（仓库根）——【精简方案】
       含 C# UI（VNewCam）+ 后端 + 摄像头/USBIP 库 + CameraApp；不含鼠标/驱动工程。
       在 Win7 + VS2019 上直接打开即编，不会出现"不兼容、无法加载"的工程。
  2) QVDEviceAll\QVDEviceAll.sln ——【完整方案】
       含鼠标/驱动等全部工程。

【怎么编】
  1. Win7 机装 VS2019，勾选：
       - "使用 C++ 的桌面开发"（C++ 工程）+ Windows 10 SDK 10.0.x；
       - "NET 桌面开发"（UI 工程，提供 .NET Framework 4.8 目标包）；
  2. 打开 VNewCamBackend.sln，选 Debug/x64 或 Release/x64，直接生成；
  3. 产物在各工程 OutDir 与仓库根的 RunFiles\{Debug,Release}\（后端生成后事件会拷 ffmpeg
     运行时与 camera-*.dll / usbip-*.dll / vcam_log-*.dll；UI 会拷自身 + .config + NuGet 依赖）。

【运行前提】
  - C++ 侧：不需要任何 VC 运行库（静态 CRT），也不需要那个自制的 api-ms-win-core-synch-*.dll；
  - UI 侧：需要 .NET Framework 4.8 运行时 —— Win10/11 系统自带；Win7 SP1 装一次
    .NET Framework 4.8 运行时即可（UI 已从 .NET 9 降到 4.8，就是为了能在 Win7 上跑）。

【为什么 C++ 锁 ffmpeg 7.0】
  7.1 的 avcodec-61.dll 会加载期导入 Win8+ 才有的
  api-ms-win-core-synch-l1-2-0（WaitOnAddress / WakeByAddress*）——Win7 上表现为
  "无法定位程序输入点"，进程起不来。该导入来自构建所链的库（不是 ffmpeg 源码：
  7.0/7.1/trunk 的 compat/w32pthreads.h 都只用 SleepConditionVariableSRW）。
  7.0 的 avcodec 导入表干净，且 soname 与 7.1 相同（avcodec-61 / avutil-59 / swscale-8…），
  是 drop-in 替换。升级 ffmpeg 前务必复核：
      dumpbin /imports avcodec-61.dll | findstr api-ms-win-core-synch
  要求命中数为 0。

【为什么 Debug 用静态 CRT】
  /MDd 会依赖 ucrtbased.dll，而 ucrtbased 自己又从上面那个 API Set 取 Sleep →
  Win7 上同样加载失败。现在 Debug 一律 /MTd，Release /MT，部署不需要任何 VC 运行库。

  已废弃方案：曾自制一个同名的 api-ms-win-core-synch-l1-2-0.dll 放在程序目录顶替
  （看起来像投毒，且只治症状）。现已彻底移除，改为上面两处治根。

【UI 的 VS2019 兼容约束（改 UI 代码前必读）】
  App\VNewCam\ui\VNewCam.csproj 顶部有完整说明，要点：
    * 目标框架 net48、LangVersion 9.0 —— 不要用 C# 10+ 语法：文件级命名空间、
      global using（ImplicitUsings）、record struct、list pattern、raw string、required 等；
    * 不要直接用 .NET 5+ 专有 API，需要时在 Compat\Compat.cs 里加兼容封装
      （现有：NowMs / KillTree / WaitAsyncCompat / KeyValuePair 解构 / IsExternalInit）；
    * 字符串切片 s[..n]、末尾索引 a[^1] 在 net48 上不可用（缺 Index/Range），改 Substring / Count-1。

【验收（每次发版建议跑一遍）】
  对 RunFiles\{Debug,Release} 下所有 exe/dll 执行：
      dumpbin /imports <file> | findstr /i "api-ms-win-core-synch WaitOnAddress WakeByAddress ucrtbased vcruntime140d msvcp140d"
  命中数为 0 才算过。

【目录】
  USBDeviceLib\                      摄像头 / USBIP / 日志库（common、SDK\Include 为公共头）
  USBDeviceLib\third_party\ffmpeg    ffmpeg 头文件 / 导入库 / 运行时 DLL（7.0）
  App\CameraApp\                     预览/测试用的小工具（依赖 camera-*.dll）
  App\VNewCam\backend\               后台服务程序
  App\VNewCam\ui\                    界面（WPF / .NET Framework 4.8），图标见 ui\app.ico

【图标】
  ui\app.ico 为多尺寸（16/24/32/48/64/128/256）应用图标：字形取自 Material Design Icons 的
  mdi:video（Apache-2.0），圆角渐变底为本地合成；同时作为 exe 图标与各窗口标题栏图标。

【注意】
  1. VCamBus 驱动是用新版 WDK 编的，Win7 上可能装不上（Win7 只带老版 KMDF）。
  2. Win7 建议 SP1，并补 KB4474419（SHA-2 签名支持）。
