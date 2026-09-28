/* mjpeg_encoder_ff.h —— FFmpeg libavcodec MJPEG 编码器（C 接口包装）
 *
 * 方案对齐 VNewCam backend/src/engine/shared/MjpegEncoder（实测出图版）：
 * AV_CODEC_ID_MJPEG + YUV420P(JPEG range) + qmin=qmax 恒定量化 + sws YUYV422→YUV420P。
 * 链接依赖：avcodec.lib avutil.lib swscale.lib；运行时 DLL：avcodec-61/avutil-59/swscale-8。
 */
#ifndef MJPEG_ENCODER_FF_H
#define MJPEG_ENCODER_FF_H

#ifdef __cplusplus
extern "C" {
#endif

/* 创建 W×H 编码器（quality 0..100，95→q2）。失败返回 NULL */
void *MjpegEncoderOpen(unsigned long W, unsigned long H, int quality);

/* 编码一帧 YUY2（yuy2Bytes 应 == W*H*2）→ baseline JPEG，写入 out（≤outCap）。
 * 返回输出字节数，失败返回 0 */
unsigned long MjpegEncoderEncode(void *enc, const unsigned char *yuy2,
                                 unsigned long yuy2Bytes,
                                 unsigned char *out, unsigned long outCap);

/* 释放编码器 */
void MjpegEncoderClose(void *enc);

#ifdef __cplusplus
}
#endif
#endif /* MJPEG_ENCODER_FF_H */
