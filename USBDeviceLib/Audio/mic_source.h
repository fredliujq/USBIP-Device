/* mic_source.h —— 麦克风音源：把音频文件解码成设备所需的 PCM（S16 交错）
 *
 * 与摄像头那边"给摄像头配视频文件"的做法对齐：
 *   - 用 ffmpeg（avformat + avcodec + swresample）解码 wav/mp3/aac/flac ...
 *   - 统一重采样到设备声明的采样率/声道（S16 交错，与描述符一致）；
 *   - 读完自动从头循环（loop），接口只管"要多少字节"。
 *
 * 只被推流线程调用（PUSH 的 1ms 线程 / PULL 的 ISO_FETCH 应答），
 * 换文件由 VCamMicSetFile 在锁内整体替换，故内部不加锁。
 */
#ifndef MIC_SOURCE_H
#define MIC_SOURCE_H

#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MicSource MicSource;

/* 打开音源文件；rate/channels 为目标 PCM 格式。失败返回 NULL。 */
MicSource *MicSourceOpen(const wchar_t *path, int rate, int channels);
void       MicSourceClose(MicSource *s);

/* 取 bytes 字节 PCM；不足部分补静音。返回 0 表示源已不可用（调用方改推静音）。 */
int        MicSourceRead(MicSource *s, unsigned char *dst, int bytes);

#ifdef __cplusplus
}
#endif
#endif /* MIC_SOURCE_H */
