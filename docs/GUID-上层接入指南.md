# ATTACH 协议新增 DeviceGuid —— 上层接入指南

> 适用版本：VCamBus 驱动 ≥ 2026-10-01（提交 `b97aa71` 之后构建）
> 目的：解决"每次卸载再重插设备，Windows 都当成一台全新设备"的问题。

## 1. 背景

设备在 Windows 里的身份 = `枚举器\硬件ID\实例ID`，即：

```
HKLM\SYSTEM\CurrentControlSet\Enum\USB\VID_xxxx&PID_xxxx\<实例ID>
```

驱动原先的实例 ID 由"系统时间 + 计数器"随机生成 —— **每次 ATTACH 都不同**，
于是每次都被当成新设备：新建实例键、应用侧要重新选设备、旧实例变成幽灵设备
（就是 `cleanup_vcam_ghosts.ps1` 要清理的那些）。

现在协议在 `VCAM_APP_DEVICE_CONFIG` 末尾新增了一个 16 字节的 `DeviceGuid`：
**上层为每台"逻辑设备"在生成配置时生成一个 GUID 并长期固定**，驱动把它当作
实例 ID。于是只要 GUID 不变，无论重插、换端口、换 hub、甚至改配置内容，
Windows 都认得是同一台设备 —— 实例键复用、设置保留、不再产生幽灵。

## 2. 协议变化（只有一个字段）

`VCAM_APP_DEVICE_CONFIG` **末尾**追加：

```c
GUID   DeviceGuid;    /* 16 字节，必须是结构体最后一个成员 */
```

字段偏移表（驱动侧布局，上层镜像必须一致）：

| 偏移 | 字段 | 大小 |
|---:|---|---:|
| 0 | Port | 4 |
| 4 | HubType | 4 |
| 8 | Vid | 2 |
| 10 | Pid | 2 |
| 12 | DeviceDescLen | 4 |
| 16 | ConfigDescLen | 4 |
| 20 | StringCount | 4 |
| 24 | MaxTransferBytes | 4 |
| 28 | TransferPeriodUs | 4 |
| 32 | IsoMode | 4 |
| 36 | DeviceDesc[18] | 18 |
| 54 | ConfigDesc[2048] | 2048 |
| 2102 | Strings[8]（每条 260） | 2080 |
| **4184** | **DeviceGuid（新增）** | **16** |
| | **结构体总大小** | **4200** |

- 旧结构大小 = **4184**；新结构 = **4200**（差值就是 GUID）
- `DeviceGuid` 必须放在 Strings 之后、结构体最末尾（驱动按 `FIELD_OFFSET`
  判定旧/新协议，位置错了会静默退回旧行为）
- 中间没有额外对齐垫：老结构本来 4 字节对齐，GUID 也是 4 字节对齐

## 3. 上层要改的三件事

### 3.1 镜像结构体加字段（末尾）

```c
#include <guiddef.h>   /* GUID */

typedef struct _VCAM_APP_DEVICE_CONFIG {
    /* ……原有字段原封不动，顺序与大小都不变…… */
    UCHAR  DeviceDesc[18];
    UCHAR  ConfigDesc[2048];
    struct { USHORT LangId; USHORT DataLen; UCHAR Index; UCHAR Data[254]; } Strings[8];
    GUID   DeviceGuid;   /* ← 新增，必须是最后一个成员 */
} VCAM_APP_DEVICE_CONFIG;

/* 布局自检：大小变了/偏移漂了就编译期报错 */
_Static_assert(sizeof(VCAM_APP_DEVICE_CONFIG) == 4200, "layout drift");
_Static_assert(offsetof(VCAM_APP_DEVICE_CONFIG, DeviceGuid) == 4184, "guid offset");
```

C#（后端若是托管代码）示例：

```csharp
[StructLayout(LayoutKind.Sequential)]   // 不要加 Pack，本结构自然对齐即 4
public struct VCamAppDeviceConfig {
    // ……原有字段……
    [MarshalAs(UnmanagedType.ByValArray, SizeConst = 2080)]
    public byte[] Strings;
    public Guid DeviceGuid;   // 16 字节，紧随 Strings 之后
}
// 总大小应为 4200
```

### 3.2 生成配置时：每台设备生成一个 GUID，持久化

- **一台设备 = 一个 GUID**：UVC 摄像头一个、UAC 音频一个（它们是两台独立
  设备，**不要共用**；只有"一台复合设备同时带视频+音频接口"才共用一个）
- 生成后**写进设备配置持久化**（JSON/INI/注册表均可），以后每次 ATTACH 用
  同一个 —— 改分辨率、改格式、换端口都**不改**它
- 生成方式：`CoCreateGuid` / `UuidCreate`（C），`Guid.NewGuid()`（C#）

```c
/* 生成 */
GUID g;
CoCreateGuid(&g);

/* 持久化建议用字符串形式（与驱动实例 ID 完全一致，便于对照）：
 *   11223344-5566-7788-99aa-bbccddeeff00 */
WCHAR sz[64];
RtlStringCchPrintfW(sz, 64,
    L"%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
    g.Data1, g.Data2, g.Data3,
    g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3],
    g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
```

### 3.3 ATTACH 时：填入 GUID，InLen 加 16

```c
VCAM_APP_DEVICE_CONFIG cfg;
memset(&cfg, 0, sizeof(cfg));
/* ……原有赋值…… */
cfg.DeviceGuid = savedGuid;              /* 每台设备固定的那个 */
DWORD inLen = sizeof(cfg);               /* 4200（旧版是 4184） */
DeviceIoControl(hBus, IOCTL_VCAM_APP_ATTACH, &cfg, inLen, ...);
```

**不要**再按旧大小发 InLen —— 新驱动按"InLen 是否覆盖到 DeviceGuid"判定
新旧协议（详见第 4 节）。

## 4. 兼容性（新旧混跑都不会坏）

| 组合 | 行为 |
|---|---|
| 新上层 + 新驱动 | 稳定身份生效：重插/换端口 = 同一台设备 |
| 旧上层 + 新驱动 | 驱动按 InLen 判定无 GUID → 随机实例 ID（旧行为，每次新设备） |
| 新上层 + 旧驱动 | 旧驱动不认识 DeviceGuid，忽略之（InLen 变大不影响）→ 旧行为 |

全零 GUID 等同于"未提供"（驱动退回随机实例 ID），所以"还没来得及生成"
的设备也能安全 ATTACH。

## 5. 怎么确认生效

1. 驱动日志（DebugView 或 `C:\vcambus_dbg.log`，文件每次加载清空重建、
   每行带时间戳）出现：
   ```
   APP_ATTACH: identity=stable-guid port=N
   ```
   出现 `identity=random(legacy)` 说明驱动没收到 GUID —— 检查字段位置/InLen。
2. 注册表实例键（替换成实际 VID/PID/GUID 字符串）：
   ```
   HKLM\SYSTEM\CurrentControlSet\Enum\USB\VID_1234&PID_5678\11223344-5566-7788-99aa-bbccddeeff00
   ```
   DETACH 后重插，**键名不变**即为生效。
3. `TestTool\test_guid_identity.ps1`：驱动侧自测脚本（不依赖上层，直接构造
   带 GUID 的 ATTACH/DETACH 并校验实例键复用），驱动处于已安装状态时执行。

## 6. 常见错误

- **GUID 放到结构体中间或开头**：驱动按末尾偏移 4184 判定，位置不对 = 没提供
- **InLen 忘了 +16**：同上，驱动当作旧协议
- **两台设备复用同一个 GUID 且 VID/PID 相同**：驱动防撞检查会拒绝第二台
  （OBJECT_NAME_COLLISION）—— 一台一个
- **每次 ATTACH 重新生成 GUID**：那等于回到老问题（每次都是新设备）；
  GUID 只在"生成这台设备的配置"时生成一次，之后永久跟随
- **拿用户态 `System.Guid.ToByteArray()` 直接发**：C# Guid 的字节序与 GUID
  结构体不同（Data1/Data2/Data3 是小端混合），序列化结构体时让 marshaller
  处理，或手动按 Data1..Data4 布局拼 16 字节
