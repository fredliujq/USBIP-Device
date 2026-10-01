//
//  frame_source.h
//  VCamLocalGUI - 视频帧源 C 接口（供 urb_handler.c 调用）
//
//  C++ 侧实现（LocalFrameSource）用 FFmpeg 解码视频文件，按 fps 产出
//  YUY2 或 MJPEG 帧。urb_handler.c 在 ISO 流需要"新帧"时调用
//  frame_source_get() 取一帧拷贝。
//  无视频源时返回 0，URB 侧回退用彩条。
//

#pragma once

#include <stdint.h>
#include <stddef.h>
#include "vcam_export.h"

#ifdef __cplusplus
extern "C" {
#endif

// 不透明帧源句柄（每个摄像头一个独立实例，支持多摄像头并发）。
typedef struct frame_source frame_source_t;

// 打开视频文件帧源并启动解码线程。
//   path   : 视频文件路径（UTF-8）
//   w,h    : 期望输出分辨率（视频会缩放到该尺寸）
//   fps    : 目标帧率
//   format : "yuy2"（YUY2 原始帧，大小 w*h*2）、"mjpeg"（JPEG 压缩帧，大小可变）
//            或 "h264"（直通：直接转发源视频的 H.264 访问单元，Annex-B 字节流，
//            大小可变，上界按 w*h*2 分配）
//            "h264" 打开成功需同时满足：源本身是 H.264（直通既不能转码也不能
//            缩放）、分辨率等于 w*h。关键帧间隔 / GOP 规范无限制，不作判定。
//            任一不满足返回 NULL，调用方回退 "yuy2" + 自行重编码。
// mjpegQuality：MJPEG 质量 1..100；0 = 交给库内按分辨率自动分档
//               （本接口不再读 VCAM_MJPEG_QUALITY 环境变量，质量一律由调用方传入）。
// 返回非 NULL 句柄（成功），NULL（失败，调用方回退彩条）。
VCAM_API frame_source_t* frame_source_open(const char* path, int w, int h, int fps,
                                           const char* format, int mjpegQuality);

// 打开"播放列表"帧源：按 paths[0..count-1] 的顺序播放，最后一个播完回到第一个
// （循环）。count <= 0 / paths 为 NULL / 全部是空串时返回 NULL（= 没有视频源）。
// 其余语义（format 的含义、H.264 直通条件、mjpegQuality）与 frame_source_open 相同。
//
// 与"单个文件自己循环"的唯一区别：多文件时读到文件末尾不会在文件内回绕，而是
// 换到列表的下一个文件，所以播放顺序就是数组顺序，且文件边界上不会重复播放。
VCAM_API frame_source_t* frame_source_open_playlist(const char* const* paths, int count,
                                                   int w, int h, int fps,
                                                   const char* format, int mjpegQuality);

// 运行期整体替换播放列表（线程安全，UTF-8 路径数组）。
// 不打断当前正在播的文件：从"下一个文件"开始按新列表走。count<=0 / paths=NULL
// 表示清空列表（此后按"没有视频源"处理）。
VCAM_API void frame_source_set_playlist(frame_source_t* src,
                                        const char* const* paths, int count);

// 取当前最新帧到 buf（cap 字节）。返回实际帧长度（字节数）；0 表示无帧/未激活。
// 对 yuy2 固定为 w*h*2；对 mjpeg 为压缩后长度（可变）。src 为 NULL 时返回 0。
// 注意：语义是"最新覆盖帧"。H.264 直通若用它 + 独立读帧线程，PushFrame 背压
// 期间源线程继续覆盖最新帧，会整帧吞掉中间源帧 -> P 帧参考链断裂 -> 主机花屏。
// 直通请用 frame_source_read_next()（同步、严格按序）。
VCAM_API size_t frame_source_get(frame_source_t* src, uint8_t* buf, int cap);

// 同步读取下一个压缩访问单元（仅 format=="h264" 的直通模式有效）。
// 由 PushFrame 的节奏驱动源读取：PushFrame 阻塞期间源不前进，推给驱动的帧
// 严格连续（不吞帧、不跳帧），保证 H.264 P 帧参考链完整。EOF 自动回绕循环。
// 非直通模式返回 0。返回实际帧长（字节数）；outIsKey 非空时回填该帧是否关键帧。
VCAM_API size_t frame_source_read_next(frame_source_t* src, uint8_t* buf, int cap, int* outIsKey);

// 注册帧源日志出口（UTF-8，不带尾部换行）；cb 为 NULL 表示取消注册。
// 未注册时日志仅 Debug 构建送调试输出。由宿主注入，使帧源不依赖任何具体日志实现。
// ---- 音频（可选，2026-10-01）----
// 与 frame_source_open_playlist 相同，但额外启用音频：同一个容器、同一个
// av_read_frame 循环里顺带解出音频（S16 交错，重采样到 audioRate/audioChannels）。
// 视频与音频因此【同源】，天然同步 —— 这是"一个解码，视频给摄像头、音频给麦克风"。
// audioRate <= 0 = 不启用音频。
VCAM_API frame_source_t* frame_source_open_playlist_audio(const char* const* paths, int count,
                                                          int w, int h, int fps,
                                                          const char* format, int mjpegQuality,
                                                          int audioRate, int audioChannels);

// 取音频 PCM（S16 交错）。返回写入字节数；0 = 未启用音频 / 文件无音轨 / 无源。
VCAM_API size_t frame_source_read_audio(frame_source_t* src, uint8_t* dst, int bytes);

VCAM_API void frame_source_set_log_sink(void (*cb)(const char* msgUtf8, void* ctx), void* ctx);

// 关闭并释放帧源（停止解码线程、关闭解码器与文件）。src 为 NULL 时无操作。
VCAM_API void frame_source_close(frame_source_t* src);

// 源视频色彩元数据（libavutil AVColor* 枚举值，未知项填 -1；libavutil 缺省
// UNSPECIFIED=2）。H.264 转码路径用它给 x264 写入一致的 SPS VUI，避免主机
// 解码器按错误矩阵（601-vs-709）转 RGB 产生黄/黄绿色偏。
VCAM_API void frame_source_colorinfo(const frame_source_t* src,
                            int* colorRange, int* colorSpace,
                            int* colorPrimaries, int* colorTrc);

// ---- 视频文件探测（供"添加摄像头"自动填充分辨率/帧率/格式）----
//
// 【必须走这个 C 接口，禁止在调用方（exe）里直接构造 VideoDecoder 这类
//   DLL 导出的 C++ 类】：静态 CRT（/MT、/MTd）下每个模块各有一套堆，
//   C++ 对象/STL 成员一旦"在 A 模块分配、在 B 模块释放"，Debug 会立刻命中
//   debug_heap.cpp:996 `_acrt_first_block == header`（Release 因为各模块的
//   malloc 最终都落到同一个进程堆，只是"碰巧"不炸，属于隐患）。
//   本函数在库内构造/析构解码器，调用方只拿 POD 结果。
typedef struct VCAM_VIDEO_INFO {
    int    width;
    int    height;
    double fps;          // 0 = 未知
    char   codec[64];    // 小写编解码器名："h264"/"hevc"/"mjpeg"/"rawvideo"/"yuyv422"…
    int    hasAudio;     // 1 = 文件含音频流（上层据此决定是否挂虚拟麦克风）；0 = 无
    int    audioRate;     // 音频流真实采样率 Hz（无音频流 = 0）。上层自动填进配置，
                          // 与麦克风声明率一致可避免运行期重采样（音视频不同步的主因之一）
    int    audioChannels; // 音频流真实声道数（无音频流 = 0）
} VCAM_VIDEO_INFO;

// 打开并探测视频文件：成功返回 1（out 已填好）；返回 0 时 out 已被清零，
// 语义为"打不开 / 没有有效画面 / 参数非法"。
VCAM_API int frame_source_probe_video(const char* utf8Path, VCAM_VIDEO_INFO* out);

#ifdef __cplusplus
}
#endif
