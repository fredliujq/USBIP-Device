/* vcam_fg.h —— FilterGraph 媒体插件框架契约
 * C++ 接口在 extern "C" 外（有虚析构）；仅 C 导出函数在 extern "C" 内。
 */
#ifndef VCAM_FG_H
#define VCAM_FG_H
#include <windows.h>

#if defined(VCAM_FG_BUILD)
#  define VCAM_FG_API __declspec(dllexport)
#else
#  define VCAM_FG_API
#endif

enum EFgMainType { Fg_None=0, Fg_VS=0x01, Fg_VE=0x02, Fg_AS=0x04, Fg_AE=0x08, Fg_VR=0x10, Fg_AR=0x20, Fg_Complex=0x40 };
enum EFgLevel { Level_First=0, Level_Second=1, Level_Normal=10, Level_Last=1000 };
enum EFgVideoFormat { FgVF_None=0, FgVF_YUY2=1, FgVF_NV12=2, FgVF_MJPEG=3, FgVF_H264=4, FgVF_H265=5 };
enum EFgCodec { FgCodec_None=0, FgCodec_H264=1, FgCodec_H265=2, FgCodec_MJPEG=3, FgCodec_AAC=4, FgCodec_MP2=5, FgCodec_MP3=6 };

/* 帧标志（FgVideoHeader.iFlags）。
 * 渲染器据此做"开流首帧必须关键帧 + 关键帧重复窗口"（对齐旧架构
 * vcam_source.cpp 的接入窗口策略）—— 没有它，渲染器不知道手上这帧是不是
 * IDR，播放器在任意时刻接入都可能落在 GOP 中间拿到 P 帧而长时间不出图。 */
#define FG_FRAME_FLAG_KEY   0x01    /* 关键帧：H.264 IDR / H.265 IRAP；解码帧恒置 */

struct FgVideoHeader { int iWidth, iHeight, iBitCount, iFps, eFormat, iFlags; };
struct FgAudioHeader { int iSamples, iChannels, iBits; };

class CFgPluginInfo {
public:
    GUID m_PluginID; DWORD m_eMainType;
    TCHAR m_strName[64]; TCHAR m_strICON[MAX_PATH];
};

/* ---- C++ 插件接口 ---- */
struct IFgPluginBase {
    virtual ~IFgPluginBase() {}
    virtual void Destroy() = 0;
    virtual int GetLevel() const { return Level_Normal; }
    /* 属性系统（JSON）：默认空实现，有属性的插件才 override */
    virtual const char* GetPropertySchema() { return "[]"; }
    virtual const char* GetPropertyValues() { return "{}"; }
    virtual int SetPropertyValues(const char *json) { return 1; }
};
struct IVideoSourcePlugin : public IFgPluginBase {
    virtual int SetBitmapInfo(const FgVideoHeader &h) = 0;
    virtual int GetBitmapInfo(FgVideoHeader &h) = 0;
    virtual int GetData(BYTE *pBuffer, int &iBufferLen, FgVideoHeader &h) = 0;
};
struct IVideoEffectPlugin : public IFgPluginBase {
    virtual int SetBitmapInfo(const FgVideoHeader &h) = 0;
    virtual int MakeEffect(BYTE *pBuffer, int &iBufferLen, FgVideoHeader &h) = 0;
};
typedef int (CALLBACK *FG_VIDEO_CALLBACK_FN)(BYTE*, int*, FgVideoHeader*, void*);
typedef int (CALLBACK *FG_AUDIO_CALLBACK_FN)(BYTE*, int, void*);
struct IVideoRenderPlugin : public IFgPluginBase {
    virtual int SetBitmapInfo(const FgVideoHeader &h) = 0;
    virtual void SetFrameCallback(FG_VIDEO_CALLBACK_FN fn, void *pParam) = 0;
    virtual int Start() = 0;
    virtual int Stop() = 0;
    /* 主机是否正在取流（UVC SET_INTERFACE alt>=1）：1=是 0=否 -1=本渲染器不支持。
     * 供宿主程序做成"主机打开摄像头才开始推流、关闭就停"的启停策略。 */
    virtual int IsHostOpen() { return -1; }
};
struct IAudioSourcePlugin : public IFgPluginBase {
    virtual int GetMediaPara(int &iSamples, int &iChannels, int &iBits) = 0;
    virtual int SetMediaPara(int iSamples, int iChannels, int iBits) = 0;
    virtual int GetData(BYTE *pBuffer, int &iBufferLen) = 0;
};
struct IAudioEffectPlugin : public IFgPluginBase {
    virtual int SetMediaPara(const FgAudioHeader &h) = 0;
    virtual int MakeEffect(BYTE *pBuffer, int &iBufferLen, const FgAudioHeader &h) = 0;
};
struct IAudioRenderPlugin : public IFgPluginBase {
    virtual int SetMediaPara(const FgAudioHeader &h) = 0;
    virtual void SetPcmCallback(FG_AUDIO_CALLBACK_FN fn, void *pParam) = 0;
    virtual int Start() = 0;
    virtual int Stop() = 0;
};
struct IFgControl {
    virtual int Run() = 0;
    virtual int Pause() = 0;
    virtual int Stop() = 0;
    virtual int GetDurationMs(int &iMs) = 0;
    virtual int GetCurPosMs(int &iMs) = 0;
    virtual int SetPositionMs(int iMs) = 0;
    virtual int PutVolume(int iPercent) = 0;
};
struct IPlayFileInterface : public IFgPluginBase {
    virtual IVideoSourcePlugin* GetVideoInstance() = 0;
    virtual IAudioSourcePlugin* GetAudioInstance() = 0;
    virtual IFgControl* GetControl() = 0;
    virtual int StartPlay(const wchar_t *strURL) = 0;
    virtual int StopPlay() = 0;
};
struct IFgMain {
    virtual ~IFgMain() {}
    virtual int Initialize() = 0;
    virtual int GetPluginCount() = 0;
    virtual int GetPluginInfo(int iIndex, CFgPluginInfo &info) = 0;
    virtual int SetSource(const GUID &pluginID, const wchar_t *strURL) = 0;
    virtual int AddEffect(const GUID &pluginID) = 0;
    virtual int DelEffect(const GUID &pluginID) = 0;
    virtual int SetVideoDevice(int iWidth, int iHeight, int iFps, int eFormat, const wchar_t *strName) = 0;
    virtual int SetAudioDevice(int iSamples, int iChannels, int iBits, int iVolume, const wchar_t *strName) = 0;
    virtual int Start() = 0;
    virtual int Stop() = 0;
    /* ---- 按"主机是否打开摄像头"启停（仿真实产品：连上才推流、断开就关流关文件）----
     * 摄像头/麦克风设备由 Start() 挂载；源（文件）的开关单独控制，这样设备一直在，
     * 主机下次打开还能被检测到。 */
    virtual int IsVideoHostOpen() { return -1; }   /* 1=主机在取视频 0=没取 -1=未知 */
    virtual int StopSource()      { return 0;  }   /* 只关文件、停解码，渲染器/设备保持挂载 */
};

/* ---- 框架导出 ---- */
extern "C" VCAM_FG_API void* FgCreateMain();
extern "C" VCAM_FG_API void FgShutdown();

#endif /* VCAM_FG_H */