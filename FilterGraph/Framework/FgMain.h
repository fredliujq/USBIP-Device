/* FgMain.h —— 宿主顶层实现（仿旧 MainFunction 的 CFunction : IMainInterface）
 * UI/后端只链接本框架（fg-D.dll），不再直接调用 CameraDll / AudioDll。
 */
#pragma once
#include "vcam_fg.h"
#include "FgRunning.h"
#include <string>

/* ---- 常量 ---- */
static const int FG_MAIN_DEFAULT_W       = 1920;
static const int FG_MAIN_DEFAULT_H       = 1080;
static const int FG_MAIN_DEFAULT_FPS     = 30;
static const int FG_MAIN_DEFAULT_VFORMAT = FgVF_MJPEG;
static const int FG_MAIN_DEFAULT_SAMPLES = 44100;
static const int FG_MAIN_DEFAULT_CH      = 2;
static const int FG_MAIN_DEFAULT_BITS    = 16;
static const int FG_MAIN_DEFAULT_VOLUME  = 100;

class CFgMain : public IFgMain
{
public:
    CFgMain();

    int Initialize() override;
    int GetPluginCount() override;
    int GetPluginInfo(int iIndex, CFgPluginInfo &info) override;
    int SetSource(const GUID &pluginID, const wchar_t *strURL) override;
    int AddEffect(const GUID &pluginID) override;
    int DelEffect(const GUID &pluginID) override;
    int SetVideoDevice(int iWidth, int iHeight, int iFps, int eFormat, const wchar_t *strName) override;
    int SetAudioDevice(int iSamples, int iChannels, int iBits, int iVolume, const wchar_t *strName) override;
    int Start() override;
    int Stop() override;
    int IsVideoHostOpen() override;
    int StopSource() override;

private:
    size_t FindIndexOf(const GUID &pluginID);
    static int CALLBACK VideoCallback(BYTE *pBuffer, int *piBufferLen,
                                      FgVideoHeader *pHeader, void *pParam);
    static int CALLBACK AudioCallback(BYTE *pBuffer, int iBytes, void *pParam);

    CRunningPlugin      m_Run;
    IPlayFileInterface *m_pPlayFile;
    IFgControl         *m_ctrl;
    IVideoRenderPlugin *m_pVR;
    IAudioRenderPlugin *m_pAR;

    int  m_iW, m_iH, m_iFps, m_eVFormat;
    int  m_iSamples, m_iChannels, m_iBits, m_iVolume;
    std::wstring m_strVName, m_strAName;
};
