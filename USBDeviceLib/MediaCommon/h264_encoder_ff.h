/* h264_encoder_ff.h —— FFmpeg libavcodec H.264 编码器（C 接口包装）
 *
 * 用途：给 UVC 摄像头提供 H.264（UVC 1.5 Frame-Based，guidFormat=H264）码流。
 * 输出为 **Annex B 字节流**（每个 NAL 前带 00 00 00 01 / 00 00 01 起始码），
 * 且每个 IDR 前内联 SPS/PPS —— 这是 UVC H.264 Payload 规范要求的负载形态
 * （实测真实 H.264 UVC 摄像头每包负载首字节即 00 00 00 01）。
 *
 * 实现：优先 libx264（FFmpeg 7.x 共享构建的 avcodec 已内置），
 *       失败回退 Windows MediaFoundation 的 h264_mf。
 * 链接依赖：avcodec.lib avutil.lib swscale.lib；
 * 运行时 DLL：avcodec-61 / avutil-59 / swscale-8。
 */
#ifndef H264_ENCODER_FF_H
#define H264_ENCODER_FF_H

#ifdef __cplusplus
extern "C" {
#endif

/* 创建 W×H 的 H.264 编码器（YUY2 输入 → Annex B 输出）。
 *   W, H        分辨率（须为偶数）
 *   fps         帧率（用于 time_base / 默认码率估算；<=0 按 30）
 *   bitrateBps  目标码率 bps；0 = 自动（W*H*fps/8，钳到 [512kbps, 50Mbps]）
 *   keyInterval 关键帧间隔（帧数）；0 = fps*2
 *   quality     CRF 质量 1..51（越小越好）；0 = 使用上面的码率模式
 * 成功返回句柄，失败返回 NULL。 */
void *H264EncoderOpen(unsigned long W, unsigned long H, unsigned long fps,
                      unsigned long bitrateBps, unsigned long keyInterval,
                      int quality);

/* 编码一帧 YUY2（yuy2Bytes 应 == W*H*2）→ 一个 H.264 访问单元（Annex B）。
 * forceKey 非 0 = 强制本帧编码为 IDR（含 SPS/PPS，可独立解码）。
 * 返回输出字节数；失败或输出超过 outCap 返回 0。 */
unsigned long H264EncoderEncode(void *enc, const unsigned char *yuy2,
                                unsigned long yuy2Bytes,
                                unsigned char *out, unsigned long outCap,
                                int forceKey);

/* 释放编码器 */
void H264EncoderClose(void *enc);

#ifdef __cplusplus
}
#endif
#endif /* H264_ENCODER_FF_H */
