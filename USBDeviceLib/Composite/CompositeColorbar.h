/* CompositeColorbar.h —— 彩条源：未配视频文件时的回退画面
 *
 * 用【动态】彩条（横向白游标 + 底部帧计数带）：静态彩条看起来像卡死，动的一眼
 * 能看出画面在推进。生成器是 MediaCommon\colorbar.c（与 vcambus 时代同一份实现，
 * 画面完全一致）。
 *
 * 本类只负责"按帧号生成 YUY2 彩条 + 决定关键帧节奏（每秒第一个）"，
 * 真正的按格式编码（YUY2 原样 / MJPEG / H.264 / H.265）交给共用的
 * CCompositeEncoder —— 双格式出口用的是同一份编码器。
 */
#pragma once
#include "CompositeInternal.h"
#include "CompositeEncoder.h"

extern "C" {
#include "colorbar.h"     /* colorbar_t（彩条生成器，符号由 MediaCommon 提供） */
}

class CCompositeColorbar
{
public:
    /* 输出参数（宽/高/帧率/输出格式 FgVF_*）。 */
    void SetOutput(int w, int h, int fps, int eFormat);
    void SetMjpegQuality(int q);
    void Reset();                                     /* 帧号归零 + 释放编码器 */

    /* 产出"当前这一帧"：out 是【缓冲】（复用，容量不收缩）、outLen 收有效长度
     * （读数据必须用 outLen，不要用 out.size()）；key 收关键帧标志，fmt 收本帧输出
     * 格式（FgVF_*）。返回 false = 本帧没出来（编码器不给数据）。 */
    bool Take(std::vector<uint8_t> &out, size_t &outLen, bool &key, int &fmt);

private:
    int      m_w = 0, m_h = 0, m_fps = 30;
    int      m_fmt = FgVF_YUY2;
    /* MJPEG 质量：由 API 线程写（composite_set_mjpeg_quality → SetMjpegQuality），
     * 解码线程在 Take 里读，故用原子量。默认值见 MjpegEncoder.h（全工程一份）。 */
    std::atomic<int> m_quality{ MJPEG_DEFAULT_QUALITY };
    uint64_t m_idx = 0;                               /* 帧号（从 0 开始，每帧 +1） */

    std::vector<uint8_t> m_yuy2;                      /* 当前帧彩条（YUY2） */
    CCompositeEncoder    m_enc;                       /* 按格式编码（与双格式出口共用） */
    /* 彩条生成器：只存宽/高/帧大小（无内部状态），存成成员、尺寸变了才重 init */
    colorbar_t           m_cb{};
    bool                 m_cbReady = false;
    int                  m_cbW = 0, m_cbH = 0;
};
