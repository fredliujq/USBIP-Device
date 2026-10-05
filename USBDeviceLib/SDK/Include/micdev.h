/* micdev.h —— 虚拟麦克风【设备库】（UAC1 / USB Audio Class 1.0）对外接口
 *
 * 与 audio 库（vcam_audio.h）的关系：这是一份**独立的设备库** —— 源码从 audio 库
 * 拷贝而来，API 前缀改成 VCamMicDev*，两者可并存、互不影响：
 *   · audio  库（audio-D.dll）   —— 现有使用者：复合库后端的麦克风、MicApp
 *   · micdev 库（micdev-D.dll）  —— 新的独立麦克风设备库，后台新增的设备类用它
 * 新库在生产路径上跑稳定之后，原 audio 库再按 Camera 库的方式精简。
 *
 * 形态与其它设备库完全同构：
 *   - 静态库 micdev_static-D.lib / micdev_static-R.lib
 *   - 动态库 micdev-D.dll        / micdev-R.dll（MicDeviceDll 用 /WHOLEARCHIVE 打包）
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
 * 音源（三选一，按优先级）：外部 PCM 提供者 > 音频文件 > 库内合成音（正弦 / 静音）。
 */
#ifndef MICDEV_H
#define MICDEV_H

#include <windows.h>
#include "vcam_export.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 设备状态（StateCallback 的 state 参数） */
#define VCAM_MICDEV_STATE_CLOSED   0
#define VCAM_MICDEV_STATE_OPENED   1

/* 等时数据模式：与 VCAM_ISO_MODE_* 一致 */
#define VCAM_MICDEV_ISO_PUSH       0   /* 库内按 1ms 节拍推（默认） */
#define VCAM_MICDEV_ISO_PULL       1   /* 由主机 URB 驱动取数据 */

typedef void (CALLBACK *VCAM_MICDEV_STATE_CB)(ULONG port, int state, void *ctx);

typedef struct _VCAM_MICDEV_DESC {
    ULONG          Port;         /* 0 = 驱动自动分配端口 */
    ULONG          Usb3;         /* 0 = Hub20(USB2.0 HS，默认)，1 = Hub30(USB3.0 SS) */
    ULONG          SampleRate;   /* 48000（默认）；44100 / 16000 等 */
    ULONG          Channels;     /* 2（默认）/ 1 */
    ULONG          Bits;         /* 16（默认） */
    int            IsoMode;      /* VCAM_MICDEV_ISO_PUSH / VCAM_MICDEV_ISO_PULL */
    int            ToneHz;       /* >0 = 正弦音（如 440）；0 = 输出静音 */
    int            TonePercent;  /* 音量百分比 0..100（默认 30） */
    const WCHAR   *Name;         /* 设备名（iProduct）；NULL = 默认名 */
    VCAM_MICDEV_STATE_CB StateCallback;  /* 开/关流通知，仅日志用，可 NULL */
    void          *CbCtx;
    /* ---- 设备 GUID（协议 ≥ 2026-10-01；与 vcam_camera.h 同义）----
     * 每台麦克风【固定】一个 GUID，驱动拿它当实例 ID —— 重插 / 改配置都认作同一台
     * 设备。HasDeviceGuid = 0（或 GUID 全零）= 未提供，退回随机的旧实例 ID。
     * 【必须放在结构体最后】（内部整块 memcpy 会一并带上）。 */
    int            HasDeviceGuid;
    GUID           DeviceGuid;
    /* ---- 初始音量（可选；【追加在末尾】，不挪动上面任何字段的偏移）----
     * HasVolumePercent == 1 时生效，用 VolumePercent（0..100）。库内会在【设备挂载
     * 之前】就把它写进 UAC FeatureUnit 的 Volume —— 主机在枚举那一刻读到的就是它，
     * 而不是默认的 100%。
     * 【为什么必须在挂载前给】：实测主机只在枚举时 GET_CUR 读一次音量，之后（开关
     * 音量面板、拖滑块）都不再重读。挂载之后才调 VCamMicDevSetVolume 的话，系统
     * 音量面板会一直显示枚举时那个默认的 100%（症状：界面拖到 28%，系统一直是
     * 100%）。
     * HasVolumePercent != 1（含结构体被 memset）= 用默认 100%。
     * 【必须判 == 1，不能判非 0】：按旧头文件编译的调用方，其结构体比本结构小，
     * 尾部是栈上的垃圾值（下面 DeviceGuid 之后同样如此）。 */
    int            HasVolumePercent;
    int            VolumePercent;
} VCAM_MICDEV_DESC;

/* 挂载一个虚拟麦克风；outPort 可为 NULL。 */
VCAM_MICDEV_API LONG  VCamMicDevAdd(const VCAM_MICDEV_DESC *desc, ULONG *outPort);
/* 拔下（port=0 表示本进程挂载的所有麦克风）。 */
VCAM_MICDEV_API LONG  VCamMicDevRemove(ULONG port);
/* 主机是否正在取流（SET_INTERFACE alt>=1）。 */
VCAM_MICDEV_API LONG  VCamMicDevIsStreaming(ULONG port);
/* 改音源：hz<=0 输出静音；percent 0..100。 */
VCAM_MICDEV_API LONG  VCamMicDevSetTone(ULONG port, int hz, int percent);
/* 音源改成音频文件（wav/mp3/aac/flac…，UTF-16 路径）：
 *   - 解码并按本设备的采样率/声道重采样成 S16 交错 PCM，读完自动从头循环；
 *   - path 为 NULL 或空串 = 改回库内合成音（VCamMicDevSetTone 的那一路）。
 * 可在运行期调用（与摄像头换播放列表同语义）。文件打不开时保持原音源。 */
VCAM_MICDEV_API LONG  VCamMicDevSetFile(ULONG port, const wchar_t *path);

/* 探测音频文件的原始参数（只读容器 / 流信息，不建解码器也不解码，很快）：
 * 成功返回 0，并把文件的采样率 / 声道 / 解码位深写进出参（传 NULL 的项忽略）；
 * 打不开或没有音频流返回 0xC0000001。
 * 用途：挑完文件按它回填设备设置 —— 【设备与文件一致就不需要重采样】，音质最保真。
 * 注意：位深是文件解码格式的位深（S16=16 / S32=32 / FLT=32），本设备的 USB 传输位深
 * 固定 16（VCAM_MICDEV_DESC.Bits），一般不要拿它去改设备位深。 */
VCAM_MICDEV_API LONG  VCamMicDevProbeFile(const wchar_t *path, ULONG *rate,
                                          ULONG *channels, ULONG *bits);

/* 改麦克风音量：percent 0..100，100 = 原始音量（默认）。对当前音源（外部 PCM /
 * 文件 / 库内合成音）统一在库内施加增益，运行期调用立即生效 —— 不用卸载重挂。
 * UAC FeatureUnit 里的 Volume 控件只存值不作用于数据流（usbaudio.sys 也不给
 * 等时 IN 流加增益），真正的音量控制走这里。 */
VCAM_MICDEV_API LONG  VCamMicDevSetVolume(ULONG port, int percent);

/* ---- 音量变更通知（宿主用它把"系统音量"同步回界面）----
 * 触发时机：主机 UAC FeatureUnit SET_CUR（Windows 音量滑块 / 静音），以及宿主自己
 * 调用 VCamMicDevSetVolume。percent 与 VCamMicDevSetVolume 同口径（0..100）。
 *
 * 【库内已统一合并，宿主不要再自己节流】：拖动系统音量滑块一次会来上百个 SET_CUR，
 * 本库只按约 150ms 的周期把"最新值"通知一次（拖完最后一个值也一定会补上），回调
 * 频率是每秒几次而不是上百次。宿主拿到值直接转发即可。
 *
 * 【在库的音量线程上回调，不持有库内部锁】：回调里可以调用本库接口，但别长时间
 * 阻塞（会把合并周期拖慢）。不需要时用 cb = NULL 取消。 */
typedef void (CALLBACK *VCAM_MICDEV_VOLUME_CB)(ULONG port, int percent, void *ctx);
VCAM_MICDEV_API LONG  VCamMicDevSetVolumeCallback(ULONG port,
                                                  VCAM_MICDEV_VOLUME_CB cb, void *ctx);
/* 读回当前音量（0..100）；未挂载返回 0xC000000D。
 * 用途：宿主启动 / 重新挂载后对齐界面显示值，不必自己记账。 */
VCAM_MICDEV_API LONG  VCamMicDevGetVolume(ULONG port, int *percent);

/* ---- 外部 PCM 提供者 ----
 * 设了它以后，推流线程每 1ms 不再用库内音源（文件 / 合成音），而是调用 fn 取一包
 * PCM（S16 交错，bytes 字节；返回实际写入字节数）。
 * 用途：音源由【宿主自己的媒体源统一解码】、与视频共用同一时间轴，保证音视频同步
 * （复合库就走这条：PCM 由 composite_get_audio 提供）。fn == NULL，或 fn 返回 0
 * → 回落库内音源（文件 / 合成音）。ctx 原样回传给 fn。 */
typedef int (CALLBACK *VCAM_MICDEV_PCM_FN)(void *ctx, unsigned char *dst, int bytes);
VCAM_MICDEV_API LONG  VCamMicDevSetPcmProvider(ULONG port, VCAM_MICDEV_PCM_FN fn, void *ctx);
/* 当前配置下"每毫秒多少字节"（= 每个等时包的负载），调用方可据此对齐节拍。 */
VCAM_MICDEV_API ULONG VCamMicDevBytesPerMs(ULONG port);

/* 日志：与其它设备库共用 vcam_log（VCamLogLine / VCamLogSetSink，见 vcam_log.h）。
 * 宿主不设置 sink 时库内日志走 OutputDebugString。 */

#ifdef __cplusplus
}
#endif
#endif /* MICDEV_H */
