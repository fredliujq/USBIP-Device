/* FgRunning.h —— 运行期插件链（仿旧 CRuningPlugin）
 * 视频：源 GetData → 效果链(按 Level 升序) MakeEffect 就地处理
 * 音频：源 GetData → 效果链 MakeEffect
 * 每条链一把锁；由渲染插件的线程驱动（UVC=fps 节拍，UAC=1ms 窗口）。
 */
#pragma once
#include "vcam_fg.h"
#include <mutex>
#include <vector>

class CRunningPlugin
{
public:
    /* 装配（pOld 返回被替换的旧实例，宿主负责释放） */
    int SetVideoSource(IVideoSourcePlugin *pNew, IVideoSourcePlugin **pOld);
    int SetAudioSource(IAudioSourcePlugin *pNew, IAudioSourcePlugin **pOld);
    int AddVideoEffect(IVideoEffectPlugin *pNew);       /* 按 GetLevel() 升序插入 */
    int DelVideoEffect(IVideoEffectPlugin *pNew);
    int AddAudioEffect(IAudioEffectPlugin *pNew);
    int DelAudioEffect(IAudioEffectPlugin *pNew);
    void ClearAll();                                    /* 清空（不释放实例） */

    /* 数据驱动：渲染线程每帧/每窗口调一次 */
    int LoadVideoData(BYTE *pBuffer, int &iBufferLen, FgVideoHeader &header);
    int LoadAudioData(BYTE *pBuffer, int &iBufferLen, const FgAudioHeader &header);

private:
    std::mutex                 m_csVideo;
    std::mutex                 m_csAudio;
    IVideoSourcePlugin        *m_pVideoSource = nullptr;
    IAudioSourcePlugin        *m_pAudioSource = nullptr;
    std::vector<IVideoEffectPlugin*> m_VideoEffects;
    std::vector<IAudioEffectPlugin*> m_AudioEffects;
};