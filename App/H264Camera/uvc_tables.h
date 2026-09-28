

#ifndef UVC_TABLES_H
#define UVC_TABLES_H

#include <windows.h>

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

#define UVC_STREAMING_CONTROL_LEN_15  48

#define UVC_FMT_YUY2    0UL
#define UVC_FMT_MJPEG   1UL
#define UVC_FMT_H264    2UL
#define UVC_FMT_DUAL    3UL

static const UCHAR g_UvcDeviceHS[18] = {
    0x12, 0x01, 0x00, 0x02, 0xEF, 0x02, 0x01, 0x40,
    0x10, 0xBB, 0x10, 0xCC, 0x00, 0x00, 0x01, 0x02,
    0x00, 0x01
};

static const UCHAR g_UvcDeviceSS[18] = {
    0x12, 0x01, 0x00, 0x03, 0xEF, 0x02, 0x01, 0x09,
    0x10, 0xBB, 0x10, 0xCC, 0x00, 0x00, 0x01, 0x02,
    0x00, 0x01
};

static const UCHAR g_UvcBosSS[24] = {
    0x07, 0x0F, 0x18, 0x00, 0x02,
    0x07, 0x10, 0x02, 0x02, 0x00, 0x00, 0x00,
    0x0A, 0x10, 0x03, 0x00, 0x0E, 0x00, 0x02, 0x0A, 0x20, 0x00
};

static inline ULONG
BuildCfgHS(
    _Out_writes_bytes_(2048) UCHAR *buf,
    _In_ ULONG W, _In_ ULONG H, _In_ ULONG Fps,
    _In_ ULONG Format)
{
    const int mjpeg = (Format == UVC_FMT_MJPEG);
    const int h264  = (Format == UVC_FMT_H264);
    ULONG frameInterval = (ULONG)(10000000ULL / Fps);

    ULONG frameBytes = (mjpeg || h264) ? (W * H) : (W * H * 2UL);
    ULONG bitRate8;
    const ULONG fmtLen = h264 ? 28UL : (mjpeg ? 11UL : 27UL);
    if (h264) {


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


    ULONG totalLen = 159 + fmtLen;


    UCHAR vsFrame1[30] = {
        0x1E, 0x24, h264 ? 0x11 : (mjpeg ? 0x07 : 0x05), 0x01, 0x00,
        (UCHAR)(W & 0xFF), (UCHAR)(W >> 8),
        (UCHAR)(H & 0xFF), (UCHAR)(H >> 8),
        (UCHAR)(bitRate8 & 0xFF), (UCHAR)(bitRate8 >> 8),
        (UCHAR)(bitRate8 >> 16), (UCHAR)(bitRate8 >> 24),
        (UCHAR)(bitRate8 & 0xFF), (UCHAR)(bitRate8 >> 8),
        (UCHAR)(bitRate8 >> 16), (UCHAR)(bitRate8 >> 24),
        (UCHAR)(frameBytes & 0xFF), (UCHAR)(frameBytes >> 8),
        (UCHAR)(frameBytes >> 16), (UCHAR)(frameBytes >> 24),
        (UCHAR)(frameInterval & 0xFF), (UCHAR)(frameInterval >> 8),
        (UCHAR)(frameInterval >> 16), (UCHAR)(frameInterval >> 24),
        0x01,
        (UCHAR)(frameInterval & 0xFF), (UCHAR)(frameInterval >> 8),
        (UCHAR)(frameInterval >> 16), (UCHAR)(frameInterval >> 24),
    };
    if (h264) {


        UCHAR fi[4];
        fi[0] = vsFrame1[21]; fi[1] = vsFrame1[22];
        fi[2] = vsFrame1[23]; fi[3] = vsFrame1[24];
        vsFrame1[17] = fi[0]; vsFrame1[18] = fi[1];
        vsFrame1[19] = fi[2]; vsFrame1[20] = fi[3];
        vsFrame1[21] = 0x01;
        vsFrame1[22] = 0x00;
        vsFrame1[23] = 0x00;
        vsFrame1[24] = 0x00;
        vsFrame1[25] = 0x00;

    }

    memset(buf, 0, 256);
    ULONG p = 0;
#define PUT(b) buf[p++] = (UCHAR)(b)
#define PUT_W(v) do { PUT((v) & 0xFF); PUT(((v) >> 8) & 0xFF); } while(0)
#define PUT_DW(v) do { PUT_W((v) & 0xFFFF); PUT_W(((v) >> 16) & 0xFFFF); } while(0)
#define PUT_BYTES(src, n) memcpy(buf + p, (src), (n)); p += (n)


    PUT(9); PUT(2); PUT_W(totalLen); PUT(2); PUT(1); PUT(0); PUT(0x80); PUT(0xFA);

    PUT(8); PUT(0x0B); PUT(0); PUT(2); PUT(0x0E); PUT(0x03); PUT(0x00); PUT(0x00);


    PUT(9); PUT(4); PUT(0); PUT(0); PUT(1); PUT(0x0E); PUT(0x01); PUT(0x00); PUT(0x00);


    PUT(13); PUT(0x24); PUT(0x01);
    PUT(0x50); PUT(0x01);
    PUT(0x34); PUT(0x00);
    PUT(0x80); PUT(0xC3); PUT(0xC9); PUT(0x01);
    PUT(1); PUT(1);


    PUT(0x12); PUT(0x24); PUT(0x02); PUT(0x01); PUT(0x01); PUT(0x02);
    PUT(0x00); PUT(0x00); PUT(0x00); PUT(0x00); PUT(0x00); PUT(0x00);
    PUT(0x00); PUT(0x00); PUT(0x03); PUT(0x00); PUT(0x00); PUT(0x00);


    PUT(0x0C); PUT(0x24); PUT(0x05); PUT(0x02); PUT(0x01); PUT(0x00); PUT(0x00);
    PUT(0x02); PUT(0x7B); PUT(0x17); PUT(0x00); PUT(0x00);

    PUT(9); PUT(0x24); PUT(0x03); PUT(0x03); PUT(0x01); PUT(0x01); PUT(0x00); PUT(0x02); PUT(0x00);

    PUT(7); PUT(5); PUT(0x83); PUT(3); PUT(0x10); PUT(0x00); PUT(0x01);


    PUT(9); PUT(4); PUT(1); PUT(0); PUT(0); PUT(0x0E); PUT(0x02); PUT(0x00); PUT(0x00);


    PUT(9); PUT(4); PUT(1); PUT(1); PUT(1); PUT(0x0E); PUT(0x02); PUT(0x00); PUT(0x00);


    PUT(13); PUT(0x24); PUT(0x01); PUT(0x01);
    PUT_W(13 + fmtLen + 30);
    PUT(0x82); PUT(0x01); PUT(0x03); PUT(0x01); PUT(0x01); PUT(0x00); PUT(0x00);
    if (h264) {


        ULONG a = W, b = H, t, ax, ay;
        while (b != 0) { t = a % b; a = b; b = t; }
        ax = (a != 0) ? (W / a) : 16;
        ay = (a != 0) ? (H / a) : 9;
        if (ax == 0 || ay == 0 || ax > 255 || ay > 255) { ax = 16; ay = 9; }
        PUT(0x1C); PUT(0x24); PUT(0x10); PUT(0x01); PUT(0x01);
        PUT(0x48); PUT(0x32); PUT(0x36); PUT(0x34);
        PUT(0x00); PUT(0x00); PUT(0x10); PUT(0x00);
        PUT(0x80); PUT(0x00); PUT(0x00); PUT(0xAA);
        PUT(0x00); PUT(0x38); PUT(0x9B); PUT(0x71);
        PUT(0x10);
        PUT(0x01);
        PUT(ax); PUT(ay);
        PUT(0x00);
        PUT(0x00);
        PUT(0x01);
    } else if (mjpeg) {


        ULONG a = W, b = H, t, ax, ay;
        while (b != 0) { t = a % b; a = b; b = t; }
        ax = (a != 0) ? (W / a) : 16;
        ay = (a != 0) ? (H / a) : 9;
        if (ax == 0 || ay == 0 || ax > 255 || ay > 255) { ax = 16; ay = 9; }
        PUT(0x0B); PUT(0x24); PUT(0x06); PUT(0x01);
        PUT(0x01);
        PUT(0x00);
        PUT(0x01);
        PUT(ax); PUT(ay);
        PUT(0x00); PUT(0x00);
    } else {


    PUT(0x1B); PUT(0x24); PUT(0x04); PUT(0x01); PUT(0x01);
    PUT('Y'); PUT('U'); PUT('Y'); PUT('2');
    PUT(0x00); PUT(0x00); PUT(0x10); PUT(0x00); PUT(0x80); PUT(0x00); PUT(0x00);
    PUT(0xAA); PUT(0x00); PUT(0x38); PUT(0x9B); PUT(0x71);
    PUT(0x10); PUT(0x01); PUT(0x10); PUT(0x09); PUT(0x00); PUT(0x00);

    }

    PUT_BYTES(vsFrame1, 30);

    PUT(6); PUT(0x24); PUT(0x0D); PUT(0x01); PUT(0x01); PUT(0x04);

    PUT(7); PUT(5); PUT(0x82); PUT(0x05); PUT(0x00); PUT(0x14); PUT(0x01);

#undef PUT
#undef PUT_W
#undef PUT_DW
#undef PUT_BYTES
    return p;
}

static inline ULONG
BuildCfgSS(UCHAR *buf, ULONG W, ULONG H, ULONG Fps, ULONG Format)
{


    const ULONG fmtLen = (Format == UVC_FMT_H264) ? 28UL
                       : ((Format == UVC_FMT_MJPEG) ? 11UL : 27UL);
    const ULONG totalLenSS = 159 + fmtLen + 12;
    const ULONG offIsoEp = 152 + fmtLen;

    UCHAR tmp[256];
    ULONG hsLen = BuildCfgHS(tmp, W, H, Fps, Format);
    (void)hsLen;

    memset(buf, 0, 256);
    ULONG p = 0;
#define PUT(b) buf[p++] = (UCHAR)(b)
#define PUT_W(v) do { PUT((v) & 0xFF); PUT(((v) >> 8) & 0xFF); } while(0)
#define PUT_DW(v) do { PUT_W((v) & 0xFFFF); PUT_W(((v) >> 16) & 0xFFFF); } while(0)
#define PUT_BYTES(src, n) memcpy(buf + p, (src), (n)); p += (n)


    PUT_BYTES(tmp, 78);
    buf[2] = (UCHAR)(totalLenSS & 0xFF);
    buf[3] = (UCHAR)((totalLenSS >> 8) & 0xFF);

    PUT_BYTES(tmp + 78, 7);

    PUT(6); PUT(0x30); PUT(0x00); PUT(0x00); PUT(0x10); PUT(0x00);


    PUT_BYTES(tmp + 85, 18);

    PUT_BYTES(tmp + 103, 13 + fmtLen + 30 + 6);

    UCHAR isoEp[7];
    memcpy(isoEp, tmp + offIsoEp, 7);
    isoEp[4] = 0x00; isoEp[5] = 0x04;
    PUT_BYTES(isoEp, 7);


    PUT(6); PUT(0x30); PUT(0x02); PUT(0x00); PUT(0x00); PUT(0xF0);

#undef PUT
#undef PUT_W
#undef PUT_DW
#undef PUT_BYTES
    return p;
}

static inline void
VBusPutMjpegFrameDescriptors(
    _Out_writes_bytes_(2048) UCHAR *buf,
    _Inout_ ULONG *pIn, _In_ ULONG W, _In_ ULONG H,
    _In_ ULONG rate, _In_ ULONG frameInterval, _In_ ULONG frameBytes)
{

    UCHAR f[30] = {
        0x1E, 0x24, 0x07, 0x01, 0x00,
        (UCHAR)(W & 0xFF), (UCHAR)(W >> 8), (UCHAR)(H & 0xFF), (UCHAR)(H >> 8),
        (UCHAR)(rate & 0xFF), (UCHAR)(rate >> 8), (UCHAR)(rate >> 16), (UCHAR)(rate >> 24),
        (UCHAR)(rate & 0xFF), (UCHAR)(rate >> 8), (UCHAR)(rate >> 16), (UCHAR)(rate >> 24),
        (UCHAR)(frameBytes & 0xFF), (UCHAR)(frameBytes >> 8),
        (UCHAR)(frameBytes >> 16), (UCHAR)(frameBytes >> 24),
        (UCHAR)(frameInterval & 0xFF), (UCHAR)(frameInterval >> 8),
        (UCHAR)(frameInterval >> 16), (UCHAR)(frameInterval >> 24),
        0x01,
        (UCHAR)(frameInterval & 0xFF), (UCHAR)(frameInterval >> 8),
        (UCHAR)(frameInterval >> 16), (UCHAR)(frameInterval >> 24),
    };
    ULONG p = *pIn;
#define PUT_BYTES(src, n) memcpy(buf + p, (src), (n)); p += (n)
    PUT_BYTES(f, 30);
#undef PUT_BYTES
    *pIn = p;
}

static inline void
VBusPutH264FrameDescriptors(
    _Out_writes_bytes_(2048) UCHAR *buf,
    _Inout_ ULONG *pIn, _In_ ULONG W, _In_ ULONG H,
    _In_ ULONG rate, _In_ ULONG frameInterval, _In_ ULONG frameBytes)
{

    UCHAR f[30] = {
        0x1E, 0x24, 0x11, 0x01, 0x00,
        (UCHAR)(W & 0xFF), (UCHAR)(W >> 8), (UCHAR)(H & 0xFF), (UCHAR)(H >> 8),
        (UCHAR)(rate & 0xFF), (UCHAR)(rate >> 8), (UCHAR)(rate >> 16), (UCHAR)(rate >> 24),
        (UCHAR)(rate & 0xFF), (UCHAR)(rate >> 8), (UCHAR)(rate >> 16), (UCHAR)(rate >> 24),
        (UCHAR)(frameBytes & 0xFF), (UCHAR)(frameBytes >> 8),
        (UCHAR)(frameBytes >> 16), (UCHAR)(frameBytes >> 24),
        (UCHAR)(frameInterval & 0xFF), (UCHAR)(frameInterval >> 8),
        (UCHAR)(frameInterval >> 16), (UCHAR)(frameInterval >> 24),
        0x01,
        (UCHAR)(frameInterval & 0xFF), (UCHAR)(frameInterval >> 8),
        (UCHAR)(frameInterval >> 16), (UCHAR)(frameInterval >> 24),
    };


    UCHAR fi[4] = { f[21], f[22], f[23], f[24] };
    f[17] = fi[0]; f[18] = fi[1]; f[19] = fi[2]; f[20] = fi[3];
    f[21] = 0x01;
    f[22] = 0x00; f[23] = 0x00;
    f[24] = 0x00; f[25] = 0x00;

    ULONG p = *pIn;
#define PUT_BYTES(src, n) memcpy(buf + p, (src), (n)); p += (n)
    PUT_BYTES(f, 30);
#undef PUT_BYTES
    *pIn = p;
}

static inline ULONG
BuildCfgDualHS(
    _Out_writes_bytes_(2048) UCHAR *buf,
    _In_ ULONG W, _In_ ULONG H, _In_ ULONG Fps)
{
    ULONG frameInterval = (ULONG)(10000000ULL / Fps);
    const ULONG frameBytes = W * H;
    const ULONG mjpegRate = frameBytes * 8UL;
    ULONGLONG br64 = ((ULONGLONG)W * (ULONGLONG)H * (ULONGLONG)Fps) / 8ULL;
    if (br64 < 512000ULL) br64 = 512000ULL;
    if (br64 > 50000000ULL) br64 = 50000000ULL;
    const ULONG h264Rate = (ULONG)br64;

    memset(buf, 0, 256);
    ULONG p = 0;
#define PUT(b) buf[p++] = (UCHAR)(b)
#define PUT_W(v) do { PUT((v) & 0xFF); PUT(((v) >> 8) & 0xFF); } while(0)


    PUT(9); PUT(2); PUT(0xE4); PUT(0x00); PUT(2); PUT(1); PUT(0); PUT(0x80); PUT(0xFA);

    PUT(8); PUT(0x0B); PUT(0); PUT(2); PUT(0x0E); PUT(0x03); PUT(0x00); PUT(0x00);

    PUT(9); PUT(4); PUT(0); PUT(0); PUT(1); PUT(0x0E); PUT(0x01); PUT(0x00); PUT(0x00);

    PUT(13); PUT(0x24); PUT(0x01);
    PUT(0x50); PUT(0x01); PUT(0x34); PUT(0x00);
    PUT(0x80); PUT(0xC3); PUT(0xC9); PUT(0x01);
    PUT(1); PUT(1);

    PUT(0x12); PUT(0x24); PUT(0x02); PUT(0x01); PUT(0x01); PUT(0x02);
    PUT(0x00); PUT(0x00); PUT(0x00); PUT(0x00); PUT(0x00); PUT(0x00);
    PUT(0x00); PUT(0x00); PUT(0x03); PUT(0x00); PUT(0x00); PUT(0x00);

    PUT(0x0C); PUT(0x24); PUT(0x05); PUT(0x02); PUT(0x01); PUT(0x00); PUT(0x00);
    PUT(0x02); PUT(0x7B); PUT(0x17); PUT(0x00); PUT(0x00);

    PUT(9); PUT(0x24); PUT(0x03); PUT(0x03); PUT(0x01); PUT(0x01); PUT(0x00); PUT(0x02); PUT(0x00);

    PUT(7); PUT(5); PUT(0x83); PUT(3); PUT(0x10); PUT(0x00); PUT(0x01);

    PUT(9); PUT(4); PUT(1); PUT(0); PUT(0); PUT(0x0E); PUT(0x02); PUT(0x00); PUT(0x00);

    PUT(9); PUT(4); PUT(1); PUT(1); PUT(1); PUT(0x0E); PUT(0x02); PUT(0x00); PUT(0x00);

    PUT(13); PUT(0x24); PUT(0x01); PUT(0x02);
    PUT(0x70); PUT(0x00);
    PUT(0x82); PUT(0x01); PUT(0x03); PUT(0x01); PUT(0x01); PUT(0x00); PUT(0x00);


    {
        ULONG a = W, b = H, t, ax, ay;
        while (b != 0) { t = a % b; a = b; b = t; }
        ax = (a != 0) ? (W / a) : 16;
        ay = (a != 0) ? (H / a) : 9;
        if (ax == 0 || ay == 0 || ax > 255 || ay > 255) { ax = 16; ay = 9; }
        PUT(0x0B); PUT(0x24); PUT(0x06); PUT(0x01);
        PUT(0x01); PUT(0x00); PUT(0x01);
        PUT(ax); PUT(ay); PUT(0x00); PUT(0x00);
    }
    VBusPutMjpegFrameDescriptors(buf, &p, W, H, mjpegRate, frameInterval, frameBytes);


    {
        ULONG a = W, b = H, t, ax, ay;
        while (b != 0) { t = a % b; a = b; b = t; }
        ax = (a != 0) ? (W / a) : 16;
        ay = (a != 0) ? (H / a) : 9;
        if (ax == 0 || ay == 0 || ax > 255 || ay > 255) { ax = 16; ay = 9; }
        PUT(0x1C); PUT(0x24); PUT(0x10); PUT(0x02); PUT(0x01);
        PUT(0x48); PUT(0x32); PUT(0x36); PUT(0x34);
        PUT(0x00); PUT(0x00); PUT(0x10); PUT(0x00);
        PUT(0x80); PUT(0x00); PUT(0x00); PUT(0xAA);
        PUT(0x00); PUT(0x38); PUT(0x9B); PUT(0x71);
        PUT(0x10); PUT(0x01); PUT(ax); PUT(ay);
        PUT(0x00); PUT(0x00); PUT(0x01);
    }
    VBusPutH264FrameDescriptors(buf, &p, W, H, h264Rate, frameInterval, frameBytes);


    PUT(6); PUT(0x24); PUT(0x0D); PUT(0x01); PUT(0x01); PUT(0x04);

    PUT(7); PUT(5); PUT(0x82); PUT(0x05); PUT(0x00); PUT(0x14); PUT(0x01);

#undef PUT
#undef PUT_W
    return p;
}

static inline ULONG
BuildCfgDualSS(
    _Out_writes_bytes_(2048) UCHAR *buf,
    _In_ ULONG W, _In_ ULONG H, _In_ ULONG Fps)
{


    UCHAR tmp[256];
    BuildCfgDualHS(tmp, W, H, Fps);
    const ULONG totalLenSS = 240;

    memset(buf, 0, 256);
    ULONG p = 0;
#define PUT(b) buf[p++] = (UCHAR)(b)
#define PUT_BYTES(src, n) memcpy(buf + p, (src), (n)); p += (n)

    PUT_BYTES(tmp, 85);
    buf[2] = (UCHAR)(totalLenSS & 0xFF);
    buf[3] = (UCHAR)((totalLenSS >> 8) & 0xFF);

    PUT(6); PUT(0x30); PUT(0x00); PUT(0x00); PUT(0x10); PUT(0x00);
    PUT_BYTES(tmp + 85, 18);
    PUT_BYTES(tmp + 103, 118);

    {
        UCHAR isoEp[7];
        memcpy(isoEp, tmp + 221, 7);
        isoEp[4] = 0x00; isoEp[5] = 0x04;
        PUT_BYTES(isoEp, 7);
    }

    PUT(6); PUT(0x30); PUT(0x02); PUT(0x00); PUT(0x00); PUT(0xF0);

#undef PUT
#undef PUT_BYTES
    return p;
}

static inline void
FillProbeCommit48(
    _Out_writes_bytes_(48) UCHAR *buf,
    _In_ ULONG W, _In_ ULONG H, _In_ ULONG Fps,
    _In_ ULONG payloadTransfer)
{
    ULONG frameBytes = W * H * 2UL;
    ULONG frameInterval = (ULONG)(10000000ULL / Fps);
    memset(buf, 0, 48);
    buf[0] = 0x00; buf[1] = 0x01;
    buf[2] = 0x01;
    buf[3] = 0x01;
    memcpy(buf + 4, &frameInterval, 4);


    buf[14] = 0x0A; buf[15] = 0x00;

    memcpy(buf + 16, &frameBytes, 4);

    memcpy(buf + 20, &payloadTransfer, 4);

    buf[24] = 0x01;

    buf[28] = 0x00;
    buf[29] = 0x50;
    buf[30] = 0x00;
    buf[31] = 0x50;

}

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

#endif
