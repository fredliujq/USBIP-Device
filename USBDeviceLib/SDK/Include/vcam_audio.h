/* vcam_audio.h —— 虚拟麦克风库（UAC1 / USB Audio Class 1.0）对外接口
 *
 * 形态与摄像头库完全同构：
 *   - 静态库 audio_static-D.lib / audio_static-R.lib
 *   - 动态库 audio-D.dll     / audio-R.dll（AudioDll 用 /WHOLEARCHIVE 打包）
 *
 * 设备形态：在 VCamBus 虚拟 USB 总线上挂一个【UAC1 麦克风】，由 Windows 自带的
 * usbaudio.sys 认领（Win7/10/11 都内置 UAC1，不需要我们的驱动做音频语义）：
 *     AudioControl(AC)  : InputTerminal(麦克风) -> FeatureUnit(静音/音量) -> OutputTerminal(USB流)
 *     AudioStreaming(AS): alt0(0 带宽) / alt1(1 个等时 IN 端点，48kHz/16bit/2ch = 192 B/ms)
 *
 * 数据：与其他 USB 音频设备一样走【等时 IN】，不是中断端点。默认 PUSH 模式
 * （库内按 1ms 节拍推 PCM），也支持 PULL（由主机 URB 驱动，见 IsoMode）。
 *
 * 返回值：NTSTATUS，0 成功；0xC0000035 = 端口被占用（与 vcam_camera.h 一致）。
 *
 * 音源：第一版只做库内合成音（正弦 / 静音），用来打通"Windows 认到麦克风 +
 * 能收到数据"这条链路；文件/系统回环等真实音源在链路验证通过后再加。
 */
#ifndef VCAM_AUDIO_H
#define VCAM_AUDIO_H

#include <windows.h>
#include "vcam_export.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 设备状态（StateCallback 的 state 参数） */
#define VCAM_MIC_STATE_CLOSED   0
#define VCAM_MIC_STATE_OPENED   1

/* 等时数据模式：与 VCAM_ISO_MODE_* 一致 */
#define VCAM_MIC_ISO_PUSH       0   /* 库内按 1ms 节拍推（默认） */
#define VCAM_MIC_ISO_PULL       1   /* 由主机 URB 驱动取数据 */

typedef void (CALLBACK *VCAM_MIC_STATE_CB)(ULONG port, int state, void *ctx);

typedef struct _VCAM_MIC_DESC {
    ULONG          Port;         /* 0 = 驱动自动分配端口 */
    ULONG          Usb3;         /* 0 = Hub20(USB2.0 HS，默认)，1 = Hub30(USB3.0 SS) */
    ULONG          SampleRate;   /* 48000（默认）；44100 / 16000 等 */
    ULONG          Channels;     /* 2（默认）/ 1 */
    ULONG          Bits;         /* 16（默认） */
    int            IsoMode;      /* VCAM_MIC_ISO_PUSH / VCAM_MIC_ISO_PULL */
    int            ToneHz;       /* >0 = 正弦音（如 440）；0 = 输出静音 */
    int            TonePercent;  /* 音量百分比 0..100（默认 30） */
    const WCHAR   *Name;         /* 设备名（iProduct）；NULL = 默认名 */
    VCAM_MIC_STATE_CB StateCallback;  /* 开/关流通知，仅日志用，可 NULL */
    void          *CbCtx;
    /* ---- 设备 GUID（协议 ≥ 2026-10-01；与 vcam_camera.h 同义）----
     * 每台麦克风【固定】一个 GUID，驱动拿它当实例 ID —— 重插 / 改配置都认作同一台
     * 设备。HasDeviceGuid = 0（或 GUID 全零）= 未提供，退回随机的旧实例 ID。
     * 【必须放在结构体最后】（内部整块 memcpy 会一并带上）。 */
    int            HasDeviceGuid;
    GUID           DeviceGuid;
} VCAM_MIC_DESC;

/* 挂载一个虚拟麦克风；outPort 可为 NULL。 */
VCAM_AUDIO_API LONG  VCamMicAdd(const VCAM_MIC_DESC *desc, ULONG *outPort);
/* 拔下（port=0 表示本进程挂载的所有麦克风）。 */
VCAM_AUDIO_API LONG  VCamMicRemove(ULONG port);
/* 主机是否正在取流（SET_INTERFACE alt>=1）。 */
VCAM_AUDIO_API LONG  VCamMicIsStreaming(ULONG port);
/* 改音源：hz<=0 输出静音；percent 0..100。 */
VCAM_AUDIO_API LONG  VCamMicSetTone(ULONG port, int hz, int percent);
/* 音源改成音频文件（wav/mp3/aac/flac…，UTF-16 路径）：
 *   - 解码并按本设备的采样率/声道重采样成 S16 交错 PCM，读完自动从头循环；
 *   - path 为 NULL 或空串 = 改回库内合成音（VCamMicSetTone 的那一路）。
 * 可在运行期调用（与摄像头换播放列表同语义）。文件打不开时保持原音源。 */
VCAM_AUDIO_API LONG  VCamMicSetFile(ULONG port, const wchar_t *path);

/* 改麦克风音量：percent 0..100，100 = 原始音量（默认）。对当前音源（外部 PCM /
 * 文件 / 库内合成音）统一在库内施加增益，运行期调用立即生效 —— 不用卸载重挂。
 * UAC FeatureUnit 里的 Volume 控件只存值不作用于数据流（usbaudio.sys 也不给
 * 等时 IN 流加增益），真正的音量控制走这里。 */
VCAM_AUDIO_API LONG  VCamMicSetVolume(ULONG port, int percent);

/* ---- 外部 PCM 提供者（2026-10-01）----
 * 设了它以后，推流线程每 1ms 不再用库内合成音 / 文件音源，而是调用 fn 取一包 PCM
 * （S16 交错，bytes 字节；返回实际写入字节数）。
 * 用途：音源由【宿主自己的媒体源统一解码】、与视频共用同一时间轴，保证音视频同步
 * （复合库就走这条：PCM 由 composite_get_audio 提供）。fn == NULL，或 fn 返回 0
 * → 回落库内音源（合成音 / VCamMicSetFile）。ctx 原样回传给 fn。 */
typedef int (CALLBACK *VCAM_MIC_PCM_FN)(void *ctx, unsigned char *dst, int bytes);
VCAM_AUDIO_API LONG  VCamMicSetPcmProvider(ULONG port, VCAM_MIC_PCM_FN fn, void *ctx);
/* 当前配置下"每毫秒多少字节"（= 每个等时包的负载），调用方可据此对齐节拍。 */
VCAM_AUDIO_API ULONG VCamMicBytesPerMs(ULONG port);

/* 日志：与 Camera 库共用 vcam_log（VCamLogLine / VCamLogSetSink，见 vcam_log.h）。
 * 宿主不设置 sink 时库内日志走 OutputDebugString。 */

#ifdef __cplusplus
}
#endif
#endif /* VCAM_AUDIO_H */
