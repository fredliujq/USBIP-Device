/* mic_source.h —— 麦克风音源：把音频文件解码成设备所需的 PCM（S16 交错）
 *
 * 与摄像头那边"给摄像头配视频文件"的做法对齐：
 *   - 用 ffmpeg（avformat + avcodec + swresample）解码 wav/mp3/aac/flac ...
 *   - 统一重采样到设备声明的采样率/声道（S16 交错，与描述符一致）；
 *   - 读完自动从头循环（loop），接口只管"要多少字节"。
 *
 * 只被推流线程调用（PUSH 的 1ms 线程 / PULL 的 ISO_FETCH 应答），
 * 换文件由 VCamMicDevSetFile 在锁内整体替换，故内部不加锁。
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

/* 探测音频文件的原始参数（只读容器 / 流信息，不建解码器、不解码）：成功返回 1，
 * 把文件的采样率 / 声道 / 解码位深写进出参（传 NULL 的项忽略）；打不开或没有音频
 * 流返回 0。用途：挑完文件按文件参数回填设备设置 —— 两者一致就不用重采样。
 * 注：位深是【文件解码格式】的位深（S16=16 / S32=32 / FLT=32），本设备传输固定 16。 */
int        MicSourceProbe(const wchar_t *path, int *rate, int *ch, int *bits);

#ifdef __cplusplus
}
#endif
#endif /* MIC_SOURCE_H */
