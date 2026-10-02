/* FgPluginManager.h —— 插件管理器（仿 V:\Source\PluginManagerLib）
 * 扫描 bin\filters\*.dll → LoadLibrary → 取 FgCreateInstance / FgGetPluginBaseInfo
 * 两个导出 → 缓存 CFgPluginInfo → 实例惰性创建（FindPlugin 时 bMake=TRUE 才建）。
 */
#pragma once
#include "vcam_fg.h"
#include <string>
#include <vector>

static const int FG_PLUGIN_MAX_CONFIG_BYTES = 65536;   /* 单插件 JSON 属性上限 */

class CPluginManager
{
public:
    static int  LoadPlugins(const wchar_t *strDir);
    static IFgPluginBase *FindPlugin(const GUID &pluginID, BOOL bMake = FALSE);
    static void ReleasePluginInstance(const GUID &pluginID);
    static int  GetPluginCount();
    static BOOL GetPluginInfo(int iIndex, CFgPluginInfo &info);
    static void FreeAll();

    /* JSON 属性持久化：实例化后自动加载 PluginConfig\<名>.json，
     * SaveAllConfigs 把所有已实例化插件的属性写回 JSON 文件。 */
    static void LoadPluginConfig(const GUID &pluginID);
    static void SaveAllConfigs();

private:
    struct PluginItem
    {
        CFgPluginInfo  info;
        IFgPluginBase *pInstance = nullptr;
        HMODULE        hModule   = nullptr;
    };
    static std::vector<PluginItem> m_AllPlugin;
    static bool                    m_bLoaded;
    static int  FindIndex(const GUID &id);
    static std::wstring ConfigDir();                     /* exe目录\PluginConfig */
    static void LoadConfig(PluginItem &item);
    static void SaveConfig(PluginItem &item);
};
