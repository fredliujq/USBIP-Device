// DriverManager.cpp - 驱动检测 / 测试签名 / 安装实现
#include "DriverManager.h"

#include <windows.h>
#include <setupapi.h>
#include <newdev.h>
#include <cfgmgr32.h>       // CM_Get_DevNode_Status / DN_* 标志
#include <initguid.h>
#include <devguid.h>

#include <cwchar>
#include <cctype>
#include <cwctype>
#include <string>
#include <filesystem>
#include <algorithm>
#include <vector>

#include "Log.h"

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "cfgmgr32.lib")

namespace vcam {

// ---------------------------------------------------------------------------
// 驱动状态表
// ---------------------------------------------------------------------------
DriverStatus DriverManager::MakeStatus(const std::string& id, const std::string& name,
                                       const std::string& service, const std::string& hwidMatch)
{
    DriverStatus s;
    s.id = id;
    s.name = name;
    s.service = service;
    s.hwidMatch = hwidMatch;
    return s;
}

DriverStatus DriverManager::Detect(const std::string& id)
{
    DriverStatus s;
    if (id == "usbip-win2") {
        // usbip-win2（vadimgrn 版，与 cezanne/usbip-win 完全不同）：
        //   usbip2_ude     —— UDE 模拟主机控制器，设备硬件 ID = ROOT\USBIP_WIN2\UDE
        //   usbip2_filter  —— USBHUB3 上层过滤驱动（Extension INF），随 UDE 设备一起装
        // 设备实例 ID 由 PnP 生成（实测 ROOT\USB\000X），只有硬件 ID 是稳定的。
        s = MakeStatus(id, "usbip-win2 (UDE)", "usbip2_ude", "ROOT\\USBIP_WIN2");
        // 仅服务注册表键存在不代表可用：sc delete 标记删除（重启前服务键残留）
        // 或幽灵设备节点都会误判。要求服务存在 且 有 present 设备节点才算已安装。
        bool svc = ServiceExists(s.service, &s.running);
        s.installed = svc && DeviceExistsByHwid(s.hwidMatch);
    } else if (id == "vcambus") {
        s = MakeStatus(id, "vcambus (自研总线, 开发中)", "vcambus", "VCamBus");
        // 服务注册表键残留（卸载不彻底/幽灵设备）不得判为已安装；要求设备节点真实存在
        bool svc = ServiceExists(s.service, &s.running);
        s.installed = svc && DeviceExistsByHwid(s.hwidMatch);
    } else {
        s.id = id;
    }
    return s;
}

std::vector<DriverStatus> DriverManager::DetectAll()
{
    std::vector<DriverStatus> out;
    out.push_back(Detect("usbip-win2"));
    out.push_back(Detect("vcambus"));
    for (auto& s : out)
        LogLine("[Drv] %s: installed=%d running=%d (svc=%s)", s.id.c_str(),
                s.installed, s.running, s.service.c_str());
    return out;
}

// ---------------------------------------------------------------------------
// 服务 / 设备检测
// ---------------------------------------------------------------------------
bool DriverManager::ServiceExists(const std::string& service, bool* running)
{
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm)
        return false;
    SC_HANDLE svc = OpenServiceA(scm, service.c_str(), SERVICE_QUERY_STATUS);
    bool exists = (svc != nullptr);
    if (exists && running) {
        SERVICE_STATUS ss{};
        if (QueryServiceStatus(svc, &ss))
            *running = (ss.dwCurrentState == SERVICE_RUNNING);
    }
    if (svc)
        CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return exists;
}

bool DriverManager::DeviceExistsByHwid(const std::string& match)
{
    HDEVINFO devs = SetupDiGetClassDevsW(nullptr, nullptr, nullptr,
                                         DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (devs == INVALID_HANDLE_VALUE)
        return false;

    bool found = false;
    SP_DEVINFO_DATA did{};
    did.cbSize = sizeof(did);
    for (DWORD i = 0; !found && SetupDiEnumDeviceInfo(devs, i, &did); i++) {
        wchar_t buf[512] = {};
        DWORD type = 0;
        if (SetupDiGetDeviceRegistryPropertyW(devs, &did, SPDRP_HARDWAREID,
                                              &type, (PBYTE)buf, sizeof(buf), nullptr)) {
            std::wstring wmatch(match.begin(), match.end());
            // 硬件 ID 是多字符串，双 null 结尾
            for (const wchar_t* p = buf; *p; p += wcslen(p) + 1) {
                if (wcsstr(p, wmatch.c_str()) != nullptr) {
                    found = true;
                    break;
                }
            }
        }
    }
    SetupDiDestroyDeviceInfoList(devs);
    return found;
}

// ---------------------------------------------------------------------------
// 测试签名（BCD API，bcd.dll）
// ---------------------------------------------------------------------------
namespace {

typedef LONG NTSTATUS;
typedef void* BCD_STORE_HANDLE;
typedef void* BCD_OBJECT_HANDLE;
typedef NTSTATUS(WINAPI* FnBcdOpenSystemStore)(PCWSTR, BCD_STORE_HANDLE*);
typedef NTSTATUS(WINAPI* FnBcdOpenObject)(BCD_STORE_HANDLE, const GUID*, BCD_OBJECT_HANDLE*);
typedef NTSTATUS(WINAPI* FnBcdGetElementInteger)(BCD_STORE_HANDLE, BCD_OBJECT_HANDLE, ULONG, ULONG*, ULONG64*);
typedef NTSTATUS(WINAPI* FnBcdSetElementInteger)(BCD_STORE_HANDLE, BCD_OBJECT_HANDLE, ULONG, ULONG64);
typedef NTSTATUS(WINAPI* FnBcdCloseObject)(BCD_OBJECT_HANDLE);
typedef NTSTATUS(WINAPI* FnBcdCloseStore)(BCD_STORE_HANDLE);

// BCD 测试签名元素（BCDE_TEST_SIGNING）
const ULONG kBcdTestSigning = 0x16000049;
// {current} = {fa926493-6f1c-11d3-ba8e-00c04fad6611}
const GUID kGUIDCurrent = {0xfa926493, 0x6f1c, 0x11d3,
                           {0xba, 0x8e, 0x00, 0xc0, 0x4f, 0xad, 0x66, 0x11}};

struct BcdApi {
    HMODULE mod = nullptr;
    FnBcdOpenSystemStore    OpenSystemStore = nullptr;
    FnBcdOpenObject         OpenObject = nullptr;
    FnBcdGetElementInteger  GetElementInteger = nullptr;
    FnBcdSetElementInteger  SetElementInteger = nullptr;
    FnBcdCloseObject        CloseObject = nullptr;
    FnBcdCloseStore         CloseStore = nullptr;

    bool Init()
    {
        mod = LoadLibraryW(L"bcd.dll");
        if (!mod)
            return false;
        OpenSystemStore   = (FnBcdOpenSystemStore)GetProcAddress(mod, "BcdOpenSystemStore");
        OpenObject        = (FnBcdOpenObject)GetProcAddress(mod, "BcdOpenObject");
        GetElementInteger = (FnBcdGetElementInteger)GetProcAddress(mod, "BcdGetElementInteger");
        SetElementInteger = (FnBcdSetElementInteger)GetProcAddress(mod, "BcdSetElementInteger");
        CloseObject       = (FnBcdCloseObject)GetProcAddress(mod, "BcdCloseObject");
        CloseStore        = (FnBcdCloseStore)GetProcAddress(mod, "BcdCloseStore");
        if (!OpenSystemStore || !OpenObject || !GetElementInteger || !SetElementInteger ||
            !CloseObject || !CloseStore) {
            FreeLibrary(mod);
            mod = nullptr;
            return false;
        }
        return true;
    }
    ~BcdApi() { if (mod) FreeLibrary(mod); }
};

    // 当前内核是否已以测试签名模式启动：读 SystemStartOptions，含 TESTSIGNING 即生效。
    // 纯 ASCII 比较，无需管理员权限、不受系统语言/编码影响，最可靠。
    static bool IsTestSigningActiveRuntime()
    {
        HKEY hk = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                          L"SYSTEM\\CurrentControlSet\\Control",
                          0, KEY_READ, &hk) != ERROR_SUCCESS)
            return false;
        DWORD size = 0;
        if (RegQueryValueExW(hk, L"SystemStartOptions", nullptr, nullptr, nullptr, &size) != ERROR_SUCCESS) {
            RegCloseKey(hk);
            return false;
        }
        std::wstring val;
        val.resize(size / sizeof(wchar_t) + 1);
        if (RegQueryValueExW(hk, L"SystemStartOptions", nullptr, nullptr,
                            (LPBYTE)val.data(), &size) != ERROR_SUCCESS) {
            RegCloseKey(hk);
            return false;
        }
        RegCloseKey(hk);
        std::wstring low;
        for (wchar_t c : val) low += (wchar_t)::towlower(c);
        return low.find(L"testsig") != std::wstring::npos;
    }

    // BCD 是否已设置测试签名（覆盖"已设置但还没重启"的场景）。
    // 先试 {current}，再试 {default}，提升在 EFI/多启动项等配置下的命中率。
    static bool IsTestSigningSetInBcd()
    {
        BcdApi bcd;
        if (!bcd.Init())
            return false;
        bool found = false;
        BCD_STORE_HANDLE store = nullptr;
        if (bcd.OpenSystemStore(nullptr, &store) == 0 && store) {
            BCD_OBJECT_HANDLE obj = nullptr;
            if (bcd.OpenObject(store, &kGUIDCurrent, &obj) == 0 && obj) {
                ULONG type = 0;
                ULONG64 v = 0;
                if (bcd.GetElementInteger(store, obj, kBcdTestSigning, &type, &v) == 0)
                    found = (v != 0);
                bcd.CloseObject(obj);
            }
            if (!found) {
                // {default} = {9dea862c-5cdd-4e70-acc1-f32b344d4795}
                static const GUID kGUIDDefault = {
                    0x9dea862c, 0x5cdd, 0x4e70,
                    {0xac, 0xc1, 0xf3, 0x2b, 0x34, 0x44, 0xd4, 0x79}};
                if (bcd.OpenObject(store, &kGUIDDefault, &obj) == 0 && obj) {
                    ULONG type = 0;
                    ULONG64 v = 0;
                    if (bcd.GetElementInteger(store, obj, kBcdTestSigning, &type, &v) == 0)
                        found = (v != 0);
                    bcd.CloseObject(obj);
                }
            }
            bcd.CloseStore(store);
        }
        return found;
    }

} // namespace

bool DriverManager::IsTestSigningEnabled()
{
    // 主：当前内核是否以测试签名模式运行（最可靠、无需提权）。
    if (IsTestSigningActiveRuntime()) {
        LogLine("[Drv] testsigning(runtime)=1");
        return true;
    }
    // 后备：BCD 是否已设置（覆盖已设置但还没重启的情况）。
    bool set = IsTestSigningSetInBcd();
    LogLine("[Drv] testsigning final=%d", set ? 1 : 0);
    return set;
}

bool DriverManager::SetTestSigning(bool on)
{
    BcdApi bcd;
    if (!bcd.Init())
        return false;
    bool ok = false;
    BCD_STORE_HANDLE store = nullptr;
    if (bcd.OpenSystemStore(nullptr, &store) == 0 && store) {
        BCD_OBJECT_HANDLE obj = nullptr;
        if (bcd.OpenObject(store, &kGUIDCurrent, &obj) == 0 && obj) {
            ok = (bcd.SetElementInteger(store, obj, kBcdTestSigning, on ? 1 : 0) == 0);
            bcd.CloseObject(obj);
        }
        bcd.CloseStore(store);
    }
    LogLine("[Drv] set testsigning=%d -> %d", on, ok);
    return ok;
}

bool DriverManager::RebootNow()
{
    // 管理员进程默认有 SeShutdownPrivilege
    BOOL ok = ExitWindowsEx(EWX_REBOOT | EWX_FORCE,
                            SHTDN_REASON_MAJOR_OTHER | SHTDN_REASON_MINOR_OTHER);
    LogLine("[Drv] RebootNow -> %d (err=%lu)", ok, GetLastError());
    return ok != FALSE;
}

// ---------------------------------------------------------------------------
// M2 驱动安装 / 卸载（参考 usbip_install.c 已验证的安装逻辑）
// 驱动包资源目录：<exe目录>\drivers\<id>\（与可执行文件相邻）
// ---------------------------------------------------------------------------
namespace {

std::wstring ToWide(const std::string& s)
{
    if (s.empty())
        return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

// UTF-16 -> UTF-8（ToWide 的逆变换）
std::string ToUtf8(const std::wstring& w)
{
    if (w.empty())
        return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(),
                                nullptr, 0, nullptr, nullptr);
    if (n <= 0)
        return {};
    std::string s((size_t)n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n,
                        nullptr, nullptr);
    return s;
}

// 注：原先这里有个 RunCmd() 用来调 devcon.exe / pnputil.exe。
// 驱动安装已全部改为 SetupAPI / CM_ 系列 API（见 InstallDriver 的 vcambus 分支），
// 它随之成为死代码，已删除 —— 顺带不再依赖驱动包里必须带 devcon.exe。
//
// 保留当年踩过的坑作为注释：总线设备装好后【必须】触发一次重新枚举，
// 否则总线枚举不出控制器/集线器（设备节点装上了却不可用，表现为"安装无反应/黑屏"）。
// 现在这一步由 ReenumerateDevices()（CM_Reenumerate_DevNode）完成。

std::string ExeDir()
{
    wchar_t buf[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring p(buf);
    auto pos = p.find_last_of(L"\\");
    if (pos != std::wstring::npos)
        p.resize(pos);
    // 不能写 std::string(p.begin(), p.end())：那是逐 wchar_t 截断成 char，
    // 非 ASCII 路径（中文用户名等）会直接乱码，驱动包目录就找不到了。
    return ToUtf8(p);
}

bool FileExistsW(const std::wstring& p)
{
    DWORD attr = GetFileAttributesW(p.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}


// 注册驱动包到 DriverStore，返回 oemXX.inf 发布名（可空）
bool CopyOemInf(const std::wstring& infPath, std::string* err)
{
    PWSTR oem = nullptr;
    if (!SetupCopyOEMInfW(infPath.c_str(), nullptr, SPOST_PATH, 0,
                          nullptr, 0, nullptr, &oem)) {
        DWORD e = GetLastError();
        if (err)
            *err = "注册驱动包失败(SetupCopyOEMInf err=" + std::to_string(e) + ")";
        LogLine("[Drv] SetupCopyOEMInf(%ls) failed err=%lu", infPath.c_str(), e);
        return false;
    }
    LogLine("[Drv] SetupCopyOEMInf(%ls) -> %ls", infPath.c_str(),
            oem ? oem : L"");
    return true;
}

// 创建 root 枚举设备 + 设硬件 ID + 注册 + 装驱动。
//
// 【设备创建方式必须对齐厂商已验证的 devcon install】（见 Install\install.bat）：
//   SetupDiCreateDeviceInfo(设备信息集, 类名, &ClassGuid, NULL, NULL, DICD_GENERATE_ID, &did)
// 由 PnP 生成 "ROOT\<类名>\0000" 形式的实例 ID —— VCamBus 实测就是 ROOT\USB\0000
// （"USB" 是 VCamBus.inf 的 Class）。旧代码把 "root\VCamBus" 当 DeviceName 传，
// 而它【不是合法的完整实例 ID】（只有 enumerator\deviceid 两段，缺实例段），
// SetupDiCreateDeviceInfo 立即失败 → 后面什么都装不上，就是"驱动装不上"的直接原因。
//
//   generateId=true ：deviceName 传【类名】，加 DICD_GENERATE_ID（devcon 路径，vcambus 用）
//   generateId=false：deviceName 传【完整实例 ID】，不加（上游 usbip_install.c 路径）
//
// 设备已存在则视为已安装（幂等）。
bool InstallRootDevice(const std::string& deviceName, bool generateId,
                       const GUID& classGuid, const std::string& hwid,
                       const std::wstring& infPath, std::string* err)
{
    HDEVINFO devs = SetupDiGetClassDevsW(&classGuid, nullptr, nullptr, 0);
    if (devs == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        LogLine("[Drv] SetupDiGetClassDevsW 失败 err=%lu", e);
        if (err)
            *err = "创建设备信息集失败(SetupDiGetClassDevs err=" +
                   std::to_string(e) + ")";
        return false;
    }

    SP_DEVINFO_DATA did{};
    did.cbSize = sizeof(did);
    std::wstring wDevId = ToWide(deviceName);
    const DWORD createFlags = generateId ? DICD_GENERATE_ID : 0;

    if (!SetupDiCreateDeviceInfoW(devs, wDevId.c_str(), &classGuid, nullptr, nullptr,
                                  createFlags, &did)) {
        DWORD e = GetLastError();
        if (e == ERROR_DEVINST_ALREADY_EXISTS) {
            // 已安装：打开后直接返回成功
            bool ok = SetupDiOpenDeviceInfoW(devs, wDevId.c_str(), nullptr, 0, &did);
            SetupDiDestroyDeviceInfoList(devs);
            LogLine("[Drv] %s already exists (ok=%d)", deviceName.c_str(), ok);
            return ok;
        }
        LogLine("[Drv] SetupDiCreateDeviceInfo(name=%s flags=0x%lX) 失败 err=%lu",
                deviceName.c_str(), (unsigned long)createFlags, e);
        if (err)
            *err = "创建设备节点失败(SetupDiCreateDeviceInfo err=" + std::to_string(e) + ")";
        SetupDiDestroyDeviceInfoList(devs);
        return false;
    }
    {
        wchar_t inst[MAX_DEVICE_ID_LEN] = {};
        if (SetupDiGetDeviceInstanceIdW(devs, &did, inst, MAX_DEVICE_ID_LEN, nullptr))
            LogLine("[Drv] 新建设备实例: %ls（硬件 ID %s）", inst, hwid.c_str());
    }

    // 硬件 ID 为多字符串（双 null 结尾）。
    // 字节数必须正好 = (字符数 + 2 个结尾 null) * sizeof(wchar_t)，
    // 与 usbip_install.c 的 (strlen(hwid) + 2) 一致；多给一个 wchar 会把缓冲
    // 末尾多写一个 null，虽然通常被容忍，但属于越界读，这里按正确长度传。
    std::string hwidZ = hwid;
    hwidZ.push_back('\0');
    hwidZ.push_back('\0');
    std::wstring wHwid = ToWide(hwidZ);
    DWORD hwidBytes = (DWORD)(wHwid.size() * sizeof(wchar_t));
    if (!SetupDiSetDeviceRegistryPropertyW(devs, &did, SPDRP_HARDWAREID,
                                           (const BYTE*)wHwid.c_str(), hwidBytes)) {
        DWORD e = GetLastError();
        LogLine("[Drv] SetupDiSetDeviceRegistryProperty(SPDRP_HARDWAREID=%s) 失败 err=%lu",
                hwid.c_str(), e);
        if (err)
            *err = "设置硬件 ID 失败(SetupDiSetDeviceRegistryProperty err=" +
                   std::to_string(e) + ")";
        SetupDiDestroyDeviceInfoList(devs);
        return false;
    }

    if (!SetupDiCallClassInstaller(DIF_REGISTERDEVICE, devs, &did)) {
        DWORD e = GetLastError();
        LogLine("[Drv] DIF_REGISTERDEVICE 失败 err=%lu", e);
        // ERROR_DI_DO_DEFAULT = 没有类安装器，让调用方走默认注册处理。
        // USB 类的类安装器在这些设备上就会返回它（卸载路径的 DIF_REMOVE
        // 已经踩过同一个坑）。这里必须补 SetupDiRegisterDeviceInfo，
        // 否则设备注册不成功，随后的 DiInstallDevice 一定失败 —— 表现为
        // "驱动装不上"，而且旧代码连日志都不打。
        if (e == ERROR_DI_DO_DEFAULT) {
            if (!SetupDiRegisterDeviceInfo(devs, &did, 0, nullptr, nullptr, nullptr)) {
                e = GetLastError();
                LogLine("[Drv] SetupDiRegisterDeviceInfo 失败 err=%lu", e);
                if (err)
                    *err = "注册设备失败(SetupDiRegisterDeviceInfo err=" +
                           std::to_string(e) + ")";
                SetupDiDestroyDeviceInfoList(devs);
                return false;
            }
            LogLine("[Drv] DIF_REGISTERDEVICE 走默认注册处理成功");
        } else {
            if (err)
                *err = "注册设备失败(DIF_REGISTERDEVICE err=" + std::to_string(e) + ")";
            SetupDiDestroyDeviceInfoList(devs);
            return false;
        }
    }

    if (!DiInstallDevice(nullptr, devs, &did, nullptr, 0, nullptr)) {
        DWORD e = GetLastError();
        LogLine("[Drv] DiInstallDevice 失败 err=%lu，回退 UpdateDriverForPlugAndPlayDevices", e);
        SetupDiDestroyDeviceInfoList(devs);
        // 回退到 devcon 用的同一个 API（按硬件 ID 找已注册设备 + 指定 INF 强制安装）。
        // devcon install 走的就是它，是厂商已验证的路径。
        BOOL reboot = FALSE;
        if (!UpdateDriverForPlugAndPlayDevicesW(nullptr, ToWide(hwid).c_str(),
                                                infPath.c_str(), INSTALLFLAG_FORCE, &reboot)) {
            DWORD e2 = GetLastError();
            LogLine("[Drv] UpdateDriverForPlugAndPlayDevices 失败 err=%lu", e2);
            if (err)
                *err = "安装设备失败(DiInstallDevice err=" + std::to_string(e) +
                       ", UpdateDriverForPlugAndPlayDevices err=" + std::to_string(e2) + ")";
            return false;
        }
        LogLine("[Drv] UpdateDriverForPlugAndPlayDevices 成功（reboot=%d）", (int)reboot);
        LogLine("[Drv] %s installed", deviceName.c_str());
        return true;
    }

    SetupDiDestroyDeviceInfoList(devs);
    LogLine("[Drv] %s installed", deviceName.c_str());
    return true;
}

// 重新枚举全部设备（等价 pnputil /scan-devices + devcon rescan）。
// 总线驱动装好之后必须做一次：控制器与集线器是总线自己枚举出来的子设备，
// 不触发重新枚举它们不会出现（表现为"装了驱动但挂不上摄像头"）。
bool ReenumerateDevices()
{
    DEVINST root = 0;
    CONFIGRET cr = CM_Locate_DevNodeW(&root, nullptr, CM_LOCATE_DEVNODE_NORMAL);
    if (cr != CR_SUCCESS) {
        LogLine("[Drv] CM_Locate_DevNode 失败 cr=%lu", (unsigned long)cr);
        return false;
    }
    cr = CM_Reenumerate_DevNode(root, CM_REENUMERATE_SYNCHRONOUS);
    LogLine("[Drv] CM_Reenumerate_DevNode -> cr=%lu", (unsigned long)cr);
    return cr == CR_SUCCESS;
}

// 按【设备实例 ID 前缀】移除设备（等价 devcon remove <id 模式>）。
//
// 实例后缀（0000/0001…）每次安装都可能变，写死完整实例 ID 必然打不开，
// 所以这里按前缀匹配。
//
// 返回移除成功的个数。
int RemoveDevicesByIdPrefix(const std::wstring& prefix)
{
    // 先收集再删：不能在枚举同一个 HDEVINFO 的过程中删除元素
    std::vector<std::wstring> ids;
    HDEVINFO devs = SetupDiGetClassDevs(nullptr, nullptr, nullptr, DIGCF_ALLCLASSES);
    if (devs == INVALID_HANDLE_VALUE) {
        LogLine("[Drv] RemoveDevicesByIdPrefix: SetupDiGetClassDevs 失败 %lu", GetLastError());
        return 0;
    }
    for (DWORD i = 0;; ++i) {
        SP_DEVINFO_DATA did{};
        did.cbSize = sizeof(did);
        if (!SetupDiEnumDeviceInfo(devs, i, &did))
            break;
        wchar_t id[MAX_DEVICE_ID_LEN] = {};
        if (!SetupDiGetDeviceInstanceIdW(devs, &did, id, MAX_DEVICE_ID_LEN, nullptr))
            continue;
        if (_wcsnicmp(id, prefix.c_str(), prefix.size()) == 0)
            ids.push_back(id);
    }
    SetupDiDestroyDeviceInfoList(devs);

    if (ids.empty())
        return 0;

    int ok = 0;
    for (const std::wstring& id : ids) {
        HDEVINFO d = SetupDiCreateDeviceInfoList(nullptr, nullptr);
        if (d == INVALID_HANDLE_VALUE)
            continue;
        SP_DEVINFO_DATA did{};
        did.cbSize = sizeof(did);
        bool removed = false;
        DWORD e = 0;
        if (SetupDiOpenDeviceInfoW(d, id.c_str(), nullptr, 0, &did)) {
            // 先禁用：正在运行（DN_STARTED）的设备节点直接 DIF_REMOVE 常常失败，
            // 禁用会先让 PnP 把它停下来 —— 这是"卸载了刷新又还在"的常见根因。
            CONFIGRET cr = CM_Disable_DevNode(did.DevInst, 0);
            if (cr != CR_SUCCESS) {
                LogLine("[Drv] 禁用设备节点 %ls 返回 cr=%lu（继续尝试移除）",
                        id.c_str(), (unsigned long)cr);
            }
            // DIF_REMOVE 等价于 devcon remove，会删掉设备节点
            removed = SetupDiCallClassInstaller(DIF_REMOVE, d, &did);
            if (!removed) {
                e = GetLastError();
                if (e == ERROR_DI_DO_DEFAULT) {   // 无类安装器：走默认处理
                    removed = SetupDiRemoveDevice(d, &did);
                    e = GetLastError();
                }
            }
        } else {
            e = GetLastError();
        }
        SetupDiDestroyDeviceInfoList(d);

        if (removed) {
            ++ok;
            LogLine("[Drv] 已移除设备节点: %ls", id.c_str());
        } else {
            LogLine("[Drv] 移除设备节点失败: %ls err=%lu", id.c_str(), e);
        }
    }
    LogLine("[Drv] RemoveDevicesByIdPrefix(%ls): 匹配 %zu 个，移除 %d 个",
            prefix.c_str(), ids.size(), ok);
    return ok;
}

// 硬件 ID 多字符串里是否命中给定模式（前缀匹配，忽略大小写）。
// 传入 "USB\\ROOT_VHUB20&VID_BB10" 可命中 "USB\ROOT_VHUB20&VID_BB10&PID_1002"。
//
// ⚠️ 模式里必须带本项目的 VID_BB10，不能只写到 "USB\\ROOT_VHUB20"：
//    ROOT_VHUB2x 是公共命名，vusbbus 的集线器是
//    USB\ROOT_VHUB20&VID1086&PID1002，按公共前缀匹配会连它一起命中。
bool HwidListMatches(const wchar_t* list, const std::wstring& pattern)
{
    for (const wchar_t* p = list; *p; p += wcslen(p) + 1) {
        if (_wcsnicmp(p, pattern.c_str(), pattern.size()) == 0)
            return true;
    }
    return false;
}

// 按【硬件 ID】枚举设备实例 ID（不加 DIGCF_PRESENT，含"非存在"幽灵节点）。
//
// 为什么不用实例 ID 前缀匹配根总线设备：它的实例 ID 不稳定 ——
//   * 本程序 API 安装（SetupDiCreateDeviceInfo）创建的是 ROOT\VCAMBUS\xxxx；
//   * 历史 devcon install 创建的却是 ROOT\USB\0000；
// 两者硬件 ID 都是 root\VCamBus，只有硬件 ID 是可靠的定位依据。
std::vector<std::wstring> FindDeviceInstancesByHwid(const std::wstring& pattern)
{
    std::vector<std::wstring> ids;
    HDEVINFO devs = SetupDiGetClassDevsW(nullptr, nullptr, nullptr, DIGCF_ALLCLASSES);
    if (devs == INVALID_HANDLE_VALUE) {
        LogLine("[Drv] FindDeviceInstancesByHwid: SetupDiGetClassDevs 失败 %lu", GetLastError());
        return ids;
    }
    for (DWORD i = 0;; ++i) {
        SP_DEVINFO_DATA did{};
        did.cbSize = sizeof(did);
        if (!SetupDiEnumDeviceInfo(devs, i, &did))
            break;
        wchar_t buf[1024] = {};
        DWORD type = 0;
        if (!SetupDiGetDeviceRegistryPropertyW(devs, &did, SPDRP_HARDWAREID,
                                               &type, (PBYTE)buf, sizeof(buf), nullptr))
            continue;
        if (!HwidListMatches(buf, pattern))
            continue;
        wchar_t id[MAX_DEVICE_ID_LEN] = {};
        if (SetupDiGetDeviceInstanceIdW(devs, &did, id, MAX_DEVICE_ID_LEN, nullptr))
            ids.push_back(id);
    }
    SetupDiDestroyDeviceInfoList(devs);
    return ids;
}

// 卸载单个设备节点（连带其子设备）。参考 usbip-win 的 usbip_install.c / uninstall_device。
//
// DiUninstallDevice 与 DIF_REMOVE 的关键差别：它会一并移除【子设备】。删掉根
// 总线设备后，总线驱动不再被加载，也就不会再把手下的控制器/集线器重新枚举出来
// —— 这正是"卸载完一刷新又显示已安装"的根治点。
bool UninstallDeviceInstance(const std::wstring& instId)
{
    HDEVINFO devs = SetupDiCreateDeviceInfoList(nullptr, nullptr);
    if (devs == INVALID_HANDLE_VALUE) {
        LogLine("[Drv] UninstallDeviceInstance: 创建设备信息集失败 %lu", GetLastError());
        return false;
    }
    SP_DEVINFO_DATA did{};
    did.cbSize = sizeof(did);
    bool ok = false;
    if (!SetupDiOpenDeviceInfoW(devs, instId.c_str(), nullptr, 0, &did)) {
        LogLine("[Drv] UninstallDeviceInstance: 打开 %ls 失败 %lu", instId.c_str(), GetLastError());
    } else {
        ok = DiUninstallDevice(nullptr, devs, &did, 0, nullptr) != FALSE;
        if (!ok)
            LogLine("[Drv] UninstallDeviceInstance: DiUninstallDevice(%ls) 失败 %lu",
                    instId.c_str(), GetLastError());
    }
    SetupDiDestroyDeviceInfoList(devs);
    return ok;
}

// 移除全部 VCamBus 设备节点，返回移除成功的个数。
//
// 先按硬件 ID 卸载根总线设备（root\VCamBus，会连带子设备），再兜底清理控制器/
// 集线器，最后按实例 ID 前缀补一刀历史残留。
int RemoveAllVcamDevices()
{
    int removed = 0;

    // 1) 根总线设备（DiUninstallDevice 会连同其子设备一起移除）
    for (const std::wstring& id : FindDeviceInstancesByHwid(L"root\\VCamBus")) {
        if (UninstallDeviceInstance(id)) {
            ++removed;
            LogLine("[Drv] 已卸载总线根设备: %ls", id.c_str());
        } else {
            LogLine("[Drv] 卸载总线根设备失败: %ls", id.c_str());
        }
    }

    // 2) 控制器 / 集线器（根设备已删时通常已随之消失，这里兜底）
    //
    // ⚠️ 集线器模式必须带本项目自己的 VID_BB10。
    //    "ROOT_VHUB2x" 是公共命名，vusbbus 的集线器也是
    //    USB\ROOT_VHUB20&VID1086&PID1002 —— 只写到 "USB\ROOT_VHUB20" 匹配，
    //    会把对方的集线器一并命中并删除。
    const wchar_t* const kChildHwids[] = {
        L"VCamBus\\vehci", L"VCamBus\\vxhci",
        L"USB\\ROOT_VHUB20&VID_BB10&PID_1002",
        L"USB\\ROOT_VHUB30&VID_BB10&PID_1003",
    };
    for (const wchar_t* hwid : kChildHwids) {
        for (const std::wstring& id : FindDeviceInstancesByHwid(hwid)) {
            if (UninstallDeviceInstance(id)) {
                ++removed;
                LogLine("[Drv] 已卸载子设备: %ls", id.c_str());
            }
        }
    }

    // 3) 按实例 ID 前缀兜底，清理上面没覆盖到的历史命名
    //    同样必须带 VID_BB10：实例 ID 形如
    //    USB\ROOT_VHUB20&VID_BB10&PID_1002\XXXX，而 vusbbus 的是
    //    USB\ROOT_VHUB20&VID1086&PID1002\XXXX —— 前缀只写到 ROOT_VHUB20 会两者通吃。
    removed += RemoveDevicesByIdPrefix(L"VCAMBUS\\");
    removed += RemoveDevicesByIdPrefix(L"ROOT\\VCAMBUS");
    removed += RemoveDevicesByIdPrefix(L"USB\\ROOT_VHUB20&VID_BB10");
    removed += RemoveDevicesByIdPrefix(L"USB\\ROOT_VHUB30&VID_BB10");

    LogLine("[Drv] RemoveAllVcamDevices: 共移除 %d 个设备节点", removed);
    return removed;
}

// 移除全部 usbip-win2 设备节点，返回移除个数。
//
// 硬件 ID 固定为 ROOT\USBIP_WIN2\UDE（对应官方卸载用的
// `devnode remove ROOT\USBIP_WIN2\UDE root` / `pnputil /remove-device /deviceid … /subtree`），
// 而实例 ID 是 PnP 生成的 ROOT\USB\000X，所以只能按硬件 ID 定位。
int RemoveAllUsbipWin2Devices()
{
    int removed = 0;
    for (const std::wstring& id : FindDeviceInstancesByHwid(L"ROOT\\USBIP_WIN2")) {
        if (UninstallDeviceInstance(id)) {
            ++removed;
            LogLine("[Drv] 已卸载 usbip-win2 设备: %ls", id.c_str());
        }
    }
    LogLine("[Drv] RemoveAllUsbipWin2Devices: 移除 %d 个设备节点", removed);
    return removed;
}

// ---------------------------------------------------------------------------
// 幽灵（非存在）设备节点清理：只清理【本项目的虚拟设备】（摄像头 + 麦克风）这一类
//
// 摄像头卸载（IOCTL_VCAM_REMOVE_DEVICE）后，Windows 会把设备节点保留成"非存在
// 设备"，在「设备管理器 -> 显示隐藏设备」里灰显。这本是 Windows 的设计（便于
// 下次插入同一设备时沿用驱动设置），但虚拟摄像头设备描述符 iSerialNumber=0
// （USBDeviceLib\Camera\uvc_tables.h），Windows 只能用父节点位置哈希合成实例
// ID（USB\VID_BB10&PID_CC10&MI_00\4&xxxxxxxx&0&0000，中间 8 位每次挂载都变），
// 于是每卸载一次就多留一个灰节点、名字还完全一样。堆积后 dshow/MF 可能枚举到
// 残留实例（播放器黑屏/花屏），排查结论会被污染。
//
// 清理范围【只限本项目的虚拟设备】：摄像头与麦克风各自的功能接口(MI_00) +
// 它所在的复合设备父节点。麦克风同理会堆 —— 它在「声音设置 -> 输入」里表现为
// 一串同名的"麦克风 (N- VCam Virtual Mic)"，端点一多就很难分辨当前在用的那台。
// 虚拟 Hub（ROOT_VHUB20/30）与虚拟控制器（VCAMBUS\VEHCI/VXHCI）是总线驱动
// 安装时建立的基础设施，删掉就再也挂不上设备，绝不清理。
// 且只删 Status != OK 的节点（正在使用的 Status=OK 一律保留），按 子 -> 父
// 顺序删（先删子节点，否则父节点带着子节点删会失败）。
// ---------------------------------------------------------------------------
// 数组顺序 = 删除顺序：功能接口 -> 复合设备父节点（两组之间没有父子关系，
// 先后不影响；组内必须先接口后父节点）
const wchar_t* const kGhostPatterns[] = {
    L"USB\\VID_BB10&PID_CC10&MI_00\\",   // 摄像头功能接口（"照相机"下）
    L"USB\\VID_BB10&PID_CC10\\",         // 摄像头所在的 USB Composite Device 父节点
    L"USB\\VID_BB10&PID_CC20&MI_00\\",   // 麦克风功能接口（"音频输入和输出"下）
    L"USB\\VID_BB10&PID_CC20\\"          // 麦克风所在的 USB Composite Device 父节点
};
const size_t kGhostPatternCount = sizeof(kGhostPatterns) / sizeof(kGhostPatterns[0]);

// 命中的模式下标（即删除顺序），未命中返回 -1
int GhostPatternIndex(const std::wstring& id)
{
    for (size_t i = 0; i < kGhostPatternCount; ++i) {
        const size_t n = wcslen(kGhostPatterns[i]);
        if (id.size() >= n && _wcsnicmp(id.c_str(), kGhostPatterns[i], n) == 0)
            return (int)i;
    }
    return -1;
}

// 是否"幽灵"：等价于 Get-PnpDevice 里 Status != OK。
//   CM_Get_DevNode_Status 失败  -> devnode 已不存在（最典型的幽灵）
//   未启动 / 已断开            -> Disconnected / Unknown / 有问题
// Status=OK（已启动）的正在使用节点一律不动。
bool IsGhostDevNode(DEVINST inst, ULONG* outStatus, ULONG* outProblem)
{
    ULONG status = 0, problem = 0;
    CONFIGRET cr = CM_Get_DevNode_Status(&status, &problem, inst, 0);
    if (outStatus)  *outStatus  = status;
    if (outProblem) *outProblem = problem;
    if (cr != CR_SUCCESS)                       return true;
    if ((status & DN_STARTED) == 0)             return true;
    if ((status & DN_DEVICE_DISCONNECTED) != 0) return true;
    return false;
}

struct GhostNode {
    std::wstring id;
    int          order   = 0;
    ULONG        status  = 0;
    ULONG        problem = 0;
};

std::vector<GhostNode> CollectGhostNodes()
{
    std::vector<GhostNode> out;
    // 不加 DIGCF_PRESENT：只有这样才能枚举到非存在（幽灵）节点
    HDEVINFO devs = SetupDiGetClassDevs(nullptr, nullptr, nullptr, DIGCF_ALLCLASSES);
    if (devs == INVALID_HANDLE_VALUE) {
        LogLine("[Drv] PurgeVcamGhosts: SetupDiGetClassDevs 失败 %lu", GetLastError());
        return out;
    }
    for (DWORD i = 0;; ++i) {
        SP_DEVINFO_DATA did{};
        did.cbSize = sizeof(did);
        if (!SetupDiEnumDeviceInfo(devs, i, &did))
            break;
        wchar_t id[MAX_DEVICE_ID_LEN] = {};
        if (!SetupDiGetDeviceInstanceIdW(devs, &did, id, MAX_DEVICE_ID_LEN, nullptr))
            continue;
        const int order = GhostPatternIndex(id);
        if (order < 0)
            continue;
        ULONG st = 0, pb = 0;
        if (!IsGhostDevNode(did.DevInst, &st, &pb))
            continue;
        GhostNode g;
        g.id = id; g.order = order; g.status = st; g.problem = pb;
        out.push_back(std::move(g));
    }
    SetupDiDestroyDeviceInfoList(devs);
    return out;
}

// ---- 音频端点（SWD\MMDEVAPI）：只能按 FriendlyName 认领 ----------------------
// 实测这些节点不带底层设备线索：DEVPKEY_Device_Parent = HTREE\ROOT\0，
// ContainerId = {0000...FFFF}（设备移除时被清空），HardwareIds 恒为
// "MMDEVAPI\AudioEndpoints"。唯一带信息的是 FriendlyName："麦克风 (<设备名>)"，
// 其中 <设备名> 就是挂载时调用方给的名字。所以按"名字里含调用方给的名字"认领。
const wchar_t* const kAudioEndpointPrefix = L"SWD\\MMDEVAPI\\";

// 大小写不敏感的子串查找（wcsstr 是大小写敏感的，设备名大小写不该影响清理）
bool ContainsNoCase(const wchar_t* hay, const wchar_t* needle)
{
    if (hay == nullptr || needle == nullptr || needle[0] == L'\0')
        return false;
    const size_t nl = wcslen(needle);
    for (const wchar_t* p = hay; *p != L'\0'; ++p)
        if (_wcsnicmp(p, needle, nl) == 0)
            return true;
    return false;
}

std::vector<GhostNode> CollectGhostEndpoints(const std::vector<std::wstring>& hints)
{
    std::vector<GhostNode> out;
    if (hints.empty())
        return out;

    // 不加 DIGCF_PRESENT：只有这样才能枚举到非存在（幽灵）节点
    HDEVINFO devs = SetupDiGetClassDevs(nullptr, nullptr, nullptr, DIGCF_ALLCLASSES);
    if (devs == INVALID_HANDLE_VALUE)
        return out;

    for (DWORD i = 0;; ++i) {
        SP_DEVINFO_DATA did{};
        did.cbSize = sizeof(did);
        if (!SetupDiEnumDeviceInfo(devs, i, &did))
            break;
        wchar_t id[MAX_DEVICE_ID_LEN] = {};
        if (!SetupDiGetDeviceInstanceIdW(devs, &did, id, MAX_DEVICE_ID_LEN, nullptr))
            continue;
        if (_wcsnicmp(id, kAudioEndpointPrefix, wcslen(kAudioEndpointPrefix)) != 0)
            continue;

        ULONG st = 0, pb = 0;
        if (!IsGhostDevNode(did.DevInst, &st, &pb))
            continue;                        // 在场（Status=OK）的端点一律不动

        wchar_t name[512] = {};
        if (!SetupDiGetDeviceRegistryPropertyW(devs, &did, SPDRP_FRIENDLYNAME,
                                               nullptr, (PBYTE)name, sizeof(name), nullptr))
            continue;

        bool hit = false;
        for (const std::wstring& h : hints) {
            if (ContainsNoCase(name, h.c_str())) { hit = true; break; }
        }
        if (!hit)
            continue;

        GhostNode g;
        g.id = id;
        // order 取 pattern 数（最大）= 排在所有 USB 节点之后删：先摘 USB 设备、
        // 再清端点，日志里顺序也和现象一致。
        g.order = (int)kGhostPatternCount;
        g.status = st;
        g.problem = pb;
        out.push_back(std::move(g));
    }
    SetupDiDestroyDeviceInfoList(devs);
    return out;
}

// oemXX.inf 里是否包含给定文本。INF 可能是 ANSI 也可能是 UTF-16LE，
// 两种编码各搜一遍。
bool InfFileContains(const std::wstring& path, const std::string& needle)
{
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f)
        return false;
    std::string data;
    char tmp[4096];
    size_t n;
    while ((n = fread(tmp, 1, sizeof tmp, f)) > 0)
        data.append(tmp, n);
    fclose(f);

    if (data.find(needle) != std::string::npos)
        return true;
    // UTF-16LE：把 needle 摊成 wchar_t 序列再找
    std::wstring w = ToWide(needle);
    if (data.size() >= w.size() * sizeof(wchar_t)) {
        const char* p = data.data();
        const char* end = p + data.size() - w.size() * sizeof(wchar_t);
        for (; p <= end; ++p) {
            if (memcmp(p, w.data(), w.size() * sizeof(wchar_t)) == 0)
                return true;
        }
    }
    return false;
}

// 在 %windir%\inf\oem*.inf 里按内容找驱动包，返回其完整路径。
bool FindOemInfPathByContent(const std::string& needle, std::wstring* outPath)
{
    wchar_t windir[MAX_PATH] = {};
    GetWindowsDirectoryW(windir, MAX_PATH);
    std::wstring pattern = std::wstring(windir) + L"\\inf\\oem*.inf";
    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW(pattern.c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE)
        return false;
    bool found = false;
    do {
        std::wstring path = std::wstring(windir) + L"\\inf\\" + fd.cFileName;
        if (InfFileContains(path, needle)) {
            if (outPath)
                *outPath = path;
            found = true;
            break;
        }
    } while (FindNextFileW(hFind, &fd));
    FindClose(hFind);
    return found;
}

// 在 DriverStore 的 FileRepository 里找 <dirPattern>\<infName> 的完整路径。
// （dirPattern 形如 "usbip2_filter.inf_amd64_*"）
bool FindDriverStoreInf(const std::wstring& dirPattern, const std::wstring& infName,
                        std::wstring* outPath)
{
    wchar_t windir[MAX_PATH] = {};
    GetWindowsDirectoryW(windir, MAX_PATH);
    const std::wstring repo = std::wstring(windir) +
                              L"\\System32\\DriverStore\\FileRepository\\";
    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW((repo + dirPattern).c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE)
        return false;
    bool found = false;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            continue;
        std::wstring p = repo + fd.cFileName + L"\\" + infName;
        if (FileExistsW(p)) {
            if (outPath)
                *outPath = p;
            found = true;
            break;
        }
    } while (FindNextFileW(hFind, &fd));
    FindClose(hFind);
    return found;
}

// 安装驱动包：等价 pnputil /add-driver <inf> /install。
//
// 与 SetupCopyOEMInf 的【关键区别】：它会把包注册进 DriverStore，**并真正安装到
// 所有匹配的设备上**。对 Extension INF（usbip2_filter 挂在 USB\ROOT_HUB30 上）
// 这是必须的 —— 只注册不安装，扩展不会落到集线器上，AddService 也不会执行，
// 于是集线器带着上层过滤引用却找不到 usbip2_filter 服务，启动即报
// "配置信息不完整或已损坏（代码 19）"。
bool InstallDriverPackage(const std::wstring& infPath)
{
    BOOL reboot = FALSE;
    BOOL ok = DiInstallDriverW(nullptr, infPath.c_str(), 0, &reboot);
    LogLine("[Drv] DiInstallDriver(%ls) -> %d（reboot=%d, err=%lu）",
            infPath.c_str(), (int)ok, (int)reboot, ok ? 0 : GetLastError());
    return ok != FALSE;
}

// 卸载驱动包：等价 pnputil /delete-driver <inf> /uninstall。
//
// 与 SetupUninstallOEMInf 的【关键区别】：它会先把驱动从使用它的设备上卸掉，
// 再删包。只调 SetupUninstallOEMInf 会删掉 INF 却把设备注册表里的上层过滤引用
// 留着（USB\ROOT_HUB30\*\Filters），之后服务没了、引用还在 —— 集线器一启动
// 就是代码 19。这是 usbip-win2 卸载必须走这里的原因。
//
// 【Win8+ 才有】DiUninstallDriverW 是 newdev.dll 的 Win8 导出；直接链接会让 exe
// 在 Win7 上加载期就报"无法定位程序输入点 DiUninstallDriverW"。所以改成运行时
// 解析：解析不到（Win7）就返回 false，调用方（UninstallDriver 的 uninstallPkg
// 兜底链）会落到 RemoveOemInfByContent —— 那条路是 SetupUninstallOEMInfW，
// flags=0 时会先解除 USB\ROOT_HUB30 上的过滤引用再删包，且设备本体已由
// RemoveAllUsbipWin2Devices 先删，语义等价。
bool UninstallDriverPackage(const std::wstring& infPath)
{
    BOOL reboot = FALSE;
    using PFN_DiUninstallDriverW = BOOL(WINAPI*)(HWND, LPCWSTR, DWORD, PBOOL);
    BOOL ok = FALSE;
    DWORD err = 0;
    HMODULE h = LoadLibraryW(L"newdev.dll");
    if (!h) {
        err = GetLastError();
    } else {
        const auto p = (PFN_DiUninstallDriverW)GetProcAddress(h, "DiUninstallDriverW");
        if (p) {
            ok  = p(nullptr, infPath.c_str(), 0, &reboot);
            err = ok ? 0 : GetLastError();
        } else {
            err = ERROR_PROC_NOT_FOUND;   /* Win7：newdev.dll 没有这个导出 */
        }
        FreeLibrary(h);
    }
    LogLine("[Drv] DiUninstallDriver(%ls) -> %d（reboot=%d, err=%lu）",
            infPath.c_str(), (int)ok, (int)reboot, (unsigned long)err);
    return ok != FALSE;
}

// 卸载 Driver Store 里已注册的驱动包（按 INF 内容匹配）。
//
// 旧实现叫 RemoveOemInfByHwid，有两个问题（见 VNC-27）：
//   1) 匹配方式不可靠：它取 [Standard.NTamd64] 里 %DeviceDesc% 行的第 2 个字段
//      （那其实是硬件 ID），再拿去和传入的 hwid 比 —— 一旦 INF 的段名/写法
//      不同（VCamBus.inf 用 root\VCamBus、usbip2_ude.inf 用 ROOT\USBIP_WIN2\UDE）就永远
//      匹配不上，表现为"卸载了但驱动包还在"；
//   2) 忽略 SetupUninstallOEMInfW 的返回值：失败也报成功。
// 改成按 INF 内容里的特征串（如驱动文件名 "VCamBus.sys"）匹配，并检查返回值。
bool RemoveOemInfByContent(const std::string& needle)
{
    wchar_t windir[MAX_PATH] = {};
    GetWindowsDirectoryW(windir, MAX_PATH);
    std::wstring pattern = std::wstring(windir) + L"\\inf\\oem*.inf";
    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW(pattern.c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE)
        return false;

    int removed = 0, failed = 0;
    do {
        std::wstring path = std::wstring(windir) + L"\\inf\\" + fd.cFileName;
        if (!InfFileContains(path, needle))
            continue;
        if (SetupUninstallOEMInfW(fd.cFileName, 0, nullptr)) {
            ++removed;
            LogLine("[Drv] 已删除驱动包 %ls（匹配 %s）", fd.cFileName, needle.c_str());
        } else {
            ++failed;
            // 常见失败：仍有设备在用这个包（ERROR_FILE_IN_USE / 需要重启）
            LogLine("[Drv] 删除驱动包 %ls 失败 err=%lu", fd.cFileName, GetLastError());
        }
    } while (FindNextFileW(hFind, &fd));
    FindClose(hFind);

    LogLine("[Drv] RemoveOemInfByContent(%s): 删除 %d 个，失败 %d 个",
            needle.c_str(), removed, failed);
    return removed > 0 && failed == 0;
}

void StartServiceByName(const std::string& name)
{
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm)
        return;
    SC_HANDLE svc = OpenServiceA(scm, name.c_str(), SERVICE_START);
    if (svc) {
        StartServiceA(svc, 0, nullptr);
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
}

// 停止并删除服务。返回是否成功（含"已标记删除、重启后生效"）。
//
// 关键点：ControlService(STOP) 是【异步】的，发完请求立刻 DeleteService 会以
// ERROR_SERVICE_BUSY / ERROR_SERVICE_CANNOT_ACCEPT_CTRL 失败 —— 旧实现就是这么
// 写的，且不检查返回值，于是"删了"其实没删掉，驱动状态一刷新又显示已安装。
bool StopAndDeleteService(const std::string& name, bool* needReboot = nullptr)
{
    if (needReboot)
        *needReboot = false;

    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
    if (!scm) {
        LogLine("[Drv] StopAndDeleteService(%s): OpenSCManager 失败 %lu",
                name.c_str(), GetLastError());
        return false;
    }
    SC_HANDLE svc = OpenServiceA(scm, name.c_str(),
                                 SERVICE_STOP | DELETE | SERVICE_QUERY_STATUS);
    if (!svc) {
        // 服务本来就不存在：视为已删除
        DWORD e = GetLastError();
        LogLine("[Drv] StopAndDeleteService(%s): OpenService 失败 %lu（可能不存在）",
                name.c_str(), e);
        CloseServiceHandle(scm);
        return e == ERROR_SERVICE_DOES_NOT_EXIST;
    }

    // 1) 请求停止
    SERVICE_STATUS ss{};
    if (QueryServiceStatus(svc, &ss) && ss.dwCurrentState != SERVICE_STOPPED) {
        /* STOP 可能因驱动还在处理各 PDO 的 REMOVE 而超时（1052）—— PnP 移除
         * 是异步的，系统繁忙时尤其明显。这时【必须重试】而不是直接往下走
         * DeleteService：那会把服务标记删除但驱动映像仍在（running=1），
         * 之后重装必然失败（1072），只能重启。 */
        for (int attempt = 0; attempt < 3; ++attempt) {
            if (ControlService(svc, SERVICE_CONTROL_STOP, &ss))
                break;
            DWORD e = GetLastError();
            // 本来就没在跑：不算失败
            if (e == ERROR_SERVICE_NOT_ACTIVE)
                break;
            LogLine("[Drv] StopAndDeleteService(%s): ControlService(STOP) 失败 %lu"
                    "（第 %d 次）", name.c_str(), e, attempt + 1);
            if (e != ERROR_SERVICE_REQUEST_TIMEOUT)
                break;
            Sleep(3000);        // 给驱动处理完 REMOVE 的时间
        }
        // 2) 等它真的停下来（异步！）
        for (int i = 0; i < 40; ++i) {          // 最多 10 秒
            SERVICE_STATUS cur{};
            if (!QueryServiceStatus(svc, &cur))
                break;
            if (cur.dwCurrentState == SERVICE_STOPPED)
                break;
            Sleep(250);
        }
    }

    // 3) 删除
    // 仅在驱动【确实已停止(SERVICE_STOPPED)】时才 DeleteService。对已停止的服务删除
    // 是干净、无副作用的。
    //
    // 关键修正：若服务仍在运行（不可停止驱动 + 被应用句柄/子设备引用而卸载不掉），
    // 【绝不】对它调 DeleteService —— 那会把服务标成"待删除"(pending delete)，之后
    // 重装时 AddService/StartService 必然返回 1072，且因驱动一直 RUNNING 而永远清不掉，
    // 只能重启。这与设备管理器行为对齐：设备管理器只做 DIF_REMOVE + 删驱动包，从不
    // 强行 DeleteService，服务键留给 PnP 在驱动真正卸载后清理（或重装时直接复用），
    // 所以无论卸载后等多久都不可能 1072。
    SERVICE_STATUS cur{};
    const bool stillRunning =
        !(QueryServiceStatus(svc, &cur) && cur.dwCurrentState == SERVICE_STOPPED);
    bool ok = true;
    if (stillRunning) {
        LogLine("[Drv] StopAndDeleteService(%s): 服务仍在运行，跳过 DeleteService"
                "（避免打待删除标记导致重装 1072）", name.c_str());
        if (needReboot)
            *needReboot = false;
    } else {
        ok = DeleteService(svc) != 0;
        DWORD e = GetLastError();
        if (!ok) {
            // 有设备仍在使用它时会被标记删除，重启后真正消失 —— 这算"已处理"，
            // 但必须如实告诉调用方"需要重启"，否则用户会以为卸载没生效。
            if (e == ERROR_SERVICE_MARKED_FOR_DELETE) {
                LogLine("[Drv] StopAndDeleteService(%s): 已标记删除（重启后生效）", name.c_str());
                ok = true;
                if (needReboot)
                    *needReboot = true;
            } else {
                LogLine("[Drv] StopAndDeleteService(%s): DeleteService 失败 %lu", name.c_str(), e);
            }
        } else {
            LogLine("[Drv] StopAndDeleteService(%s): 已删除", name.c_str());
        }
    }
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return ok;
}

// 驱动资源目录 = <exe目录>\drivers\<id>\（唯一约定，没有 installer 这一级）。
std::string DriverResDir(const std::string& id)
{
    return ExeDir() + "\\drivers\\" + id + "\\";
}

bool CheckDriverFiles(const std::string& dir,
                      std::initializer_list<const char*> files,
                      std::string* err)
{
    for (auto* f : files) {
        if (!FileExistsW(ToWide(dir + f))) {
            if (err)
                *err = std::string("驱动资源缺失: ") + f + "（位于 " + dir + "）";
            // 旧代码这里只填 err 不打日志，于是"点安装没反应"在后端日志里毫无痕迹。
            // 把缺失文件与查找目录都记下来，部署问题一眼可见。
            LogLine("[Drv] 驱动资源缺失: %s（查找目录 %s）", f, dir.c_str());
            return false;
        }
    }
    return true;
}

} // namespace

// 见上方 CollectGhostNodes / IsGhostDevNode（匿名命名空间内）
int DriverManager::PurgeVcamGhosts(const std::vector<std::wstring>& nameHints)
{
    std::vector<GhostNode> ghosts = CollectGhostNodes();

    // 音频端点（"声音设置"里那串同名麦克风）：内置 "VCam" 覆盖库内默认设备名，
    // 再并入调用方给的设备名。认领规则见 CollectGhostEndpoints 的说明。
    std::vector<std::wstring> hints;
    hints.push_back(L"VCam");
    for (const std::wstring& h : nameHints)
        if (!h.empty())
            hints.push_back(h);
    std::vector<GhostNode> eps = CollectGhostEndpoints(hints);
    ghosts.insert(ghosts.end(), eps.begin(), eps.end());

    if (ghosts.empty())
        return 0;

    // 子 -> 父：order 小的先删；同层按实例 ID 排序保证顺序稳定
    std::sort(ghosts.begin(), ghosts.end(), [](const GhostNode& a, const GhostNode& b) {
        if (a.order != b.order) return a.order < b.order;
        return a.id < b.id;
    });

    int ok = 0, fail = 0;
    for (const GhostNode& g : ghosts) {
        HDEVINFO devs = SetupDiCreateDeviceInfoList(nullptr, nullptr);
        if (devs == INVALID_HANDLE_VALUE) { ++fail; continue; }
        SP_DEVINFO_DATA did{};
        did.cbSize = sizeof(did);
        BOOL removed = FALSE;
        DWORD err = 0;
        if (SetupDiOpenDeviceInfoW(devs, g.id.c_str(), nullptr, 0, &did)) {
            // DIF_REMOVE：等价于 devcon remove，会删掉设备节点（含幽灵节点）
            removed = SetupDiCallClassInstaller(DIF_REMOVE, devs, &did);
            if (!removed) {
                err = GetLastError();
                if (err == ERROR_DI_DO_DEFAULT) {   // 无类安装器：走默认处理
                    removed = SetupDiRemoveDevice(devs, &did);
                    err = GetLastError();
                }
            }
        } else {
            err = GetLastError();
        }
        SetupDiDestroyDeviceInfoList(devs);

        if (removed) {
            ++ok;
            //LogLine("[Drv] 已清理幽灵摄像头节点: %ls (status=0x%lX problem=%lu)",
            //        g.id.c_str(), (unsigned long)g.status, (unsigned long)g.problem);
        } else {
            ++fail;
            //LogLine("[Drv] 清理幽灵摄像头节点失败: %ls err=%lu",
            //        g.id.c_str(), (unsigned long)err);
        }
    }
    if (ok > 0 || fail > 0)
        LogLine("[Drv] PurgeVcamGhosts: 删除 %d 个，失败 %d 个", ok, fail);
    return ok;
}

// 见 DriverManager.h 的说明：端点收尾比 USB 节点晚，必须等，不能一删到 0 就走。
int DriverManager::PurgeVcamGhostsWithRetry(const std::vector<std::wstring>& nameHints)
{
    int total = 0;
    for (int i = 0; i < 8; ++i) {
        Sleep(500);
        const int n = PurgeVcamGhosts(nameHints);
        total += n;
        if (n > 0)
            continue;
        // 至少等满 4 轮（约 2 秒）：端点通常在这之后才变成幽灵
        if (i >= 3)
            break;
    }
    return total;
}

bool DriverManager::InstallDriver(const std::string& id, std::string* err)
{
    LogLine("[Drv] InstallDriver(%s)", id.c_str());
    std::string dir = DriverResDir(id);
    LogLine("[Drv] 驱动资源目录: %s", dir.c_str());

    if (id == "usbip-win2") {
        // usbip-win2（vadimgrn/usbip-win2，与 cezanne/usbip-win 不是一回事）：
        //   usbip2_ude.inf    —— UDE 模拟主机控制器；硬件 ID ROOT\USBIP_WIN2\UDE，服务 usbip2_ude
        //                        （Class=USB，驱动包隔离：DefaultDestDir=13）
        //   usbip2_filter.inf —— Extension INF：USBHUB3 上层过滤驱动，服务 usbip2_filter
        // 设备创建与 vcambus 同一套（类名 "USB" + DICD_GENERATE_ID，厂商装出来也是
        // ROOT\USB\000X），硬件 ID 单独设成 ROOT\USBIP_WIN2\UDE。
        const int   kTotal = 4;
        const char* kId    = "usbip-win2";

        if (!CheckDriverFiles(dir, {"usbip2_ude.inf", "usbip2_ude.cat", "usbip2_ude.sys",
                                    "usbip2_filter.inf", "usbip2_filter.cat", "usbip2_filter.sys"},
                              err))
            return false;
        const std::wstring udeInf    = ToWide(dir + "usbip2_ude.inf");
        const std::wstring filterInf = ToWide(dir + "usbip2_filter.inf");

        // [1] 注册【并安装】两个驱动包。
        //     过滤驱动是 Extension INF（挂 USB\ROOT_HUB30），必须用 DiInstallDriver
        //     （= pnputil /add-driver .../install）真正装到集线器上：只把它注册进
        //     DriverStore 是不够的 —— 扩展不落地就不会执行 AddService，
        //     usbip2_filter 服务不存在，而集线器又带着上层过滤引用 → 代码 19。
        Progress(kId, 1, kTotal, "注册并安装驱动包（UDE + USBHUB3 过滤）");
        std::string e1;
        if (!InstallDriverPackage(udeInf) && !CopyOemInf(udeInf, &e1)) {
            if (err) *err = e1;
            Progress(kId, kTotal, kTotal, "失败：无法注册 UDE 驱动包");
            return false;
        }
        if (!InstallDriverPackage(filterInf) && !CopyOemInf(filterInf, &e1)) {
            if (err) *err = e1;
            Progress(kId, kTotal, kTotal, "失败：无法安装 USBHUB3 过滤驱动");
            return false;
        }

        // [2] 先移除旧 UDE 设备：驱动更新不会在已存在的旧实例上生效
        Progress(kId, 2, kTotal, "清理旧设备节点");
        RemoveAllUsbipWin2Devices();

        // [3] 创建 root 设备并装载 UDE 驱动
        Progress(kId, 3, kTotal, "安装 UDE 模拟主机控制器");
        std::string e3;
        if (!InstallRootDevice("USB", true, GUID_DEVCLASS_USB,
                               "ROOT\\USBIP_WIN2\\UDE", udeInf, &e3)) {
            if (err) *err = e3;
            Progress(kId, kTotal, kTotal, "失败：无法安装 UDE 设备");
            return false;
        }
        StartServiceByName("usbip2_ude");

        // [4] 重新枚举：让 Extension INF 在 USB\ROOT_HUB30 上生效。
        //     USBip 官方说明里"安装期间所有 USB 3.0 Hub 会重启"就是这一步。
        Progress(kId, 4, kTotal, "扫描硬件改动（应用 USBHUB3 过滤驱动）");
        ReenumerateDevices();

        LogLine("[Drv] usbip-win2 install OK（纯 API：UDE + filter）");
        return true;
    }

    if (id == "vcambus") {
        // 纯 API 安装：不再调用 pnputil.exe / devcon.exe
        // （外部 EXE 依赖资源包里必须有它、还要处理它的退出码与输出编码，
        //   而且 devcon 的退出码根本说明不了驱动是否真的装上 —— 见 VNC-14）
        if (!CheckDriverFiles(dir, {"VCamBus.inf", "vcambus.cat", "VCamBus.sys"}, err))
            return false;
        const std::wstring inf = ToWide(dir + "VCamBus.inf");

        const int kTotal = 5;
        const char* kId = "vcambus";

        // [1] 把驱动包注册进 Driver Store（等价 pnputil /add-driver）
        Progress(kId, 1, kTotal, "注册驱动包到 DriverStore");
        std::string e1;
        if (!CopyOemInf(inf, &e1)) {
            if (err) *err = e1;
            Progress(kId, kTotal, kTotal, "失败：无法注册驱动包");
            return false;
        }

        // [2] 先移除旧节点再装：总线设备已存在时 InstallRootDevice 会走
        //     "already exists -> 直接返回成功"，那样驱动包更新不会生效。
        //     按【硬件 ID】找到并卸载根总线设备（含历史 devcon 残留的 ROOT\USB\xxxx），
        //     否则新旧两个根设备会各自枚举一套控制器/集线器，出现重复摄像头。
        Progress(kId, 2, kTotal, "清理旧设备节点");
        RemoveAllVcamDevices();

        // [3] 创建 root 枚举设备并用 inf 装驱动（等价 devcon install）
        Progress(kId, 3, kTotal, "安装总线设备");
        std::string e3;
        // "USB" = VCamBus.inf 的 Class。devcon 就是用它 + DICD_GENERATE_ID 建出
        // 实例 ROOT\USB\0000 的；旧代码传 "root\VCamBus"（非完整实例 ID）会直接失败。
        if (!InstallRootDevice("USB", true, GUID_DEVCLASS_USB, "root\\VCamBus", inf, &e3)) {
            if (err) *err = e3;
            Progress(kId, kTotal, kTotal, "失败：无法安装总线设备");
            return false;
        }

        // [4] 重新枚举：控制器与集线器是总线自己枚举的子设备
        Progress(kId, 4, kTotal, "扫描硬件改动");
        ReenumerateDevices();

        // [5] 等枚举真正完成 —— 原来是"睡 3 秒 + 睡 10 秒"两拍固定等待，
        //     慢机器没等够、快机器白白等 13 秒。改成轮询真实条件：
        //     服务已运行 且 集线器设备已出现。
        Progress(kId, 5, kTotal, "等待控制器与集线器枚举完成");
        bool ready = false;
        for (int i = 0; i < 30 && !ready; ++i) {     // 最多 15 秒
            bool running = false;
            // 服务名与 Detect() 保持一致；集线器出现 = 总线枚举已到底。
            // 同样要带 VID_BB10：DeviceExistsByHwid 是子串匹配，只写 "ROOT_VHUB20"
            // 会被 vusbbus 的集线器（USB\ROOT_VHUB20&VID1086&PID1002）满足，
            // 使这里的等待条件提前成立。
            ready = ServiceExists("vcambus", &running) && running &&
                    (DeviceExistsByHwid("ROOT_VHUB20&VID_BB10") ||
                     DeviceExistsByHwid("ROOT_VHUB30&VID_BB10"));
            if (!ready)
                Sleep(500);
        }
        if (!ready) {
            LogLine("[Drv] vcambus install: 15 秒内未等到总线枚举完成");
            if (err)
                *err = "总线设备已安装，但控制器/集线器在 15 秒内未枚举完成"
                       "（可点“重新检测”确认；若仍不行请重启后重试）";
            Progress(kId, kTotal, kTotal, "完成（枚举未完成）");
            // 设备已装上，只是枚举慢：不算彻底失败，仍返回成功交给上层按状态判定
            return true;
        }

        Progress(kId, kTotal, kTotal, "完成");
        LogLine("[Drv] vcambus install OK（纯 API）");
        return true;
    }

    if (err)
        *err = "未知驱动: " + id;
    return false;
}

bool DriverManager::UninstallDriver(const std::string& id, std::string* err)
{
    LogLine("[Drv] UninstallDriver(%s)", id.c_str());

    if (id == "usbip-win2") {
        // 对应官方卸载步骤（bin\Readme.md "Uninstallation of USB/IP"），全部用 API 实现：
        //   devnode.exe remove ROOT\USBIP_WIN2\UDE root
        //     （Win11 21H2+ 等价：pnputil /remove-device /deviceid ROOT\USBIP_WIN2\UDE /subtree）
        //   findstr "usbip2_filter usbip2_ude" oem*.inf → pnputil /delete-driver oemXX.inf /uninstall
        //
        // 顺序：先删设备（含子树），再删两个驱动包，最后兜底删服务。
        // 【不做】ReenumerateDevices：与 vcambus 同理，重新扫描可能把刚删掉的 root 设备
        // 再枚举回来。过滤驱动由 SetupUninstallOEMInf 的默认语义（flags=0）从
        // USB\ROOT_HUB30 上解除绑定。
        const int removed = RemoveAllUsbipWin2Devices();

        // 用 DiUninstallDriver（= pnputil /delete-driver <oemInf> /uninstall）删包：
        // 它会【先把驱动从使用它的设备上卸掉】再删 DriverStore 里的包。
        // 这是关键一步：usbip2_filter 是挂在 USB\ROOT_HUB30 上的扩展/过滤驱动，
        // 只调 SetupUninstallOEMInf 会删包却把 USB\ROOT_HUB30\*\Filters 里的上层
        // 过滤引用留着 —— 服务没了、引用还在，集线器一启动就是代码 19。
        auto uninstallPkg = [](const char* needle) -> bool {
            // 两种 INF 路径都试（已发布目录 / 驱动库），不同 Windows 版本
            // 对 DiUninstallDriver 接受哪一种并不一致。
            const std::string name(needle);
            std::wstring oemInf, storeInf;
            const bool haveOem = FindOemInfPathByContent(needle, &oemInf);
            const bool haveStore = FindDriverStoreInf(ToWide(name + ".inf_amd64_*"),
                                                      ToWide(name + ".inf"), &storeInf);
            if (!haveOem && !haveStore)
                return true;                        // 包本来就不在 → 视为已卸载
            if (haveStore && UninstallDriverPackage(storeInf))
                return true;
            if (haveOem && UninstallDriverPackage(oemInf))
                return true;
            return RemoveOemInfByContent(needle);   // 兜底：仅按内容删包
        };
        const bool pkgFilter = uninstallPkg("usbip2_filter");
        const bool pkgUde    = uninstallPkg("usbip2_ude");

        // 服务兜底：只有扩展确实从集线器上摘干净后才删 usbip2_filter，
        // 否则"删了服务、留着过滤引用"会立刻制造代码 19。
        const bool svcFilter = pkgFilter ? StopAndDeleteService("usbip2_filter") : false;
        const bool svcUde    = pkgUde    ? StopAndDeleteService("usbip2_ude")    : false;

        bool devicesGone = false;
        for (int i = 0; i < 8 && !devicesGone; ++i) {
            devicesGone = !DeviceExistsByHwid("ROOT\\USBIP_WIN2");
            if (!devicesGone)
                Sleep(500);
        }
        const bool ok = devicesGone;
        if (err) {
            if (!devicesGone)
                *err = "usbip-win2 设备节点仍有残留（已移除 " + std::to_string(removed) +
                       " 个），请重启后重试";
            else if (!pkgFilter)
                *err = "过滤驱动 usbip2_filter 未能从 USB 根集线器上卸干净 —— "
                       "此时删服务会让集线器报「代码 19」，已保留服务；请重启后重试卸载";
            else if (!pkgUde)
                *err = "UDE 驱动包删除失败（可能仍被设备占用），重启后可再试一次";
        }
        LogLine("[Drv] usbip-win2 uninstall: 移除设备 %d 个, UDE 包=%d, 过滤包=%d, "
                "服务=%d/%d, 残留=%d -> %s",
                removed, (int)pkgUde, (int)pkgFilter, (int)svcUde, (int)svcFilter,
                (int)!devicesGone, ok ? "OK" : "FAIL");
        return ok;
    }

    if (id == "vcambus") {
        // 纯 API 卸载。顺序很关键：
        //   ⓪ 先清掉残留的摄像头节点：它们挂在总线上会占住设备栈，
        //      总线设备因此删不掉（"卸载了刷新又还在"的常见原因之一）；
        //   ① 按硬件 ID 找到根总线设备，用 DiUninstallDevice 卸载它 —— 会【连带
        //      移除】控制器与集线器（参考 usbip-win 的 uninstall_device）；
        //   ② 设备删干净后再停服务 —— 没有设备引用驱动，服务才停得下来
        //      （反过来先停服务时实测 ControlService 会超时失败 1052）；
        //   ③ 最后删 Driver Store 里的驱动包。
        //
        // 【绝不能在末尾调用 ReenumerateDevices】
        // 实测：只要总线驱动还在运行，重新枚举会立刻把刚删掉的控制器/集线器
        // 重新创建出来 —— 这就是"卸载完一刷新又显示已安装"的直接原因。
        const int ghosts = PurgeVcamGhosts();
        if (ghosts > 0)
            LogLine("[Drv] 卸载前清理了 %d 个残留摄像头节点", ghosts);

        // 按【硬件 ID】找到并卸载根总线设备（DiUninstallDevice 会连同控制器/
        // 集线器一起移除）。不能再用实例 ID 前缀猜：历史遗留的根设备实例 ID 是
        // ROOT\USB\0000，前缀 ROOT\VCAMBUS 永远匹配不到 —— 根设备删不掉，总线驱动
        // 就会一直把子节点重新枚举回来，这正是"卸载完一刷新又显示已安装"的根因。
        const int removed = RemoveAllVcamDevices();

        /* 等设备节点真正消失，【然后才】停止服务 —— 顺序不能反。
         *
         * PnP 移除是异步的：RemoveAllVcamDevices 返回时，驱动往往还在处理各
         * PDO 的 REMOVE（冲刷挂起 URB、等等时工作线程退出）。这时候发 STOP，
         * SCM 会一直等驱动卸载完 → 1052 超时 → 服务被标记删除但驱动映像还在
         * （running=1）→ 接下来重装必然 1072。
         *
         * 慢速操作时上一轮早就处理完了，所以看不出问题；快速反复挂载/卸载
         * 时上一轮的 REMOVE 还没走完就 STOP，必然命中。 */
        {
            /* 最多 18 秒：系统繁忙时 PnP 移除可能远超 6 秒。等待不够就发 STOP，
             * SCM 会一直等驱动卸载完成 → 1052。 */
            for (int i = 0; i < 60; ++i) {
                if (!DeviceExistsByHwid("VCamBus"))
                    break;
                Sleep(300);
            }
        }

        bool needReboot = false;
        const bool svc = StopAndDeleteService("VCamBus", &needReboot);

        // 从 Driver Store 里删掉驱动包（按 INF 内容匹配 VCamBus.sys）
        const bool pkg = RemoveOemInfByContent("VCamBus.sys");

        // 等设备节点真正消失（移除是异步的），最多 4 秒。
        // 这里【不能】主动重新枚举：总线驱动还在跑时会立刻把节点重建出来。
        bool devicesGone = false;
        for (int i = 0; i < 8 && !devicesGone; ++i) {
            devicesGone = !DeviceExistsByHwid("VCamBus");
            if (!devicesGone)
                Sleep(500);
        }

        // 判定：设备节点清干净了就算成功。服务若只是"标记删除"，重启才真正
        // 消失 —— 这属于 Windows 的既有行为，不能算卸载失败，但要明确告知。
        const bool ok = devicesGone;

        if (err) {
            if (!devicesGone)
                *err = "设备节点仍有残留（已移除 " + std::to_string(removed)
                     + " 个）—— 请先在摄像头列表里卸载所有摄像头，再重试；仍不行请重启后卸载";
            else if (needReboot)
                *err = "设备已卸载，但驱动服务被系统标记为删除，需【重启】后才会从列表消失";
            else if (!pkg)
                *err = "设备已卸载，但 Driver Store 里的驱动包删除失败"
                       "（通常是有设备仍在用它，重启后可再试一次）";
        }
        LogLine("[Drv] vcambus uninstall: 幽灵清理=%d 移除设备 %d 个 服务删除=%d(需重启=%d) "
                "包删除=%d 设备残留=%d -> %s",
                ghosts, removed, (int)svc, (int)needReboot, (int)pkg,
                (int)!devicesGone, ok ? "OK" : "FAIL");
        return ok;
    }

    if (err)
        *err = "未知驱动: " + id;
    return false;
}

} // namespace vcam
