//
//  colorbar.c
//  VCamLocalDriver - 彩条 YUY2 帧生成器实现
//
//  八条经典彩条（75% 白/黄/青/绿/品红/红/蓝/黑），YUY2 格式，每行首字节 0x80。
//

#include "colorbar.h"

#include <string.h>

void
colorbar_init(colorbar_t *cb, uint16_t width, uint16_t height)
{
    cb->width = width;
    cb->height = height;
    cb->bytes_per_frame = (uint32_t)width * height * 2;
}

// 75% 彩条的 YUY2 (Y, U, Y, V) 每 2 像素一小组
// 每条色带颜色对应的 YU 值对
static const uint8_t g_bar_yuv[8][4] = {
    { 180, 128, 180, 128 }, // 白
    { 162, 44, 162, 142 },  // 黄
    { 131, 156, 131, 44 },  // 青
    { 112, 72, 112, 58 },   // 绿
    { 84, 184, 84, 198 },   // 品红
    { 65, 100, 65, 212 },   // 红
    { 35, 212, 35, 114 },   // 蓝
    { 16, 128, 16, 128 },   // 黑
};

void
colorbar_fill(const colorbar_t *cb, uint8_t *out)
{
    uint32_t w = cb->width;
    uint32_t h = cb->height;
    uint32_t x, y;
    uint8_t *line = out;

    for (y = 0; y < h; y++) {
        // 每行首个像素保留 U=0x80（部分 usbvideo 流程期望首字节为 0x80 起头）
        // 这里按 YUY2 顺序写入：每 2 像素 (Y0 U Y1 V)
        for (x = 0; x < w; x += 2) {
            uint32_t bar = (x * 8) / w;              // 0..7
            const uint8_t *c = g_bar_yuv[bar];
            line[0] = c[0]; // Y0
            line[1] = c[1]; // U
            line[2] = c[2]; // Y1
            line[3] = c[3]; // V
            line += 4;
        }
    }
}

// YUY2 -> NV12（半平面 4:2:0）。
//   Y 平面：每个像素的 Y 直接搬（YUY2 里每 4 字节 = Y0 U Y1 V）。
//   色度  ：NV12 一个色度样本覆盖 2x2 像素，而 YUY2 里同一行的 2 个像素
//           【共用】一组 U/V，所以 2x2 块内 4 个像素其实只有两个色度样本
//           （上一行一个、下一行一个），取平均即可，不需要跨组平均。
// 高度按偶数处理（UVC 的 4:2:0 帧高恒为偶数，调用方在 Add 时已 & ~1）。
uint32_t
colorbar_yuy2_to_nv12(const colorbar_t *cb, const uint8_t *yuy2, uint8_t *nv12)
{
    uint32_t w, h, x, y;
    uint8_t *yp;
    uint8_t *uv;

    if (cb == NULL || yuy2 == NULL || nv12 == NULL)
        return 0;
    w = cb->width;
    h = cb->height;
    if (w < 2 || h < 2)
        return 0;

    yp = nv12;
    uv = nv12 + (size_t)w * h;

    for (y = 0; y < h; y++) {
        const uint8_t *src = yuy2 + (size_t)y * w * 2u;
        uint8_t *dst = yp + (size_t)y * w;
        for (x = 0; x < w; x += 2) {
            dst[x]     = src[0];
            dst[x + 1] = src[2];
            src += 4;
        }
    }

    for (y = 0; y + 1 < h; y += 2) {
        const uint8_t *s0 = yuy2 + (size_t)y * w * 2u;
        const uint8_t *s1 = yuy2 + (size_t)(y + 1) * w * 2u;
        uint8_t *d = uv + (size_t)(y / 2) * w;
        for (x = 0; x < w; x += 2) {
            d[x]     = (uint8_t)(((uint32_t)s0[1] + s1[1] + 1u) >> 1);
            d[x + 1] = (uint8_t)(((uint32_t)s0[3] + s1[3] + 1u) >> 1);
            s0 += 4;
            s1 += 4;
        }
    }

    return (uint32_t)((size_t)w * h * 3u / 2u);
}

// 动态彩条里的两个颜色常量：游标用亮白，色度置中性（否则白线会被条带染上颜色）
#define CB_CURSOR_Y  235
#define CB_NEUTRAL   128

void
colorbar_fill_dynamic(const colorbar_t *cb, uint8_t *out, uint64_t frame_idx)
{
    uint32_t w, h, barsH, strip, cursorW, cursorX;
    uint32_t a0, a1, b0, b1;   // 游标覆盖的横向区间（越界时拆成两段）
    uint32_t x, y;

    if (cb == NULL || out == NULL)
        return;
    w = cb->width;
    h = cb->height;
    if (w < 2 || h < 2)
        return;

    // 底部计数带高度：约 1/16，限制在 8..24 行之间（小分辨率也留得住）
    strip = h / 16;
    if (strip < 8)  strip = 8;
    if (strip > 24) strip = 24;
    if (strip >= h) strip = h / 2;
    barsH = h - strip;

    // 横向扫描的游标：位置随帧推进（每帧 8 像素），越界回绕。
    // 这里预先算成最多两段区间，避免在内层循环里逐像素取模。
    cursorW = 16;
    if (cursorW > w) cursorW = w;
    cursorX = (uint32_t)((frame_idx * 8u) % w);
    a0 = cursorX;
    a1 = cursorX + cursorW;
    if (a1 <= w) {
        b0 = 0; b1 = 0;                 // 没越过右边界：第二段为空
    } else {
        b0 = 0; b1 = a1 - w; a1 = w;    // 回绕到左边的部分
    }

    // ---- 上半部：八条经典彩条 + 白色游标 ----
    for (y = 0; y < barsH; y++) {
        uint8_t *p = out + (size_t)y * w * 2u;
        for (x = 0; x < w; x += 2) {
            uint32_t bar = (x * 8u) / w;                   // 0..7
            const uint8_t *c = g_bar_yuv[bar];
            int in0 = (x     >= a0 && x     < a1) || (x     >= b0 && x     < b1);
            int in1 = (x + 1 >= a0 && x + 1 < a1) || (x + 1 >= b0 && x + 1 < b1);
            if (in0 || in1) {
                p[0] = in0 ? CB_CURSOR_Y : c[0];
                p[1] = CB_NEUTRAL;
                p[2] = in1 ? CB_CURSOR_Y : c[2];
                p[3] = CB_NEUTRAL;
            } else {
                p[0] = c[0]; p[1] = c[1]; p[2] = c[2]; p[3] = c[3];
            }
            p += 4;
        }
    }

    // ---- 底部：帧计数带（底色 = frame_idx 低 8 位，随帧变化），同一个游标也走过 ----
    {
        const uint8_t cy = (uint8_t)(frame_idx & 0xFFu);
        for (y = barsH; y < h; y++) {
            uint8_t *p = out + (size_t)y * w * 2u;
            for (x = 0; x < w; x += 2) {
                int in0 = (x     >= a0 && x     < a1) || (x     >= b0 && x     < b1);
                int in1 = (x + 1 >= a0 && x + 1 < a1) || (x + 1 >= b0 && x + 1 < b1);
                p[0] = in0 ? CB_CURSOR_Y : cy;
                p[1] = CB_NEUTRAL;
                p[2] = in1 ? CB_CURSOR_Y : cy;
                p[3] = CB_NEUTRAL;
                p += 4;
            }
        }
    }
}
