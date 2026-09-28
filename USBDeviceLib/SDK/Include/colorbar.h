//
//  colorbar.h
//  VCamLocalDriver - 本地帧源：彩条 YUY2 帧生成器（最小验证用）
//
//  用于最小闭环验证：本地 attach + URB 处理 + 喂 ISO 帧，先不依赖视频文件。
//
//  导出：符号由 VCAM_API（__declspec(dllexport)）提供，不再依赖 .def。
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

// 生成一帧 YUY2 彩条（八条彩色竖条），写入 out（必须 >= bytes_per_frame 字节）。
// 静态图：每次调用内容完全一样。
VCAM_API void colorbar_fill(const colorbar_t *cb, uint8_t *out);

// 生成一帧【动态】YUY2 彩条：仍是八条经典彩条，但叠加了两处随时间推进的元素 ——
//   · 一条横向扫描的白色游标（位置 = frame_idx * 8 像素，循环）；
//   · 底部帧计数带（底色 = frame_idx & 0xFF，随帧变化）。
// 写入 out（必须 >= bytes_per_frame 字节）。frame_idx 从 0 开始每帧 +1。
// 用途：本地与网络"未配视频文件"时的彩条源。动态是为了让客户端一眼看出
// "画面在推进"（静态彩条看起来像卡死），两条路径共用这一份实现，画面完全一致。
VCAM_API void colorbar_fill_dynamic(const colorbar_t *cb, uint8_t *out,
                                    uint64_t frame_idx);

// 把一帧 YUY2 彩条转成 NV12（半平面 4:2:0）：前 W*H 字节是 Y 平面，
// 之后是交织的 UV 平面（U,V,U,V...），总长 W*H*3/2。
// 供 UVC 的 NV12 格式（guidFormat='NV12'）直接用：该格式未压缩，
// 只能由源帧转换得到，没有"NV12 专用编码器"。
// yuy2 需 >= cb->bytes_per_frame；nv12 需 >= W*H*3/2。返回写入字节数。
VCAM_API uint32_t colorbar_yuy2_to_nv12(const colorbar_t *cb,
                                        const uint8_t *yuy2, uint8_t *nv12);

#ifdef __cplusplus
} // extern "C"
#endif
