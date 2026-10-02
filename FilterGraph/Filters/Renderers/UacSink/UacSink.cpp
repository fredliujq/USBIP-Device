/* UacSink.cpp —— UAC 渲染插件实现（声明见 UacSink.h） */
#include "UacSink.h"
#include <tchar.h>
#include <cstring>
#include <cstdlib>

#include "vcam_audio.h"

namespace {

int GetParamInt(const wchar_t *param, const wchar_t *key, int def)
{
    if (param == nullptr) return def;
    std::wstring k = key; k += L"=";
    const wchar_t *p = wcsstr(param, k.c_str());
    if (p == nullptr) return def;
    return (int)wcstol(p + k.size(), nullptr, 10);
}

} // namespace

CUacSink::CUacSink()
{
    m_fn = nullptr; m_pCtx = nullptr;
    m_rate = FG_UAC_DEFAULT_RATE; m_ch = FG_UAC_DEFAULT_CH;
    m_bits = FG_UAC_DEFAULT_BITS; m_volume = FG_UAC_DEFAULT_VOLUME;
    m_cfgPort = 0; m_port = 0;
}

void CUacSink::Destroy() { delete this; }

int CUacSink::SetMediaPara(const FgAudioHeader &h)
{
    m_rate = h.iSamples; m_ch = h.iChannels; m_bits = h.iBits;
    return 1;
}

void CUacSink::SetPcmCallback(FG_AUDIO_CALLBACK_FN fn, void *pParam)
{ m_fn = fn; m_pCtx = pParam; }

int CUacSink::Start()
{
    if (m_port != 0) return 1;
    VCAM_MIC_DESC d;
    memset(&d, 0, sizeof(d));
    d.Port = (ULONG)m_cfgPort;
    d.SampleRate = (ULONG)m_rate;
    d.Channels = (ULONG)m_ch;
    d.Bits = (ULONG)m_bits;
    d.IsoMode = VCAM_MIC_ISO_PUSH;
    d.ToneHz = 0; d.TonePercent = 0;             /* 内容全部来自回调 */
    if (!m_strName.empty()) d.Name = m_strName.c_str();
    LONG r = VCamMicAdd(&d, &m_port);
    if (r != 0) return 0;
    VCamMicSetVolume(m_port, m_volume);
    VCamMicSetPcmProvider(m_port, ProviderFn, this);
    return 1;
}

int CUacSink::Stop()
{
    if (m_port != 0) { VCamMicRemove(m_port); m_port = 0; }
    return 1;
}

/* 传输库 1ms 窗口回调：链回调填多少送多少，不足补静音（等时必须满载） */
int CALLBACK CUacSink::ProviderFn(void *ctx, unsigned char *dst, int bytes)
{
    CUacSink *self = (CUacSink *)ctx;
    int n = 0;
    if (self->m_fn != nullptr) n = self->m_fn(dst, bytes, self->m_pCtx);
    if (n < bytes) memset(dst + n, 0, (size_t)(bytes - n));
    return bytes;
}

/* ---- 插件导出 ---- */
static const GUID UacSinkID =
{ 0x5d19b731, 0x8e62, 0x4c0a, { 0x99, 0xb4, 0x2a, 0xe3, 0x5f, 0x6c, 0x7d, 0x8e } };

extern "C" __declspec(dllexport) IFgPluginBase* FgCreateInstance()
{ return new CUacSink(); }

extern "C" __declspec(dllexport) int FgGetPluginBaseInfo(CFgPluginInfo &info)
{
    memset(&info, 0, sizeof(info));
    info.m_PluginID  = UacSinkID;
    info.m_eMainType = Fg_AR;
    wcscpy_s(info.m_strName, _T("UAC麦克风输出"));
    wcscpy_s(info.m_strICON, _T(""));
    return 1;
}
