/* FgRunning.cpp —— 运行链实现（仿旧 RuningPlugin.cpp） */
#include "FgRunning.h"
#include <algorithm>

int CRunningPlugin::SetVideoSource(IVideoSourcePlugin *pNew, IVideoSourcePlugin **pOld)
{
    std::lock_guard<std::mutex> lk(m_csVideo);
    if (pOld) *pOld = m_pVideoSource;
    m_pVideoSource = pNew;
    return 1;
}

int CRunningPlugin::SetAudioSource(IAudioSourcePlugin *pNew, IAudioSourcePlugin **pOld)
{
    std::lock_guard<std::mutex> lk(m_csAudio);
    if (pOld) *pOld = m_pAudioSource;
    m_pAudioSource = pNew;
    return 1;
}

int CRunningPlugin::AddVideoEffect(IVideoEffectPlugin *pNew)
{
    std::lock_guard<std::mutex> lk(m_csVideo);
    /* 按 Level 升序插入（旧 CRuningPlugin::AddPlugin 同语义） */
    int iLevel = (pNew != nullptr) ? pNew->GetLevel() : Level_Normal;
    auto it = m_VideoEffects.begin();
    while (it != m_VideoEffects.end() && (*it)->GetLevel() <= iLevel) ++it;
    m_VideoEffects.insert(it, pNew);
    return 1;
}

int CRunningPlugin::DelVideoEffect(IVideoEffectPlugin *pNew)
{
    std::lock_guard<std::mutex> lk(m_csVideo);
    auto it = std::find(m_VideoEffects.begin(), m_VideoEffects.end(), pNew);
    if (it != m_VideoEffects.end()) { m_VideoEffects.erase(it); return 1; }
    return 0;
}

int CRunningPlugin::AddAudioEffect(IAudioEffectPlugin *pNew)
{
    std::lock_guard<std::mutex> lk(m_csAudio);
    int iLevel = (pNew != nullptr) ? pNew->GetLevel() : Level_Normal;
    auto it = m_AudioEffects.begin();
    while (it != m_AudioEffects.end() && (*it)->GetLevel() <= iLevel) ++it;
    m_AudioEffects.insert(it, pNew);
    return 1;
}

int CRunningPlugin::DelAudioEffect(IAudioEffectPlugin *pNew)
{
    std::lock_guard<std::mutex> lk(m_csAudio);
    auto it = std::find(m_AudioEffects.begin(), m_AudioEffects.end(), pNew);
    if (it != m_AudioEffects.end()) { m_AudioEffects.erase(it); return 1; }
    return 0;
}

void CRunningPlugin::ClearAll()
{
    std::lock_guard<std::mutex> lk1(m_csVideo);
    std::lock_guard<std::mutex> lk2(m_csAudio);
    m_pVideoSource = nullptr;
    m_pAudioSource = nullptr;
    m_VideoEffects.clear();
    m_AudioEffects.clear();
}

int CRunningPlugin::LoadVideoData(BYTE *pBuffer, int &iBufferLen, FgVideoHeader &header)
{
    std::lock_guard<std::mutex> lk(m_csVideo);
    if (m_pVideoSource == nullptr) { iBufferLen = 0; return 0; }
    if (m_pVideoSource->GetData(pBuffer, iBufferLen, header) != 1) {
        iBufferLen = 0;
        return 0;                       /* 源暂无帧：渲染器维持上一画面 */
    }
    for (auto it = m_VideoEffects.begin(); it != m_VideoEffects.end(); ++it)
        (*it)->MakeEffect(pBuffer, iBufferLen, header);
    return 1;
}

int CRunningPlugin::LoadAudioData(BYTE *pBuffer, int &iBufferLen, const FgAudioHeader &header)
{
    std::lock_guard<std::mutex> lk(m_csAudio);
    if (m_pAudioSource == nullptr) { iBufferLen = 0; return 0; }
    if (m_pAudioSource->GetData(pBuffer, iBufferLen) != 1) {
        iBufferLen = 0;
        return 0;
    }
    for (auto it = m_AudioEffects.begin(); it != m_AudioEffects.end(); ++it)
        (*it)->MakeEffect(pBuffer, iBufferLen, header);
    return 1;
}