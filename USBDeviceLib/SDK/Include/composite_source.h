//
// composite_source.h —— 【复合设备媒体源】C 接口
//
// 一个句柄 = 一个"复合设备"的媒体源：同一个文件、同一个解码循环，
//   视频帧 → 摄像头，音频 PCM → 虚拟麦克风。
//
// 同步实现与 FilterGraph 的 VideoFileSource 完全一致（那份代码原样移植过来）：
//   · 主时钟 = 音频已播位置；视频按主时钟节流，落后超阈值丢帧（直通丢到下一个 IDR）
//   · 开麦：把音频对齐到画面当前位置（裁剪环形缓冲），不再让音频从解码头开始送
//   · 开麦兜底：环里没有对应内容就补静音等时钟追上，绝不跳时钟
//   · 关麦：墙钟锚到"最后送出的帧 +1"，不重锚到解码头
//   · 接入窗口：等首帧 IDR 期间音频送静音、时钟不推进
//   · 每次开播彻底复位播放态与主时钟
//
// 与 VideoFileSource 的区别仅在于【没有插件/滤镜架构】：
//   不实现 IVideoSourcePlugin / IAudioSourcePlugin / IFgControl，
//   对外就是下面这一组平铺的 C 函数（open/close/start/stop/seek + 取视频/取音频）。
//
// 取数语义（与 VideoFileSource::FillVideo / FillAudio 一致）：
//   composite_get_video：出一帧。返回实际字节数；0 = 暂无帧（渲染器维持上一画面）。
//   composite_get_audio：出一段 PCM。返回实际字节数；不够时【不补静音冒充内容】，
//                        由调用方按返回值推进自己的播放头。
//
#pragma once

#include <stdint.h>
#include <stddef.h>
#include "vcam_export.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 视频输出格式 ---- */
typedef enum _COMP_VIDEO_FORMAT {
    COMP_VF_YUY2  = 0,
    COMP_VF_H264  = 1,
    COMP_VF_H265  = 2,
    COMP_VF_MJPEG = 3
} COMP_VIDEO_FORMAT;

/* 帧标志：关键帧（H.264 IDR / H.265 IRAP；解码输出的每一帧恒为关键帧） */
#define COMP_FRAME_FLAG_KEY 0x01

typedef struct _COMP_VIDEO_HEADER {
    int iWidth;
    int iHeight;
    int iBitCount;   /* YUY2 = 16；压缩格式 = 0 */
    int iFps;
    int eFormat;     /* COMP_VIDEO_FORMAT */
    int iFlags;      /* COMP_FRAME_FLAG_* */
} COMP_VIDEO_HEADER;

/* 不透明句柄 */
typedef struct composite_source composite_source_t;

/* ---- 生命周期 ----
 * path: UTF-8 文件路径；NULL / 空串 = 【彩条模式】（没有视频文件就出动态彩条，
 *       与 Camera 库同语义，不是错误）；之后可用 composite_set_playlist 补文件。
 * 返回 NULL = 文件打不开（路径非法 / 不存在）。 */
VCAM_COMPOSITE_API composite_source_t* composite_open(const char* path);
VCAM_COMPOSITE_API void               composite_close(composite_source_t* s);

/* ---- 输出参数（必须在 composite_start 之前设置）----
 * format: COMP_VIDEO_FORMAT；w/h/fps 为期望输出（非直通时库内缩放/转码）。 */
VCAM_COMPOSITE_API void composite_set_video_out(composite_source_t* s, int w, int h, int fps, int format);

/* 第二路输出格式（双格式）：UVC 描述符同时声明两路，主机按自己的解码能力
 * COMMIT 选一路；库按选中的那一路出帧（选 YUY2 直出，其余现场编码）。
 * 与 composite_set_video_out 的 format 一起构成描述符的 idx1 / idx2。
 * 只有三种组合会被接受：
 *   (H.264, MJPEG) / (MJPEG, H.264) / (H.265, MJPEG)
 * 其余组合落回单格式（按 idx1 声明一路）。
 * 传 -1 = 关闭双格式（默认）。必须在 composite_start 之前调用 —— 源打开时要按
 * "单格式还是双格式"决定直通策略，start 之后设已来不及。
 * 【直通是动态的，不是"双格式一律不直通"】按【主机选中的那一路】逐包决定：
 *   选中的路 == 源的编码（H.264 / H.265）→ 直通，压缩帧原样透传，零解码开销；
 *   选中的路是另一路（如 MJPEG）        → 解码成 YUY2 后现场编码。
 * 【已知代价】直通期间解码器没有喂数据，主机【中途】换到另一路时解码器是冷的，
 * 要等下一个 IDR 才能重新起链 —— 表现为换路后黑屏一段（最长约一个 GOP）。
 * 中途换路很少见，暂不处理。真要修请走"换路时 seek 回上一个 IDR + 全速追帧"，
 * 【不要】改成双格式恒不直通 —— 那会让 H.264 那一路退化成"解码 + 重编码"。 */
VCAM_COMPOSITE_API void composite_set_video_out2(composite_source_t* s, int format2);
VCAM_COMPOSITE_API void composite_set_audio_out(composite_source_t* s, int rate, int channels);
VCAM_COMPOSITE_API void composite_get_video_out(composite_source_t* s, COMP_VIDEO_HEADER* h);

/* MJPEG 编码质量 1..100（越大越清晰、码流越大）；<=0 或 >100 忽略，保持当前值。
 * 只在输出格式为 MJPEG 时有意义。库内默认 95（与 camera 库的
 * kDefaultMjpegQuality 一致）。要在 composite_start 之前或之后自便 ——
 * 改完下一次编码生效（编码器会按新质量重开）。 */
VCAM_COMPOSITE_API void composite_set_mjpeg_quality(composite_source_t* s, int quality);

/* 设置视频文件播放列表（UTF-8 路径，顺序即播放顺序，循环播放）。
 *   count <= 0 或 pathsUtf8 == NULL  → 清空列表 = 【彩条模式】（未配视频文件时的
 *   回退画面：动态彩条，横向白游标 + 底部帧计数带）。彩条按当前输出格式现场编码，
 *   YUY2 / MJPEG / H.264 / H.265 都支持。
 *   运行期可调：当前文件播到末尾（EOF）后才按新列表继续，不打断正在播的文件
 *   （原来的 camera 库源引擎也是这个语义）。 */
VCAM_COMPOSITE_API void composite_set_playlist(composite_source_t* s,
                                               const char* const* pathsUtf8, int count);

/* ---- 播放控制 ----
 * composite_start 只做"准备"（记住播放列表与输出参数），不打开文件、不起解码线程；
 * 真正开播由调用方（USB/IP 复合设备的 UVC CONTROL / SET_INTERFACE）通过
 * composite_start_play / composite_stop_play 驱动。
 * 播放列表为空 = 彩条模式（同样能开播：出彩条）。
 * 返回 1 = 已具备开播条件。 */
VCAM_COMPOSITE_API int  composite_start(composite_source_t* s);
VCAM_COMPOSITE_API void composite_stop(composite_source_t* s);

/* ---- 开播 / 停播（由 USB/IP 复合设备的推流侧驱动）----
 * 开流边沿来自 USB/IP 的 UVC CONTROL 请求（VS_COMMIT）与 SET_INTERFACE(alt0)，
 * 由服务端调用这两个接口驱动：
 *   composite_start_play  = 打开文件 + 起解码线程（可重复调用，已开播则跳过）
 *   composite_stop_play   = 关文件 + 停解码线程 + 清空两个环
 */
VCAM_COMPOSITE_API int  composite_start_play(composite_source_t* s);
VCAM_COMPOSITE_API void composite_stop_play(composite_source_t* s);
VCAM_COMPOSITE_API void composite_pause(composite_source_t* s, int bPause);
VCAM_COMPOSITE_API int  composite_seek_ms(composite_source_t* s, int ms);
VCAM_COMPOSITE_API int  composite_duration_ms(const composite_source_t* s);
VCAM_COMPOSITE_API int  composite_pos_ms(const composite_source_t* s);

/* ---- 取数（由推流侧按帧率 / 1ms 窗口调用）----
 * 见文件头"取数语义"。 */
VCAM_COMPOSITE_API int composite_get_video(composite_source_t* s, uint8_t* buf, int cap, COMP_VIDEO_HEADER* hdr);
VCAM_COMPOSITE_API int composite_get_audio(composite_source_t* s, uint8_t* buf, int bytes);

#ifdef __cplusplus
}
#endif
