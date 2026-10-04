/* FgMain.cpp —— 宿主顶层实现（声明见 FgMain.h） */
#include "FgMain.h"
#include "FgPluginManager.h"
#include <cstring>

namespace {

std::wstring ExeDir()
{
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring dir = path;
    size_t pos = dir.find_last_of(L'\\');
    return (pos == std::wstring::npos) ? L"." : dir.substr(0, pos);
}

/* 摄像头要 MJPEG 时源先出 YUY2（由"MJPEG编码"效果插件转），要 H264 时源直接透传 */
int SourceVideoFormat(int eCameraFormat)
{
    return (eCameraFormat == FgVF_MJPEG) ? FgVF_YUY2 : eCameraFormat;
}

} // namespace

CFgMain::CFgMain()
{
    m_pPlayFile = nullptr; m_ctrl = nullptr;
    m_pVR = nullptr; m_pAR = nullptr;
    m_iW = FG_MAIN_DEFAULT_W; m_iH = FG_MAIN_DEFAULT_H;
    m_iFps = FG_MAIN_DEFAULT_FPS; m_eVFormat = FG_MAIN_DEFAULT_VFORMAT;
    m_iSamples = FG_MAIN_DEFAULT_SAMPLES; m_iChannels = FG_MAIN_DEFAULT_CH;
    m_iBits = FG_MAIN_DEFAULT_BITS; m_iVolume = FG_MAIN_DEFAULT_VOLUME;
}

int CFgMain::Initialize()
{
    static std::wstring dir = ExeDir() + L"\\filters";
    return CPluginManager::LoadPlugins(dir.c_str());
}

int CFgMain::GetPluginCount() { return CPluginManager::GetPluginCount(); }
int CFgMain::GetPluginInfo(int iIndex, CFgPluginInfo &info)
{ return CPluginManager::GetPluginInfo(iIndex, info); }

int CFgMain::SetSource(const GUID &pluginID, const wchar_t *strURL)
{
    IFgPluginBase *p = CPluginManager::FindPlugin(pluginID, TRUE);
    if (p == nullptr) return 0;
    CFgPluginInfo info;
    if (!CPluginManager::GetPluginInfo((int)FindIndexOf(pluginID), info)) return 0;

    if (info.m_eMainType & Fg_Complex) {
        /* 复合角色：视频文件源（视频源+音频源+控制） */
        IPlayFileInterface *pFile = dynamic_cast<IPlayFileInterface *>(p);
        if (pFile == nullptr) return 0;
        IVideoSourcePlugin *pOldV = nullptr, *pV = pFile->GetVideoInstance();
        if (pV == nullptr) return 0;
        FgVideoHeader vh;
        memset(&vh, 0, sizeof(vh));
        vh.iWidth = m_iW; vh.iHeight = m_iH; vh.iFps = m_iFps;
        vh.eFormat = SourceVideoFormat(m_eVFormat);
        pV->SetBitmapInfo(vh);
        m_Run.SetVideoSource(pV, &pOldV);

        if (info.m_eMainType & Fg_AS) {
            IAudioSourcePlugin *pA = pFile->GetAudioInstance();
            if (pA != nullptr) {
                pA->SetMediaPara(m_iSamples, m_iChannels, m_iBits);
                IAudioSourcePlugin *pOldA = nullptr;
                m_Run.SetAudioSource(pA, &pOldA);
            }
        }
        m_pPlayFile = pFile;
        m_ctrl      = pFile->GetControl();
        pFile->StartPlay(strURL != nullptr ? strURL : L"");
        return 1;
    }

    if (info.m_eMainType & Fg_VS) {
        /* 单一角色：直接视频源 */
        IVideoSourcePlugin *pV = dynamic_cast<IVideoSourcePlugin *>(p);
        if (pV != nullptr) {
            FgVideoHeader vh;
            memset(&vh, 0, sizeof(vh));
            vh.iWidth = m_iW; vh.iHeight = m_iH; vh.iFps = m_iFps;
            vh.eFormat = SourceVideoFormat(m_eVFormat);
            pV->SetBitmapInfo(vh);
            IVideoSourcePlugin *pOld = nullptr;
            m_Run.SetVideoSource(pV, &pOld);
            return 1;
        }
    }
    return 0;
}

int CFgMain::AddEffect(const GUID &pluginID)
{
    IFgPluginBase *p = CPluginManager::FindPlugin(pluginID, TRUE);
    if (p == nullptr) return 0;
    CFgPluginInfo info;
    if (!CPluginManager::GetPluginInfo((int)FindIndexOf(pluginID), info)) return 0;
    if (info.m_eMainType & Fg_VE) {
        IVideoEffectPlugin *pE = dynamic_cast<IVideoEffectPlugin *>(p);
        if (pE != nullptr) return m_Run.AddVideoEffect(pE);
    }
    if (info.m_eMainType & Fg_AE) {
        IAudioEffectPlugin *pE = dynamic_cast<IAudioEffectPlugin *>(p);
        if (pE != nullptr) return m_Run.AddAudioEffect(pE);
    }
    return 0;
}

int CFgMain::DelEffect(const GUID &pluginID)
{
    IFgPluginBase *p = CPluginManager::FindPlugin(pluginID, FALSE);
    if (p == nullptr) return 0;
    if (IVideoEffectPlugin *pE = dynamic_cast<IVideoEffectPlugin *>(p))
        m_Run.DelVideoEffect(pE);
    if (IAudioEffectPlugin *pE = dynamic_cast<IAudioEffectPlugin *>(p))
        m_Run.DelAudioEffect(pE);
    return 1;
}

int CFgMain::SetVideoDevice(int iWidth, int iHeight, int iFps,
                            int eFormat, const wchar_t *strName)
{
    m_iW = iWidth; m_iH = iHeight; m_iFps = iFps;
    m_eVFormat = eFormat; m_strVName = (strName != nullptr) ? strName : L"";
    return 1;
}

int CFgMain::SetAudioDevice(int iSamples, int iChannels, int iBits,
                            int iVolume, const wchar_t *strName)
{
    m_iSamples = iSamples; m_iChannels = iChannels; m_iBits = iBits;
    m_iVolume = iVolume; m_strAName = (strName != nullptr) ? strName : L"";
    return 1;
}

int CFgMain::Start()
{
    /* 找第一个视频/音频渲染插件（V1 固定用首个；以后可按 GUID 选择） */
    IVideoRenderPlugin *pVR = nullptr;
    IAudioRenderPlugin *pAR = nullptr;
    for (int i = 0; i < CPluginManager::GetPluginCount(); ++i) {
        CFgPluginInfo info;
        if (!CPluginManager::GetPluginInfo(i, info)) continue;
        if (pVR == nullptr && (info.m_eMainType & Fg_VR)) {
            IFgPluginBase *p = CPluginManager::FindPlugin(info.m_PluginID, TRUE);
            if (p != nullptr) pVR = dynamic_cast<IVideoRenderPlugin *>(p);
        }
        if (pAR == nullptr && (info.m_eMainType & Fg_AR)) {
            IFgPluginBase *p = CPluginManager::FindPlugin(info.m_PluginID, TRUE);
            if (p != nullptr) pAR = dynamic_cast<IAudioRenderPlugin *>(p);
        }
    }

    if (pVR != nullptr) {
        FgVideoHeader vh;
        memset(&vh, 0, sizeof(vh));
        vh.iWidth = m_iW; vh.iHeight = m_iH; vh.iFps = m_iFps;
        vh.eFormat = m_eVFormat; vh.iBitCount = (m_eVFormat == FgVF_YUY2) ? 16 : 0;
        pVR->SetBitmapInfo(vh);
        pVR->SetFrameCallback(VideoCallback, this);
        if (pVR->Start() != 1) OutputDebugStringW(L"[FG] UVC Start failed\n");
    }
    if (pAR != nullptr) {
        FgAudioHeader ah;
        ah.iSamples = m_iSamples; ah.iChannels = m_iChannels; ah.iBits = m_iBits;
        pAR->SetMediaPara(ah);
        pAR->SetPcmCallback(AudioCallback, this);
        if (pAR->Start() != 1) OutputDebugStringW(L"[FG] UAC Start failed\n");
    }
    m_pVR = pVR; m_pAR = pAR;
    return 1;
}

/* 主机是否正在取视频流（摄像头被播放器打开）—— 由视频渲染器回答 */
int CFgMain::IsVideoHostOpen()
{ return (m_pVR != nullptr) ? m_pVR->IsHostOpen() : -1; }

/* 只停【源】：关文件 + 停解码线程，渲染器与摄像头/麦克风设备保持挂载。
 * 这样设备一直在，主机下一次打开还能被 IsVideoHostOpen() 检测到，
 * 宿主程序才能做成"连上才推流、断开就关流关文件"（关麦克风不影响）。 */
int CFgMain::StopSource()
{
    if (m_pPlayFile != nullptr) m_pPlayFile->StopPlay();
    m_Run.ClearAll();                       /* 摘链：渲染器取不到帧，等于关流 */
    return 1;                               /* 实例保留，下次 SetSource 复用 */
}

int CFgMain::Stop()
{
    if (m_pVR != nullptr) { m_pVR->Stop(); m_pVR->SetFrameCallback(nullptr, nullptr); m_pVR = nullptr; }
    if (m_pAR != nullptr) { m_pAR->Stop(); m_pAR->SetPcmCallback(nullptr, nullptr); m_pAR = nullptr; }
    if (m_pPlayFile != nullptr) m_pPlayFile->StopPlay();
    m_Run.ClearAll();
    return 1;
}

/* —— 渲染插件回调（框架在此驱动插件链，仿旧 EVENT_CALLBACK）—— */
int CALLBACK CFgMain::VideoCallback(BYTE *pBuffer, int *piBufferLen,
                                    FgVideoHeader *pHeader, void *pParam)
{
    CFgMain *self = (CFgMain *)pParam;
    if (pHeader == nullptr || piBufferLen == nullptr) return 0;
    int len = *piBufferLen;
    self->m_Run.LoadVideoData(pBuffer, len, *pHeader);
    return len;
}

int CALLBACK CFgMain::AudioCallback(BYTE *pBuffer, int iBytes, void *pParam)
{
    CFgMain *self = (CFgMain *)pParam;
    FgAudioHeader ah;
    ah.iSamples = self->m_iSamples; ah.iChannels = self->m_iChannels; ah.iBits = self->m_iBits;
    int len = iBytes;
    self->m_Run.LoadAudioData(pBuffer, len, ah);
    return len;
}

size_t CFgMain::FindIndexOf(const GUID &pluginID)
{
    for (size_t i = 0; i < (size_t)CPluginManager::GetPluginCount(); ++i) {
        CFgPluginInfo info;
        if (CPluginManager::GetPluginInfo((int)i, info) &&
            memcmp(&info.m_PluginID, &pluginID, sizeof(GUID)) == 0)
            return i;
    }
    return (size_t)-1;
}

/* ---- 框架导出 ---- */
extern "C" VCAM_FG_API void* FgCreateMain()
{
    return (void*)new CFgMain();
}

extern "C" VCAM_FG_API void FgShutdown()
{
    CPluginManager::FreeAll();
}
