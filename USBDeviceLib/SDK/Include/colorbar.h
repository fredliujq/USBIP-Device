//
//  colorbar.h
//  彩条 YUY2 帧生成器：无视频文件时的回退画面。
//
//  导出：符号由 VCAM_API（__declspec(dllexport)）提供。
//

#pragma once

#include <stdint.h>
#include "vcam_export.h"

typedef struct {
    uint16_t width;
    uint16_t height;
    uint32_t bytes_per_frame;   // YUY2 = width * height * 2
} colorbar_t;

#ifdef __cplusplus
extern "C" {
#endif

// 初始化彩条参数
VCAM_API void colorbar_init(colorbar_t *cb, uint16_t width, uint16_t height);

// 生成一帧【动态】YUY2 彩条：仍是八条经典彩条，但叠加了两处随时间推进的元素 ——
//   · 一条横向扫描的白色游标（位置 = frame_idx * 8 像素，循环）；
//   · 底部帧计数带（底色 = frame_idx & 0xFF，随帧变化）。
// 写入 out（必须 >= bytes_per_frame 字节）。frame_idx 从 0 开始每帧 +1。
// 用途：本地与网络"未配视频文件"时的彩条源。动态是为了让客户端一眼看出
// "画面在推进"（静态彩条看起来像卡死），两条路径共用这一份实现，画面完全一致。
VCAM_API void colorbar_fill_dynamic(const colorbar_t *cb, uint8_t *out,
                                    uint64_t frame_idx);

#ifdef __cplusplus
} // extern "C"
#endif
