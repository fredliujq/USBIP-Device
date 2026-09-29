/* uvc_tables.h —— UVC 描述符字节表（直接来自驱动 1.0.18.69 出图版 uvc_desc.h）
 * 包含 USB2.0/3.0 的 Device / Config / BOS 描述符，以及 Probe/Commit 常量。
 * 精简：每台相机单帧 bFrameIndex=1（UVC 1.5）。
 */
#ifndef UVC_TABLES_H
#define UVC_TABLES_H

#include <windows.h>

/* UVC 类请求码（与驱动 driver.h/uvc_control.cpp 一致） */
#define UVC_SET_CUR                 0x01
#define UVC_GET_CUR                 0x81
#define UVC_GET_MIN                 0x82
#define UVC_GET_MAX                 0x83
#define UVC_GET_RES                 0x84
#define UVC_GET_LEN                 0x85
#define UVC_GET_INFO                0x86
#define UVC_GET_DEF                 0x87

#define UVC_VC_VIDEO_POWER_MODE_CONTROL  0x01
#define UVC_VS_PROBE_CONTROL             0x01
#define UVC_VS_COMMIT_CONTROL            0x02

#define UVC_STREAMING_CONTROL_LEN_15  48    /* UVC 1.5 Probe/Commit = 48 字节 */

/* ---- 视频流格式（BuildCfgHS/BuildCfgSS 的 Format 参数） ----
 * 单格式架构：一台相机只声明一种格式，bFormatIndex/bFrameIndex 恒为 1。 */
#define UVC_FMT_YUY2    0UL   /* VS_FORMAT_UNCOMPRESSED  (0x04) + VS_FRAME_UNCOMPRESSED  (0x05) */
#define UVC_FMT_MJPEG   1UL   /* VS_FORMAT_MJPEG         (0x06) + VS_FRAME_MJPEG         (0x07) */
#define UVC_FMT_H264    2UL   /* VS_FORMAT_FRAME_BASED   (0x10) + VS_FRAME_FRAME_BASED   (0x11)，guidFormat = H264 */
#define UVC_FMT_DUAL    3UL   /* 双格式兼容（VCAM_DESC.Format=3）：idx1=MJPEG + idx2=H.264，
                               * 同分辨率同帧率。MJPEG 在前保证不指定格式的应用默认取 idx1 即可出图。
                               * 由 BuildCfgDualHS/BuildCfgDualSS 生成，单格式构建函数不受影响。 */
#define UVC_FMT_NV12    4UL   /* VS_FORMAT_UNCOMPRESSED  (0x04) + VS_FRAME_UNCOMPRESSED  (0x05)，
                               * guidFormat = NV12（{3231564E-0000-0010-8000-00AA00389B71}），
                               * bBitsPerPixel = 12，帧缓冲上界 = W*H*3/2 */
#define UVC_FMT_H265    5UL   /* VS_FORMAT_FRAME_BASED   (0x10) + VS_FRAME_FRAME_BASED   (0x11)，
                               * guidFormat = H265（{35363248-0000-0010-8000-00AA00389B71}，
                               * 实测第三方 H.265 摄像头 Mediasubtype）；bBitsPerPixel = 12，
                               * 帧缓冲上界按 W*H*3/2（与实测 ImageSize 3110400@1080p 一致） */

/* ---- USB2.0 HS 设备描述符 (对齐 Legacy uvc_desc.h g_uvcDeviceDescriptor) ---- */
static const UCHAR g_UvcDeviceHS[18] = {
    0x12, 0x01, 0x00, 0x02, 0xEF, 0x02, 0x01, 0x40,
    0x10, 0xBB, 0x10, 0xCC, 0x00, 0x00, 0x01, 0x02,
    0x00, 0x01
};

/* ---- USB3.0 SS 设备描述符 (对齐 Legacy uvc_desc.h g_uvcDeviceDescriptorSS) ---- */
static const UCHAR g_UvcDeviceSS[18] = {
    0x12, 0x01, 0x00, 0x03, 0xEF, 0x02, 0x01, 0x09,
    0x10, 0xBB, 0x10, 0xCC, 0x00, 0x00, 0x01, 0x02,
    0x00, 0x01
};

/* ---- USB3.0 SS BOS ---- */
static const UCHAR g_UvcBosSS[24] = {
    0x07, 0x0F, 0x18, 0x00, 0x02,
    0x07, 0x10, 0x02, 0x02, 0x00, 0x00, 0x00,
    0x0A, 0x10, 0x03, 0x00, 0x0E, 0x00, 0x02, 0x0A, 0x20, 0x00
};

/* 生成 USB2.0 HS 配置描述符（单帧 W×H@Fps）。
 * Format 取值（UVC_FMT_*，见上）：
 *   UVC_FMT_YUY2 : VS Format Uncompressed(subtype 0x04, 27B) + Frame(subtype 0x05)，
 *                  dwMaxVideoFrameBufferSize = W*H*2。
 *   UVC_FMT_MJPEG: VS Format MJPEG(subtype 0x06, 11B) + Frame(subtype 0x07)，
 *                  dwMaxVideoFrameBufferSize = W*H（JPEG 压缩帧上界）。
 *   UVC_FMT_H264 : VS Format Frame-Based(subtype 0x10, 28B, guidFormat=H264)
 *                  + Frame(subtype 0x11)，dwBytesPerLine=0、bVariableSize=1，
 *                  压缩帧上界同按 W*H 计（H.264 单帧远小于此）。
 * 返回写入长度；buf 最小 256。
 * 帧宽高必须为偶数；默认值：1280×720@30。 */
static inline ULONG
BuildCfgHS(
    _Out_writes_bytes_(2048) UCHAR *buf,
    _In_ ULONG W, _In_ ULONG H, _In_ ULONG Fps,
    _In_ ULONG Format, _In_ ULONG UvcVer)
{
    const int mjpeg = (Format == UVC_FMT_MJPEG);
    const int h264  = (Format == UVC_FMT_H264);
    const int h265  = (Format == UVC_FMT_H265);
    const int nv12  = (Format == UVC_FMT_NV12);
    const int frameBased = (h264 || h265);   /* 帧基（Frame-Based）负载：H.264 / H.265 */
    ULONG frameInterval = (ULONG)(10000000ULL / Fps);   /* 100ns 单位 */
    /* 单帧缓冲上界：YUY2 = W*H*2；NV12 / H.265 = W*H*3/2；MJPEG / H.264 = W*H */
    ULONG frameBytes = nv12 ? (W * H * 3UL / 2UL)
                    : (h265 ? (W * H * 3UL / 2UL)
                            : ((mjpeg || h264) ? (W * H) : (W * H * 2UL)));
    ULONG bitRate8;
    const ULONG fmtLen = frameBased ? 28UL : (mjpeg ? 11UL : 27UL);
    if (frameBased) {
        /* H.264：按 ~0.125 bit/像素 估算目标码率（1080p30 ≈ 7.8 Mbps），
         * 钳到 [512kbps, 50Mbps]。用 64 位中间值防 4K@高帧率乘法溢出
         * （原 YUY2 分支 frameBytes*8*Fps 在 4K@60+ 也会溢出，一并按位钳制）。 */
        ULONGLONG br = ((ULONGLONG)W * (ULONGLONG)H * (ULONGLONG)Fps) / 8ULL;
        if (br < 512000ULL)   br = 512000ULL;
        if (br > 50000000ULL) br = 50000000ULL;
        bitRate8 = (ULONG)br;
    } else if (mjpeg) {
        bitRate8 = frameBytes * 8UL;
    } else {
        ULONGLONG br8 = (ULONGLONG)frameBytes * 8ULL * (ULONGLONG)Fps;
        bitRate8 = (br8 > 0xFFFFFFFFULL) ? 0xFFFFFFFFUL : (ULONG)br8;
    }
    /* 总长 = 9+8+68+9+9+13+fmtLen+30+6+7 = 159+fmtLen
     * (YUY2=186 / MJPEG=170 / H264=187) */
    ULONG totalLen = 159 + fmtLen;

    /* VS Frame (30 bytes, subtype 由 Format 决定：YUY2=0x05 / MJPEG=0x07 / H264=0x11) */
    UCHAR vsFrame1[30] = {
        0x1E, 0x24, frameBased ? 0x11 : (mjpeg ? 0x07 : 0x05), 0x01, 0x00, /* bLength=30, bType=24, bSubtype, bFrameIndex=1, bmCapabilities=0 */
        (UCHAR)(W & 0xFF), (UCHAR)(W >> 8),            /* wWidth */
        (UCHAR)(H & 0xFF), (UCHAR)(H >> 8),            /* wHeight */
        (UCHAR)(bitRate8 & 0xFF), (UCHAR)(bitRate8 >> 8),  /* dwMinBitRate */
        (UCHAR)(bitRate8 >> 16), (UCHAR)(bitRate8 >> 24),
        (UCHAR)(bitRate8 & 0xFF), (UCHAR)(bitRate8 >> 8),  /* dwMaxBitRate */
        (UCHAR)(bitRate8 >> 16), (UCHAR)(bitRate8 >> 24),
        (UCHAR)(frameBytes & 0xFF), (UCHAR)(frameBytes >> 8),    /* dwMaxVideoFrameBufferSize */
        (UCHAR)(frameBytes >> 16), (UCHAR)(frameBytes >> 24),
        (UCHAR)(frameInterval & 0xFF), (UCHAR)(frameInterval >> 8), /* dwDefaultFrameInterval */
        (UCHAR)(frameInterval >> 16), (UCHAR)(frameInterval >> 24),
        0x01, /* bFrameIntervalType = 1 (discrete) */
        (UCHAR)(frameInterval & 0xFF), (UCHAR)(frameInterval >> 8), /* dwFrameInterval[0] */
        (UCHAR)(frameInterval >> 16), (UCHAR)(frameInterval >> 24),
    };
    if (frameBased) {
        /* 帧基帧描述符（VS_FRAME_FRAME_BASED, subtype 0x11）与未压缩帧描述符
         * 同为 30 字节，但字段顺序不同（UVC 1.5 Table 3-13）：
         *   YUY2/MJPEG : [17..20] dwMaxVideoFrameBufferSize
         *                [21..24] dwDefaultFrameInterval  [25] bFrameIntervalType
         *                [26..29] dwFrameInterval[0]
         *   FrameBased : [17..20] dwDefaultFrameInterval   [21] bFrameIntervalType
         *                [22..25] dwBytesPerLine(=0)       [26..29] dwFrameInterval[0]
         * 即把 dwDefaultFrameInterval 前移 4 字节，原区间让给 dwBytesPerLine。 */
        UCHAR fi[4];
        fi[0] = vsFrame1[21]; fi[1] = vsFrame1[22];
        fi[2] = vsFrame1[23]; fi[3] = vsFrame1[24];
        vsFrame1[17] = fi[0]; vsFrame1[18] = fi[1];
        vsFrame1[19] = fi[2]; vsFrame1[20] = fi[3];
        vsFrame1[21] = 0x01;          /* bFrameIntervalType = 1 (discrete) */
        vsFrame1[22] = 0x00;          /* dwBytesPerLine = 0（H.264 无行对齐概念） */
        vsFrame1[23] = 0x00;
        vsFrame1[24] = 0x00;
        vsFrame1[25] = 0x00;
        /* vsFrame1[26..29] dwFrameInterval[0] 已就位，保持不变 */
    }

    memset(buf, 0, 256);
    ULONG p = 0;
#define PUT(b) buf[p++] = (UCHAR)(b)
#define PUT_W(v) do { PUT((v) & 0xFF); PUT(((v) >> 8) & 0xFF); } while(0)
#define PUT_DW(v) do { PUT_W((v) & 0xFFFF); PUT_W(((v) >> 16) & 0xFFFF); } while(0)
#define PUT_BYTES(src, n) memcpy(buf + p, (src), (n)); p += (n)

    /* CFG 9 */
    PUT(9); PUT(2); PUT_W(totalLen); PUT(2); PUT(1); PUT(0); PUT(0x80); PUT(0xFA);
    /* IAD 8 : ifc0..1, class=0x0E Video, subclass=0x03 I/V streaming, proto=0 */
    PUT(8); PUT(0x0B); PUT(0); PUT(2); PUT(0x0E); PUT(0x03); PUT(0x00); PUT(0x00);

    /* VC alt0 Std ifc 9 : ifc 0 alt0, 1 EP, CC=0x0E Video, SC=0x01 VC, proto=0 */
    PUT(9); PUT(4); PUT(0); PUT(0); PUT(1); PUT(0x0E); PUT(0x01); PUT(0x00); PUT(0x00);
    /* VC Header 13 (CS_VC_IFACE_HDR subtype=1)
     * bcdUVC = UvcVer（0 → 1.50(0x0150)，与旧行为一致）,
     * wTotalLength=13+18+12+9=52(0x0034), dwClockFrequency=30MHz (0x01C9C380), bInCollection=1, baInterfaceNr[0]=1 */
    PUT(13); PUT(0x24); PUT(0x01);
    PUT_W(UvcVer ? UvcVer : 0x0150UL);   /* bcdUVC（小端：低字节在前） */
    PUT(0x34); PUT(0x00);
    PUT(0x80); PUT(0xC3); PUT(0xC9); PUT(0x01);
    PUT(1); PUT(1);
    /* Camera Terminal (18, subtype=Input Terminal(0x02), wTerminalType=Camera(0x0201))
     * 严格对齐 Legacy uvc_desc.h: iTerminal=0x00（无字符串）*/
    PUT(0x12); PUT(0x24); PUT(0x02); PUT(0x01); PUT(0x01); PUT(0x02);
    PUT(0x00); PUT(0x00); PUT(0x00); PUT(0x00); PUT(0x00); PUT(0x00);
    PUT(0x00); PUT(0x00); PUT(0x03); PUT(0x00); PUT(0x00); PUT(0x00);
    /* Processing Unit (12, subtype=0x05)
     * 严格对齐 Legacy: bmControls=0x7B02(0x02,0x7B), bProcessingDelay=0x17, bmFormat=0x00,0x00 */
    PUT(0x0C); PUT(0x24); PUT(0x05); PUT(0x02); PUT(0x01); PUT(0x00); PUT(0x00);
    PUT(0x02); PUT(0x7B); PUT(0x17); PUT(0x00); PUT(0x00);
    /* Output Terminal (9, subtype=0x03(Output), bUnitID=0x03, bSourceID=0x02, wTerminalType=0x0101(TT_STREAMING), bControlSize=0, baControls... 0 */
    PUT(9); PUT(0x24); PUT(0x03); PUT(0x03); PUT(0x01); PUT(0x01); PUT(0x00); PUT(0x02); PUT(0x00);
    /* VC Status Interrupt EP 0x83 (7 bytes) —— driver 对 EP(addr=0x83|0x03) 必须返回 0 字节 SUCCESS */
    PUT(7); PUT(5); PUT(0x83); PUT(3); PUT(0x10); PUT(0x00); PUT(0x01);

    /* VS alt0 Std ifc 9 (0 EP): ifc=1 alt=0, 0 EPs, 0x0E/0x02 VideoStreaming */
    PUT(9); PUT(4); PUT(1); PUT(0); PUT(0); PUT(0x0E); PUT(0x02); PUT(0x00); PUT(0x00);

    /* VS alt1 Std ifc 9 (1 EP): same ifc=1 alt=1, 1 ISO IN EP */
    PUT(9); PUT(4); PUT(1); PUT(1); PUT(1); PUT(0x0E); PUT(0x02); PUT(0x00); PUT(0x00);
    /* VS Input Header 13 (subtype=0x01, bNumFormats=1, wTotalLength=13+fmtLen+30)
     * YUY2: 70=0x46（对齐 Legacy uvc_desc.h）；MJPEG: 54=0x36；H264: 71=0x47 */
    PUT(13); PUT(0x24); PUT(0x01); PUT(0x01);
    PUT_W(13 + fmtLen + 30);
    PUT(0x82); PUT(0x01); PUT(0x03); PUT(0x01); PUT(0x01); PUT(0x00); PUT(0x00);
    if (frameBased) {
        /* VS Format Frame-Based (28 bytes, subtype=0x10；UVC 1.5 Table 3-11)
         *   [0]      bLength  = 0x1C
         *   [1]      bType    = 0x24 (CS_INTERFACE)
         *   [2]      subtype  = 0x10 (VS_FORMAT_FRAME_BASED)
         *   [3]      bFormatIndex = 1
         *   [4]      bNumFrameDescriptors = 1
         *   [5..20]  guidFormat = H264 {34363248-0000-0010-8000-00AA00389B71}
         *            线序（GUID 前三段小端）: 48 32 36 34 00 00 10 00
         *                                    80 00 00 AA 00 38 9B 71
         *   [21]     bBitsPerPixel = 16
         *   [22]     bDefaultFrameIndex = 1
         *   [23..24] bAspectRatioX / bAspectRatioY
         *   [25]     bmInterlaceFlags = 0
         *   [26]     bCopyProtect = 0
         *   [27]     bVariableSize = 1（H.264 每帧长度可变，必须为 1）
         */
        ULONG a = W, b = H, t, ax, ay;
        while (b != 0) { t = a % b; a = b; b = t; }   /* a = gcd(W,H) */
        ax = (a != 0) ? (W / a) : 16;
        ay = (a != 0) ? (H / a) : 9;
        if (ax == 0 || ay == 0 || ax > 255 || ay > 255) { ax = 16; ay = 9; }
        PUT(0x1C); PUT(0x24); PUT(0x10); PUT(0x01); PUT(0x01);
        PUT(0x48); PUT(0x32); PUT(0x36); PUT(h265 ? 0x35 : 0x34);   /* 'H264' / 'H265' */
        PUT(0x00); PUT(0x00); PUT(0x10); PUT(0x00);
        PUT(0x80); PUT(0x00); PUT(0x00); PUT(0xAA);
        PUT(0x00); PUT(0x38); PUT(0x9B); PUT(0x71);
        PUT(h265 ? 0x0C : 0x10);   /* bBitsPerPixel：H.264=16 / H.265=12（实测第三方） */
        PUT(0x01);            /* bDefaultFrameIndex = 1 */
        PUT(ax); PUT(ay);
        PUT(0x00);            /* bmInterlaceFlags */
        PUT(0x00);            /* bCopyProtect */
        PUT(0x01);            /* bVariableSize = 1 */
    } else if (mjpeg) {
        /* VS Format MJPEG (11 bytes, subtype=0x06)
         * 字节序完全对齐 VNewCam uvc_desc_dyn.c（NET 引擎 usbip-win →
         * 同一个 usbvideo 解析器实测通过的字节流）：
         *   [0..3] bLength=0x0B / bType=0x24 / subtype=0x06 / bFormatIndex=1
         *   [4]    bmFlags=0x01 (bit0 FixedSizeSamples)
         *   [5..10] 0x00 0x01 arx ary 0x00 0x00（VNC 原样：usbvideo 不校验
         *          bNumFrameDescriptors，实测 11 字节 stride 可解析，
         *          Code 10 复现版为 01 ax ay 00 —— 已证伪） */
        ULONG a = W, b = H, t, ax, ay;
        while (b != 0) { t = a % b; a = b; b = t; }   /* a = gcd(W,H) */
        ax = (a != 0) ? (W / a) : 16;
        ay = (a != 0) ? (H / a) : 9;
        if (ax == 0 || ay == 0 || ax > 255 || ay > 255) { ax = 16; ay = 9; }
        PUT(0x0B); PUT(0x24); PUT(0x06); PUT(0x01);
        PUT(0x01);              /* bmFlags: bit0 FixedSizeSamples */
        PUT(0x00);              /* VNC 实测字节 */
        PUT(0x01);
        PUT(ax); PUT(ay);
        PUT(0x00); PUT(0x00);
    } else if (nv12) {
        /* VS Format Uncompressed (27 bytes subtype=0x04)，guidFormat = NV12
         * {3231564E-0000-0010-8000-00AA00389B71} = 'NV12'（半平面 4:2:0）。
         * 字节布局与下方 YUY2 分支完全一致，仅换 GUID 与 bBitsPerPixel = 12。 */
        ULONG a = W, b = H, t, ax, ay;
        while (b != 0) { t = a % b; a = b; b = t; }   /* a = gcd(W,H) */
        ax = (a != 0) ? (W / a) : 16;
        ay = (a != 0) ? (H / a) : 9;
        if (ax == 0 || ay == 0 || ax > 255 || ay > 255) { ax = 16; ay = 9; }
        PUT(0x1B); PUT(0x24); PUT(0x04); PUT(0x01); PUT(0x01);
        PUT(0x4E); PUT(0x56); PUT(0x31); PUT(0x32);   /* 'NV12' */
        PUT(0x00); PUT(0x00); PUT(0x10); PUT(0x00); PUT(0x80); PUT(0x00); PUT(0x00);
        PUT(0xAA); PUT(0x00); PUT(0x38); PUT(0x9B); PUT(0x71);
        PUT(0x0C);            /* bBitsPerPixel = 12（4:2:0 半平面） */
        PUT(0x01);            /* bDefaultFrameIndex = 1 */
        PUT(ax); PUT(ay);
        PUT(0x00);            /* bmInterlaceFlags */
        PUT(0x00);            /* bCopyProtect */
    } else {
    /* VS Format Uncompressed (27 bytes subtype=0x04)
     * 严格对齐 Legacy uvc_desc.h L213-216 的精确 27 字节序列。
     * 原代码多写了 1 字节 (wDefaultFrameIndex hi=0x00) 导致 VS Frame 起始偏移错位 1，
     * usbccgp 看到后续描述符全部错位 → 判定 ConfigDesc 损坏 → 跳过 Interface#1 解析 */
    PUT(0x1B); PUT(0x24); PUT(0x04); PUT(0x01); PUT(0x01);
    PUT('Y'); PUT('U'); PUT('Y'); PUT('2');
    PUT(0x00); PUT(0x00); PUT(0x10); PUT(0x00); PUT(0x80); PUT(0x00); PUT(0x00);
    PUT(0xAA); PUT(0x00); PUT(0x38); PUT(0x9B); PUT(0x71);
    PUT(0x10); PUT(0x01); PUT(0x10); PUT(0x09); PUT(0x00); PUT(0x00);
    /* 精确 27 字节: 5+16+6 = 27，最后 6 字节 = bBitsPerPixel + 默认帧 + 宽高比 + 交错标志 */
    }
    /* VS Frame1 30 bytes */
    PUT_BYTES(vsFrame1, 30);
    /* VS Color Matching 6 */
    PUT(6); PUT(0x24); PUT(0x0D); PUT(0x01); PUT(0x01); PUT(0x04);
    /* VS ISO IN EP 7 (0x82, ISOCHRONOUS type 0x05, HS wMaxPacketSize=0x1400=5120, bInterval=1) */
    PUT(7); PUT(5); PUT(0x82); PUT(0x05); PUT(0x00); PUT(0x14); PUT(0x01);

#undef PUT
#undef PUT_W
#undef PUT_DW
#undef PUT_BYTES
    return p;
}

/* 生成 USB3.0 SS 配置描述符：
 * 与 HS 几乎相同；在 VC 中断 EP / VS ISO EP 后各追加 SS EP Companion 6B。
 * ISO EP wMaxPacketSize 改 0x0400 (1024B)，ISO SS Companion bMaxBurst=2,
 * wBytesPerInterval=0xF000(61440)。中断 SS Companion bMaxBurst=0,
 * wBytesPerInterval=16。
 * UVC_FMT_YUY2 : YUY2 描述符（HS 186B → SS 198B）
 * UVC_FMT_MJPEG: MJPEG 描述符（HS 170B → SS 182B）
 * UVC_FMT_H264 : H.264 帧基描述符（HS 187B → SS 199B）
 */
static inline ULONG
BuildCfgSS(UCHAR *buf, ULONG W, ULONG H, ULONG Fps, ULONG Format, ULONG UvcVer)
{
    /* 先拿 HS 的版本，再在两处插入 SS EP Companion。
     * BuildCfgHS 输出布局（fmtLen = 按 Format：H264=28 / MJPEG=11 / YUY2=27）：
     *   0..8 CFG / 9..16 IAD
     *   17..25 VC Std / 26..38 VC Hdr / 39..56 CT / 57..68 PU / 69..77 OT
     *   78..84 Int EP (7)     <-- 后插 Int SS Companion
     *   85..93 VS alt0 / 94..102 VS alt1
     *   103..115 VS Hdr (13)
     *   116..115+fmtLen VS Fmt (fmtLen)
     *   116+fmtLen..145+fmtLen VS Frame (30)
     *   146+fmtLen..151+fmtLen Color (6)
     *   152+fmtLen..158+fmtLen ISO EP (7)  <-- 后插 ISO SS Companion
     *   总长 = 159+fmtLen (YUY2=186 / MJPEG=170 / H264=187)；SS = HS+12 (198/182/199)
     */
    const ULONG fmtLen = ((Format == UVC_FMT_H264) || (Format == UVC_FMT_H265)) ? 28UL
                       : ((Format == UVC_FMT_MJPEG) ? 11UL : 27UL);
    const ULONG totalLenSS = 159 + fmtLen + 12;
    const ULONG offIsoEp = 152 + fmtLen;   /* ISO EP 在 HS tmp 内的起始偏移 */

    UCHAR tmp[256];
    ULONG hsLen = BuildCfgHS(tmp, W, H, Fps, Format, UvcVer);
    (void)hsLen;

    memset(buf, 0, 256);
    ULONG p = 0;
#define PUT(b) buf[p++] = (UCHAR)(b)
#define PUT_W(v) do { PUT((v) & 0xFF); PUT(((v) >> 8) & 0xFF); } while(0)
#define PUT_DW(v) do { PUT_W((v) & 0xFFFF); PUT_W(((v) >> 16) & 0xFFFF); } while(0)
#define PUT_BYTES(src, n) memcpy(buf + p, (src), (n)); p += (n)

    /* CFG + IAD + VC Std/Hdr/CT/PU/OT = 0..77 (78B) */
    PUT_BYTES(tmp, 78);
    buf[2] = (UCHAR)(totalLenSS & 0xFF);   /* 修正 wTotalLength */
    buf[3] = (UCHAR)((totalLenSS >> 8) & 0xFF);
    /* Int EP 7 */
    PUT_BYTES(tmp + 78, 7);
    /* SS EP Companion for INT (6) */
    PUT(6); PUT(0x30); PUT(0x00); PUT(0x00); PUT(0x10); PUT(0x00);

    /* VS alt0 9 + VS alt1 9 = 18 */
    PUT_BYTES(tmp + 85, 18);
    /* VS Hdr + Fmt + Frame + Color = 13+fmtLen+30+6 (YUY2=76 / MJPEG=60 / H264=77) */
    PUT_BYTES(tmp + 103, 13 + fmtLen + 30 + 6);
    /* ISO EP 7 (SS: wMaxPacketSize=0x0400 -> bytes 5,6 = 0x00,0x04) */
    UCHAR isoEp[7];
    memcpy(isoEp, tmp + offIsoEp, 7);
    isoEp[4] = 0x00; isoEp[5] = 0x04;   /* wMaxPacketSize = 0x0400 */
    PUT_BYTES(isoEp, 7);
    /* SS EP Companion for ISO (6): bMaxBurst=2, bmAttributes=0, wBytesPerInterval=0xF000(61440)
     * 1.0.18.102 FIX: 原值 0x6000(24576) 错误！
     *   Legacy uvc_desc.h L329-331 定义: wBytesPerInterval=0x00,0xF0 (LE = 0xF000 = 61440)。
     *   4K 30fps 需求 = 3840*2160*2*30 = 497,664,000 B/s，总线每 125us 帧区间
     *   上限 = wBytesPerInterval × 8000 = 24576 × 8000 = 196,608,000 ≪ 497M，
     *   usbvideo 在 SS endpoint bandwidth check 阶段判定"带宽不足" →
     *   GraphEdit / Camera App 严格校验失败（Renderer Pin connect 返回 VFW_E_NO_TRANSPORT → 黑屏），
     *   但 ffmpeg 因为使用自己的 DShow pull filter graph 忽略带宽校验 → 正常出图。
     *   正确值: 0xF000 × 8000 = 491,520,000 B/s ≈ 刚好容纳 4K 30fps YUY2。 */
    PUT(6); PUT(0x30); PUT(0x02); PUT(0x00); PUT(0x00); PUT(0xF0);

#undef PUT
#undef PUT_W
#undef PUT_DW
#undef PUT_BYTES
    return p;
}

/* ---- 双格式槽位：idx1 = 兼容格式、idx2 = 压缩格式 ----
 *
 * 布局（HS）：
 *   CFG9+IAD8 / VC alt0 9 / VC Hdr13 / CT18 / PU12 / OT9 / IntEP7        (=85)
 *   + VS alt0 9 + alt1 9                                                 (=18, 累 103)
 *   + VS Input Header 13（bNumFormats=2，wTotalLength = 13+len1+len2）
 *   + 格式1（Format 描述符 + Frame 30B，bFormatIndex=1）
 *   + 格式2（Format 描述符 + Frame 30B，bFormatIndex=2）
 *   + Color6 + ISO EP7
 *   总长 = 129 + len1 + len2；SS = HS + 12（两处 EP Companion）。
 *
 * len = UvcFmtDescLen + 30（27→YUY2/NV12、11→MJPEG、28→H.264/H.265）。
 * 历史布局 idx1=MJPEG + idx2=H.264（228/240B）与新增的 idx1=NV12 +
 * idx2=H.264 / H.265（244/256B）都走这里；各路的描述符字节与 BuildCfgHS
 * 里已验证过的同名版本逐字节一致，只是 bFormatIndex 分别置 1 / 2。
 * 帧缓冲上界与 dwMaxBitRate 的估算口径也与 BuildCfgHS 完全一致。 */

/* 单路 Format 描述符长度（不含后面的 30B Frame 描述符） */
static inline ULONG
UvcFmtDescLen(_In_ ULONG f)
{
    return ((f == UVC_FMT_H264) || (f == UVC_FMT_H265)) ? 28UL
         : ((f == UVC_FMT_MJPEG) ? 11UL : 27UL);
}

/* 单帧缓冲上界：YUY2 = W*H*2；NV12 / H.265 = W*H*3/2；MJPEG / H.264 = W*H */
static inline ULONG
UvcFrameBytesOf(_In_ ULONG f, _In_ ULONG W, _In_ ULONG H)
{
    if (f == UVC_FMT_YUY2) return W * H * 2UL;
    if (f == UVC_FMT_NV12) return W * H * 3UL / 2UL;
    if (f == UVC_FMT_H265) return W * H * 3UL / 2UL;
    return W * H;
}

/* dwMaxBitRate 估算（与 BuildCfgHS 同一套口径） */
static inline ULONG
UvcBitRateOf(_In_ ULONG f, _In_ ULONG W, _In_ ULONG H, _In_ ULONG Fps,
             _In_ ULONG frameBytes)
{
    if ((f == UVC_FMT_H264) || (f == UVC_FMT_H265)) {
        ULONGLONG br = ((ULONGLONG)W * (ULONGLONG)H * (ULONGLONG)Fps) / 8ULL;
        if (br < 512000ULL)   br = 512000ULL;
        if (br > 50000000ULL) br = 50000000ULL;
        return (ULONG)br;
    }
    if (f == UVC_FMT_MJPEG)
        return frameBytes * 8UL;
    {
        ULONGLONG br8 = (ULONGLONG)frameBytes * 8ULL * (ULONGLONG)Fps;
        return (br8 > 0xFFFFFFFFULL) ? 0xFFFFFFFFUL : (ULONG)br8;
    }
}

/* 写一路 "VS Format 描述符 + VS Frame 描述符"（bFormatIndex 由调用方指定）。
 * 各格式的字节序列与 BuildCfgHS 中对应分支逐字节相同。 */
static inline void
VBusPutFormatBlock(
    _Out_writes_bytes_(2048) UCHAR *buf, _Inout_ ULONG *pIn,
    _In_ ULONG f, _In_ ULONG W, _In_ ULONG H,
    _In_ ULONG frameBytes, _In_ ULONG bitRate,
    _In_ ULONG frameInterval, _In_ UCHAR formatIndex)
{
    ULONG a = W, b = H, t, ax, ay;
    while (b != 0) { t = a % b; a = b; b = t; }   /* a = gcd(W,H) */
    ax = (a != 0) ? (W / a) : 16;
    ay = (a != 0) ? (H / a) : 9;
    if (ax == 0 || ay == 0 || ax > 255 || ay > 255) { ax = 16; ay = 9; }

    UCHAR d[28];
    ULONG n = 0;
    if ((f == UVC_FMT_H264) || (f == UVC_FMT_H265)) {
        /* VS_FORMAT_FRAME_BASED (0x10, 28B)，guidFormat = H264 / H265（UVC 1.5 Table 3-11） */
        const int h265 = (f == UVC_FMT_H265);
        d[0] = 0x1C; d[1] = 0x24; d[2] = 0x10; d[3] = formatIndex; d[4] = 0x01;
        d[5] = 0x48; d[6] = 0x32; d[7] = 0x36; d[8] = (UCHAR)(h265 ? 0x35 : 0x34);
        d[9] = 0x00; d[10] = 0x00; d[11] = 0x10; d[12] = 0x00;
        d[13] = 0x80; d[14] = 0x00; d[15] = 0x00; d[16] = 0xAA;
        d[17] = 0x00; d[18] = 0x38; d[19] = 0x9B; d[20] = 0x71;
        d[21] = (UCHAR)(h265 ? 0x0C : 0x10);   /* bBitsPerPixel：H.264=16 / H.265=12 */
        d[22] = 0x01;                          /* bDefaultFrameIndex */
        d[23] = (UCHAR)ax; d[24] = (UCHAR)ay;
        d[25] = 0x00;                          /* bmInterlaceFlags */
        d[26] = 0x00;                          /* bCopyProtect */
        d[27] = 0x01;                          /* bVariableSize = 1 */
        n = 28;
    } else if (f == UVC_FMT_MJPEG) {
        /* VS_FORMAT_MJPEG (0x06, 11B)，字节与 BuildCfgHS 的 MJPEG 分支一致 */
        d[0] = 0x0B; d[1] = 0x24; d[2] = 0x06; d[3] = formatIndex;
        d[4] = 0x01; d[5] = 0x00; d[6] = 0x01;
        d[7] = (UCHAR)ax; d[8] = (UCHAR)ay;
        d[9] = 0x00; d[10] = 0x00;
        n = 11;
    } else {
        /* VS_FORMAT_UNCOMPRESSED (0x04, 27B)：YUY2 / NV12 只差 GUID 与 bBitsPerPixel */
        const int nv12 = (f == UVC_FMT_NV12);
        d[0] = 0x1B; d[1] = 0x24; d[2] = 0x04; d[3] = formatIndex; d[4] = 0x01;
        d[5]  = (UCHAR)(nv12 ? 0x4E : 'Y');
        d[6]  = (UCHAR)(nv12 ? 0x56 : 'U');
        d[7]  = (UCHAR)(nv12 ? 0x31 : 'Y');
        d[8]  = (UCHAR)(nv12 ? 0x32 : '2');
        d[9]  = 0x00; d[10] = 0x00; d[11] = 0x10; d[12] = 0x00;
        d[13] = 0x80; d[14] = 0x00; d[15] = 0x00;
        d[16] = 0xAA; d[17] = 0x00; d[18] = 0x38; d[19] = 0x9B; d[20] = 0x71;
        if (nv12) {
            d[21] = 0x0C;                          /* bBitsPerPixel = 12（4:2:0 半平面） */
            d[22] = 0x01;                          /* bDefaultFrameIndex */
            d[23] = (UCHAR)ax; d[24] = (UCHAR)ay;
            d[25] = 0x00; d[26] = 0x00;
        } else {
            /* YUY2 沿用 BuildCfgHS 的精确 6 字节尾：bpp/默认帧/宽高比/交错 */
            d[21] = 0x10; d[22] = 0x01; d[23] = 0x10; d[24] = 0x09;
            d[25] = 0x00; d[26] = 0x00;
        }
        n = 27;
    }

    /* VS Frame 描述符 30B（subtype：未压缩 0x05 / MJPEG 0x07 / 帧基 0x11） */
    {
        const int frameBased = (f == UVC_FMT_H264) || (f == UVC_FMT_H265);
        UCHAR fr[30] = {
            0x1E, 0x24,
            (UCHAR)(frameBased ? 0x11 : ((f == UVC_FMT_MJPEG) ? 0x07 : 0x05)),
            0x01, 0x00,
            (UCHAR)(W & 0xFF), (UCHAR)(W >> 8),
            (UCHAR)(H & 0xFF), (UCHAR)(H >> 8),
            (UCHAR)(bitRate & 0xFF), (UCHAR)(bitRate >> 8),
            (UCHAR)(bitRate >> 16), (UCHAR)(bitRate >> 24),
            (UCHAR)(bitRate & 0xFF), (UCHAR)(bitRate >> 8),
            (UCHAR)(bitRate >> 16), (UCHAR)(bitRate >> 24),
            (UCHAR)(frameBytes & 0xFF), (UCHAR)(frameBytes >> 8),
            (UCHAR)(frameBytes >> 16), (UCHAR)(frameBytes >> 24),
            (UCHAR)(frameInterval & 0xFF), (UCHAR)(frameInterval >> 8),
            (UCHAR)(frameInterval >> 16), (UCHAR)(frameInterval >> 24),
            0x01,   /* bFrameIntervalType = 1 (discrete) */
            (UCHAR)(frameInterval & 0xFF), (UCHAR)(frameInterval >> 8),
            (UCHAR)(frameInterval >> 16), (UCHAR)(frameInterval >> 24),
        };
        if (frameBased) {
            /* 帧基帧描述符字段重排（UVC 1.5 Table 3-13）：dwDefaultFrameInterval
             * 从 [21..24] 前移到 [17..20]，原区间让给 bFrameIntervalType
             * + dwBytesPerLine(=0)。 */
            UCHAR fi[4] = { fr[21], fr[22], fr[23], fr[24] };
            fr[17] = fi[0]; fr[18] = fi[1]; fr[19] = fi[2]; fr[20] = fi[3];
            fr[21] = 0x01; fr[22] = 0x00; fr[23] = 0x00; fr[24] = 0x00; fr[25] = 0x00;
        }
        ULONG p = *pIn;
#define PUT_BYTES(src, cnt) memcpy(buf + p, (src), (cnt)); p += (cnt)
        PUT_BYTES(d, n);
        PUT_BYTES(fr, 30);
#undef PUT_BYTES
        *pIn = p;
    }
}

static inline ULONG
BuildCfgDualHS(
    _Out_writes_bytes_(2048) UCHAR *buf,
    _In_ ULONG W, _In_ ULONG H, _In_ ULONG Fps,
    _In_ ULONG Fmt1, _In_ ULONG Fmt2, _In_ ULONG UvcVer)
{
    const ULONG frameInterval = (ULONG)(10000000ULL / Fps);
    const ULONG fb1 = UvcFrameBytesOf(Fmt1, W, H);
    const ULONG fb2 = UvcFrameBytesOf(Fmt2, W, H);
    const ULONG br1 = UvcBitRateOf(Fmt1, W, H, Fps, fb1);
    const ULONG br2 = UvcBitRateOf(Fmt2, W, H, Fps, fb2);
    const ULONG len1 = UvcFmtDescLen(Fmt1) + 30UL;
    const ULONG len2 = UvcFmtDescLen(Fmt2) + 30UL;
    const ULONG totalLen = 129UL + len1 + len2;

    memset(buf, 0, totalLen);
    ULONG p = 0;
#define PUT(b) buf[p++] = (UCHAR)(b)
#define PUT_W(v) do { PUT((v) & 0xFF); PUT(((v) >> 8) & 0xFF); } while(0)

    /* CFG 9 (wTotalLength = 129 + len1 + len2) */
    PUT(9); PUT(2); PUT_W(totalLen); PUT(2); PUT(1); PUT(0); PUT(0x80); PUT(0xFA);
    /* IAD 8 */
    PUT(8); PUT(0x0B); PUT(0); PUT(2); PUT(0x0E); PUT(0x03); PUT(0x00); PUT(0x00);
    /* VC alt0 Std ifc 9 */
    PUT(9); PUT(4); PUT(0); PUT(0); PUT(1); PUT(0x0E); PUT(0x01); PUT(0x00); PUT(0x00);
    /* VC Header 13（bcdUVC = UvcVer，0 → 1.50） */
    PUT(13); PUT(0x24); PUT(0x01);
    PUT_W(UvcVer ? UvcVer : 0x0150UL); PUT(0x34); PUT(0x00);
    PUT(0x80); PUT(0xC3); PUT(0xC9); PUT(0x01);
    PUT(1); PUT(1);
    /* Camera Terminal 18 */
    PUT(0x12); PUT(0x24); PUT(0x02); PUT(0x01); PUT(0x01); PUT(0x02);
    PUT(0x00); PUT(0x00); PUT(0x00); PUT(0x00); PUT(0x00); PUT(0x00);
    PUT(0x00); PUT(0x00); PUT(0x03); PUT(0x00); PUT(0x00); PUT(0x00);
    /* Processing Unit 12 */
    PUT(0x0C); PUT(0x24); PUT(0x05); PUT(0x02); PUT(0x01); PUT(0x00); PUT(0x00);
    PUT(0x02); PUT(0x7B); PUT(0x17); PUT(0x00); PUT(0x00);
    /* Output Terminal 9 */
    PUT(9); PUT(0x24); PUT(0x03); PUT(0x03); PUT(0x01); PUT(0x01); PUT(0x00); PUT(0x02); PUT(0x00);
    /* VC Status Int EP 0x83 */
    PUT(7); PUT(5); PUT(0x83); PUT(3); PUT(0x10); PUT(0x00); PUT(0x01);
    /* VS alt0 9 (0 EP) */
    PUT(9); PUT(4); PUT(1); PUT(0); PUT(0); PUT(0x0E); PUT(0x02); PUT(0x00); PUT(0x00);
    /* VS alt1 9 (1 ISO EP) */
    PUT(9); PUT(4); PUT(1); PUT(1); PUT(1); PUT(0x0E); PUT(0x02); PUT(0x00); PUT(0x00);
    /* VS Input Header 13：bNumFormats=2, wTotalLength = 13+len1+len2 */
    PUT(13); PUT(0x24); PUT(0x01); PUT(0x02);
    PUT_W(13UL + len1 + len2);
    PUT(0x82); PUT(0x01); PUT(0x03); PUT(0x01); PUT(0x01); PUT(0x00); PUT(0x00);

    /* 两路都写进描述符【供主机协商】，应用按自身解码能力挑其中一路：
     *   idx1 = Fmt1（枚举时排在最前、也是"取默认那一路"时的取值）
     *   idx2 = Fmt2
     * 顺序由调用方（vcam_camera.c 的 fmt / fmt2）决定，这里只按 bFormatIndex 1/2 写。
     * 本库不替应用选择，也不对"某应用会选哪一路"下断言。 */
    VBusPutFormatBlock(buf, &p, Fmt1, W, H, fb1, br1, frameInterval, 1);
    VBusPutFormatBlock(buf, &p, Fmt2, W, H, fb2, br2, frameInterval, 2);

    /* VS Color Matching 6 */
    PUT(6); PUT(0x24); PUT(0x0D); PUT(0x01); PUT(0x01); PUT(0x04);
    /* VS ISO IN EP 7 (0x82, HS wMaxPacketSize=0x1400, bInterval=1) */
    PUT(7); PUT(5); PUT(0x82); PUT(0x05); PUT(0x00); PUT(0x14); PUT(0x01);

#undef PUT
#undef PUT_W
    return p;   /* 129 + len1 + len2 */
}

/* USB3.0 SS 双格式版：在 HS 布局上补 2 处 SS EP Companion（IntEP / ISO EP），
 * ISO EP wMaxPacketSize 改 0x0400，总长 = HS 总长 + 12。 */
static inline ULONG
BuildCfgDualSS(
    _Out_writes_bytes_(2048) UCHAR *buf,
    _In_ ULONG W, _In_ ULONG H, _In_ ULONG Fps,
    _In_ ULONG Fmt1, _In_ ULONG Fmt2, _In_ ULONG UvcVer)
{
    /* BuildCfgDualHS 布局（len = UvcFmtDescLen+30）：
     *   0..85        CFG+IAD+VC+IntEP (85)
     *   85..103      VS alt0 + alt1 (18)
     *   103..116     VS Hdr (13)
     *   116..116+len1+len2   两路 Format+Frame
     *   再往后 Color6 + ISO EP7
     *   HS 总长 = 129+len1+len2 → SS = +12 */
    const ULONG len1 = UvcFmtDescLen(Fmt1) + 30UL;
    const ULONG len2 = UvcFmtDescLen(Fmt2) + 30UL;
    const ULONG hsLen = 129UL + len1 + len2;
    const ULONG totalLenSS = hsLen + 12UL;
    const ULONG offIsoEp = hsLen - 7UL;      /* ISO EP 在 HS tmp 内的起始偏移 */

    UCHAR tmp[512];
    BuildCfgDualHS(tmp, W, H, Fps, Fmt1, Fmt2, UvcVer);

    memset(buf, 0, totalLenSS + 8);
    ULONG p = 0;
#define PUT(b) buf[p++] = (UCHAR)(b)
#define PUT_BYTES(src, n) memcpy(buf + p, (src), (n)); p += (n)

    PUT_BYTES(tmp, 85);                       /* CFG..IntEP */
    buf[2] = (UCHAR)(totalLenSS & 0xFF);      /* 修正 wTotalLength */
    buf[3] = (UCHAR)((totalLenSS >> 8) & 0xFF);
    /* SS EP Companion for INT (6) */
    PUT(6); PUT(0x30); PUT(0x00); PUT(0x00); PUT(0x10); PUT(0x00);
    PUT_BYTES(tmp + 85, 18);                  /* VS alt0/1 */
    PUT_BYTES(tmp + 103, 13UL + len1 + len2 + 6UL);   /* VS Hdr..Color */
    /* ISO EP (SS: wMaxPacketSize=0x0400) */
    {
        UCHAR isoEp[7];
        memcpy(isoEp, tmp + offIsoEp, 7);
        isoEp[4] = 0x00; isoEp[5] = 0x04;
        PUT_BYTES(isoEp, 7);
    }
    /* SS EP Companion for ISO (6) */
    PUT(6); PUT(0x30); PUT(0x02); PUT(0x00); PUT(0x00); PUT(0xF0);

#undef PUT
#undef PUT_BYTES
    return p;   /* hsLen + 12 */
}

/* 填 Probe/Commit 48 字节结构 (UVC 1.5) */
static inline void
FillProbeCommit48(
    _Out_writes_bytes_(48) UCHAR *buf,
    _In_ ULONG W, _In_ ULONG H, _In_ ULONG Fps,
    _In_ ULONG payloadTransfer)
{
    ULONG frameBytes = W * H * 2UL;
    ULONG frameInterval = (ULONG)(10000000ULL / Fps);
    memset(buf, 0, 48);
    buf[0] = 0x00; buf[1] = 0x01;           /* bmHint = 1 */
    buf[2] = 0x01;                           /* bFormatIndex = 1 */
    buf[3] = 0x01;                           /* bFrameIndex = 1 */
    memcpy(buf + 4, &frameInterval, 4);     /* dwFrameInterval */
    /* wKeyFrameRate=0 / wPFrameRate=0 / wCompQuality=0 / wCompWindowSize=0  已经 0 */
    /* wDelay=10  @ offset 14 */
    buf[14] = 0x0A; buf[15] = 0x00;
    /* dwMaxVideoFrameSize @ offset 16 */
    memcpy(buf + 16, &frameBytes, 4);
    /* dwMaxPayloadTransferSize @ offset 20 */
    memcpy(buf + 20, &payloadTransfer, 4);
    /* dwClockFrequency=1 @ offset 24 */
    buf[24] = 0x01;
    /* bmFramingInfo=0 (28) */
    buf[28] = 0x00;
    buf[29] = 0x50; /* bPreferedVersion=0x50 */
    buf[30] = 0x00; /* bMinVersion=0 */
    buf[31] = 0x50; /* bMaxVersion=0x50 */
    /* remaining extension = 0 */
}

/* ---- 彩条 YUY2 生成（8 条 SMPTE 彩条） ---- */
static inline void
FillSmpteColorBarsYUY2(
    _Out_writes_bytes_(W * H * 2) UCHAR *Dst,
    _In_ ULONG W, _In_ ULONG H)
{
    static const UCHAR kY[8] = { 235, 210, 170, 145, 106, 81, 41, 16 };
    static const UCHAR kU[8] = { 128, 16, 166, 54, 202, 90, 240, 128 };
    static const UCHAR kV[8] = { 128, 146, 16, 34, 222, 240, 110, 128 };
    for (ULONG y = 0; y < H; y++) {
        UCHAR *row = Dst + (SIZE_T)y * (SIZE_T)W * 2ULL;
        for (ULONG x = 0; x < W; x++) {
            ULONG bar = (x * 8UL) / W;
            if (bar > 7) bar = 7;
            row[2 * x + 0] = kY[bar];
            row[2 * x + 1] = (x & 1) ? kV[bar] : kU[bar];
        }
    }
}

#endif /* UVC_TABLES_H */
