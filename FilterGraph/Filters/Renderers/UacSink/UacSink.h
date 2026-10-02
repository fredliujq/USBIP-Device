/* UacSink.h —— UAC 渲染插件（纯传输）
 * 麦克风传输库每个 1ms 窗口经 SetPcmProvider 回调来取 PCM，本插件把回调
 * 转给框架注册的音频链回调。不做解码/重采样/同步 —— 链内已完成。
 */
#pragma once
#include "vcam_fg.h"
#include <string>

/* ---- 常量 ---- */
static const int FG_UAC_DEFAULT_RATE   = 44100;
static const int FG_UAC_DEFAULT_CH     = 2;
static const int FG_UAC_DEFAULT_BITS   = 16;
static const int FG_UAC_DEFAULT_VOLUME = 100;

class CUacSink : public IAudioRenderPlugin
{
public:
    CUacSink();

    void Destroy() override;
    int  SetMediaPara(const FgAudioHeader &h) override;
    void SetPcmCallback(FG_AUDIO_CALLBACK_FN fn, void *pParam) override;
    int  Start() override;
    int  Stop() override;

private:
    static int CALLBACK ProviderFn(void *ctx, unsigned char *dst, int bytes);

    FG_AUDIO_CALLBACK_FN m_fn;
    void *m_pCtx;
    int   m_rate, m_ch, m_bits, m_volume, m_cfgPort;
    ULONG m_port;
    std::wstring m_strName;
};
