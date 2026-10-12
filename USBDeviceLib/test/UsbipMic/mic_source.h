/* mic_source.h —— 网络麦克风（UsbipMic 库）的音源：音频文件 → PCM（S16 交错）
 *
 * 与本地麦克风库（MicDevice/mic_source.*）同一套做法、各留一份副本（本仓库惯例：
 * Audio / MicDevice 也各有一份，互不依赖）：
 *   - 用 ffmpeg（avformat + avcodec + swresample）解码 wav/mp3/aac/flac/mkv...
 *   - 统一重采样到设备声明的采样率/声道（S16 交错，与描述符一致）；
 *   - 读完自动从头循环（loop），接口只管"要多少字节"；
 *   - 按需解码：Read 时解到够为止，不依赖任何外部"拉帧"动作。
 *
 * 只被服务器的等时拉取线程调用；换文件由 UsbipMicDevice::setAudioFile 在锁内
 * 整体替换 —— 但本文件自身不加锁（与 MicDevice 版一致），调用方的锁负责互斥。
 */
#ifndef USBIPMIC_MIC_SOURCE_H
#define USBIPMIC_MIC_SOURCE_H

#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct UsbipMicSource UsbipMicSource;

/* 打开音源文件；rate/channels 为目标 PCM 格式。失败返回 NULL。 */
UsbipMicSource *UsbipMicSourceOpen(const wchar_t *path, int rate, int channels);
void            UsbipMicSourceClose(UsbipMicSource *s);

/* 取 bytes 字节 PCM；不足部分补静音。返回 0 表示源已不可用（调用方改推静音）。 */
int             UsbipMicSourceRead(UsbipMicSource *s, unsigned char *dst, int bytes);

/* 探测音频文件的原始参数（只读容器 / 流信息，不建解码器、不解码）：成功返回 1，
 * 把文件的采样率 / 声道 / 解码位深写进出参（传 NULL 的项忽略）；打不开或没有音频
 * 流返回 0。用途：挑完文件按文件参数回填设备设置 —— 两者一致就不用重采样。 */
int             UsbipMicSourceProbe(const wchar_t *path, int *rate, int *ch, int *bits);

#ifdef __cplusplus
}
#endif
#endif /* USBIPMIC_MIC_SOURCE_H */
