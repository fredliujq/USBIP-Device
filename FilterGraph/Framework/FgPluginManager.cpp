/* FgPluginManager.cpp */
#include "FgPluginManager.h"
#include <cstring>
#include <cstdio>
std::vector<CPluginManager::PluginItem> CPluginManager::m_AllPlugin;
bool CPluginManager::m_bLoaded = false;
typedef IFgPluginBase* (*CREATE_FN)();
typedef int (*GETINFO_FN)(CFgPluginInfo &);
int CPluginManager::FindIndex(const GUID &id) {
    for (int i = 0; i < (int)m_AllPlugin.size(); ++i)
        if (memcmp(&m_AllPlugin[i].info.m_PluginID, &id, sizeof(GUID)) == 0) return i;
    return -1;
}
int CPluginManager::LoadPlugins(const wchar_t *strDir) {
    if (m_bLoaded) return (int)m_AllPlugin.size();
    m_bLoaded = true;
    wchar_t pattern[1024]; swprintf_s(pattern, L"%s\\*.dll", strDir);
    WIN32_FIND_DATAW fd; HANDLE hFind = FindFirstFileW(pattern, &fd);
    if (hFind == INVALID_HANDLE_VALUE) return 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        wchar_t path[1024]; swprintf_s(path, L"%s\\%s", strDir, fd.cFileName);
        HMODULE hMod = LoadLibraryW(path);
        if (!hMod) continue;
        CREATE_FN create = (CREATE_FN)GetProcAddress(hMod, "FgCreateInstance");
        GETINFO_FN info = (GETINFO_FN)GetProcAddress(hMod, "FgGetPluginBaseInfo");
        if (!create || !info) { FreeLibrary(hMod); continue; }
        PluginItem item;
        if (info(item.info) != 1) { FreeLibrary(hMod); continue; }
        item.hModule = hMod;
        m_AllPlugin.push_back(item);
    } while (FindNextFileW(hFind, &fd));
    FindClose(hFind);
    return (int)m_AllPlugin.size();
}
IFgPluginBase *CPluginManager::FindPlugin(const GUID &pluginID, BOOL bMake) {
    int idx = FindIndex(pluginID);
    if (idx < 0) return nullptr;
    PluginItem &item = m_AllPlugin[idx];
    if (bMake && !item.pInstance) {
        CREATE_FN create = (CREATE_FN)GetProcAddress(item.hModule, "FgCreateInstance");
        if (!create) return nullptr;
        item.pInstance = create();
        LoadConfig(item);
    }
    return item.pInstance;
}
void CPluginManager::ReleasePluginInstance(const GUID &pluginID) {
    int idx = FindIndex(pluginID);
    if (idx >= 0 && m_AllPlugin[idx].pInstance) { delete m_AllPlugin[idx].pInstance; m_AllPlugin[idx].pInstance = nullptr; }
}
int CPluginManager::GetPluginCount() { return (int)m_AllPlugin.size(); }
BOOL CPluginManager::GetPluginInfo(int iIndex, CFgPluginInfo &info) {
    if (iIndex < 0 || iIndex >= (int)m_AllPlugin.size()) return 0;
    info = m_AllPlugin[iIndex].info; return 1;
}
void CPluginManager::FreeAll() {
    for (auto &item : m_AllPlugin) {
        if (item.pInstance) { delete item.pInstance; item.pInstance = nullptr; }
        if (item.hModule) { FreeLibrary(item.hModule); item.hModule = nullptr; }
    }
    m_AllPlugin.clear(); m_bLoaded = false;
}
std::wstring CPluginManager::ConfigDir()
{
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring dir = path;
    size_t pos = dir.find_last_of(L'\\');
    dir = dir.substr(0, pos + 1) + L"PluginConfig";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

void CPluginManager::LoadConfig(PluginItem &item)
{
    if (item.pInstance == nullptr) return;
    std::wstring file = ConfigDir() + L"\\" + item.info.m_strName + L".json";
    FILE *f = nullptr;
    if (_wfopen_s(&f, file.c_str(), L"rb") != 0 || f == nullptr) return;
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > FG_PLUGIN_MAX_CONFIG_BYTES) { fclose(f); return; }
    std::string json(sz, 0);
    fread(json.data(), 1, sz, f);
    fclose(f);
    item.pInstance->SetPropertyValues(json.c_str());
}

void CPluginManager::SaveConfig(PluginItem &item)
{
    if (item.pInstance == nullptr) return;
    const char *json = item.pInstance->GetPropertyValues();
    if (json == nullptr || json[0] == 0) return;
    std::wstring file = ConfigDir() + L"\\" + item.info.m_strName + L".json";
    FILE *f = nullptr;
    if (_wfopen_s(&f, file.c_str(), L"wb") != 0 || f == nullptr) return;
    fwrite(json, 1, strlen(json), f);
    fclose(f);
}

void CPluginManager::LoadPluginConfig(const GUID &pluginID)
{
    int idx = FindIndex(pluginID);
    if (idx >= 0) LoadConfig(m_AllPlugin[idx]);
}

void CPluginManager::SaveAllConfigs()
{
    for (auto &item : m_AllPlugin) SaveConfig(item);
}