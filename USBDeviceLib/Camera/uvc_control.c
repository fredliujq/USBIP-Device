/* uvc_control.c —— 用户态 UVC 类请求应答
 *
 * 迁移自驱动 BusDriver/uvc_control.cpp。驱动改造成"与设备无关的纯 USB 总线"
 * 后，主机发给摄像头的所有 CLASS_INTERFACE 请求都会转到这里应答。
 *
 * 与驱动版的差异（除运行环境外）：
 *   - 状态源从 Ext->Uvc* 字段改为 UVC_STREAM_STATE（由 CamSlot 填好传入）；
 *   - "是否 STALL / 输出长度"改用返回值 + OutLength 表达，不再操作 URB；
 *   - COMMIT 引起的副作用（流开关、格式切换）通过 StreamingOn / FormatChanged
 *     告诉调用方，由调用方执行（驱动版是在驱动里直接改 Ext 状态）。
 *
 * 第 0 步：只落地，尚未接入 vcam_camera.c 的 EvtThread（驱动仍自己应答）。
 */
#include <windows.h>
#include <string.h>
#include "uvc_control.h"
#include "vcam_camera.h"      /* VCAM_FMT_YUY2 / VCAM_FMT_MJPEG / VCAM_FMT_H264 */

#define VCAM_FMT_YUY2_V   1
#define VCAM_FMT_MJPEG_V  2
#define VCAM_FMT_H264_V   3
#define VCAM_FMT_NV12_V   4
#define VCAM_FMT_H265_V   5

/* 单帧字节数（与驱动一致：YUY2 按 2 字节/像素；NV12 按 1.5 字节/像素；
 * MJPEG / H.264 / H.265 等压缩格式按 1 字节/像素估算） */
static ULONG FrameBytes(ULONG fmt, ULONG w, ULONG h)
{
    if (fmt == VCAM_FMT_YUY2_V) return w * h * 2UL;
    if (fmt == VCAM_FMT_NV12_V) return w * h * 3UL / 2UL;
    return w * h;
}

/* 格式索引 -> 帧格式。
 * 双格式槽位：idx1 = St->Format、idx2 = St->Format2（与 uvc_tables 生成的
 *             描述符布局一致）。历史布局 idx1=MJPEG / idx2=H.264 即 Format2=H.264；
 *             新增的 NV12+H.264 / NV12+H.265 则是 idx1=NV12、idx2=压缩格式。
 * 单格式槽位：主机选哪个索引都返回当前格式。 */
static ULONG FormatByIndex(const UVC_STREAM_STATE *St, UCHAR idx)
{
    if (idx == 0) idx = 1;
    if (St->DualFmt) {
        if (idx == 2)
            return (St->Format2 != 0) ? St->Format2 : VCAM_FMT_H264_V;
        return St->Format;
    }
    return St->Format;
}

static void UvcFillProbe(const UVC_STREAM_STATE *St, UCHAR *Buffer, UCHAR formatIndex)
{
    UVC_STREAMING_CONTROL *sc = (UVC_STREAMING_CONTROL *)Buffer;
    ULONG w   = (St->Width  > 0) ? St->Width  : 1920;
    ULONG h   = (St->Height > 0) ? St->Height : 1080;
    ULONG fps = (St->Fps    > 0) ? St->Fps    : 30;
    UCHAR fmtIdx = (formatIndex != 0) ? formatIndex : (UCHAR)1;
    ULONG fmt = FormatByIndex(St, fmtIdx);

    memset(Buffer, 0, UVC_STREAMING_CONTROL_LEN_15);

    sc->bmHint       = 1;
    sc->bFormatIndex = fmtIdx;
    sc->bFrameIndex  = 1;
    sc->wKeyFrameRate = 0;
    sc->wPFrameRate   = 0;
    sc->wCompQuality  = 0;
    sc->wCompWindowSize = 0;
    sc->wDelay = 10;
    /* PTS/SCR 单位：90kHz。上层写 ISO payload 头的时间戳必须按这个值换算。 */
    sc->dwClockFrequency = 90000;
    sc->bmFramingInfo = 0;
    sc->bPreferedVersion = 0x50;
    sc->bMinVersion = 0;
    sc->bMaxVersion = 0x50;

    sc->dwMaxVideoFrameSize      = FrameBytes(fmt, w, h);
    sc->dwMaxPayloadTransferSize = 3072;
    sc->dwFrameInterval          = (fps > 0) ? (10000000UL / fps) : 333333UL;

    sc->bUsage = 0;
    sc->bBitDepthLuma = 0;
    sc->bmSettings = 0;
    sc->bMaxNumberOfRefFramesPlus1 = 0;
    sc->bmRateControlModes = 0;
    sc->bmLayoutPerStream = 0;
    sc->bmReserved = 0;
}

/* VideoStreaming 接口：Probe/Commit 与 GET_* */
static int UvcVsControl(UVC_STREAM_STATE *St, UCHAR *Setup,
                        UCHAR *Buffer, ULONG BufferLength, ULONG *OutLength,
                        int *StreamingOn, int *FormatChanged)
{
    UCHAR req = Setup[SETUP_BREQUEST];
    UCHAR selector = Setup[SETUP_WVALUE_HI];
    USHORT wLength = (USHORT)(Setup[SETUP_WLENGTH_LO] | (Setup[SETUP_WLENGTH_HI] << 8));

    if (Buffer == NULL) return -1;   /* STALL */

    /* GET_LEN：回 2 字节长度（主机可能只要 1 字节） */
    if (req == UVC_GET_LEN) {
        if (BufferLength >= 2) {
            Buffer[0] = (UCHAR)(UVC_STREAMING_CONTROL_LEN_15 & 0xFF);
            Buffer[1] = (UCHAR)((UVC_STREAMING_CONTROL_LEN_15 >> 8) & 0xFF);
            *OutLength = 2;
        } else if (BufferLength >= 1) {
            Buffer[0] = (UCHAR)UVC_STREAMING_CONTROL_LEN_15;
            *OutLength = 1;
        } else {
            return -1;
        }
        return 0;
    }

    if (req == UVC_GET_INFO) {
        if (BufferLength < 1) return -1;
        Buffer[0] = 0x03;            /* 支持 GET/SET */
        *OutLength = 1;
        return 0;
    }

    if (req == UVC_SET_CUR) {
        UCHAR hostFmtIdx = 1;
        /* bFormatIndex 在 UVC 1.1（26 字节）与 UVC 1.5（48 字节）结构里的偏移
         * 都是 2，所以只要有 3 字节就能读到 —— 不能要求满 48 字节，否则用
         * UVC 1.1 结构 COMMIT 的主机会被恒判成 idx1(MJPEG)：双格式下主机明明
         * COMMIT 了 idx2(H.264)，本库却一直按 MJPEG 推 → 主机解不出 → 黑屏。 */
        if (BufferLength >= 3 && Buffer[2] != 0) {
            hostFmtIdx = Buffer[2];
        }
        if (BufferLength >= UVC_STREAMING_CONTROL_LEN_15) {
            UvcFillProbe(St, Buffer, hostFmtIdx);
            *OutLength = UVC_STREAMING_CONTROL_LEN_15;
        } else {
            *OutLength = 0;
        }
        if (selector == UVC_VS_COMMIT_CONTROL) {
            if (St->FormatIndex != (ULONG)hostFmtIdx && FormatChanged != NULL) {
                *FormatChanged = 1;
            }
            St->FormatIndex = hostFmtIdx;
            St->Format = FormatByIndex(St, hostFmtIdx);
            if (StreamingOn != NULL) *StreamingOn = 1;
        } else if (selector == UVC_VS_PROBE_CONTROL) {
            St->FormatIndex = hostFmtIdx;
        }
        return 0;
    }

    /* GET_CUR / GET_MIN / GET_MAX / GET_RES / GET_DEF */
    {
        UCHAR getFmtIdx = (St->FormatIndex != 0) ? (UCHAR)St->FormatIndex : (UCHAR)1;
        UvcFillProbe(St, Buffer, getFmtIdx);

        if (req == UVC_GET_RES && BufferLength >= UVC_STREAMING_CONTROL_LEN_15) {
            /* RES：分辨率字段之后的项全部清零（驱动版同样的处理） */
            memset(Buffer + 8, 0, UVC_STREAMING_CONTROL_LEN_15 - 8);
        }
        ULONG outLen = UVC_STREAMING_CONTROL_LEN_15;
        if (outLen > wLength)   outLen = wLength;
        if (outLen > BufferLength) outLen = BufferLength;
        *OutLength = outLen;
        return 0;
    }
}

/* VideoControl 接口：电源模式与通用 GET/SET 兜底 */
static int UvcVcControl(UVC_STREAM_STATE *St, UCHAR *Setup,
                        UCHAR *Buffer, ULONG BufferLength, ULONG *OutLength)
{
    UCHAR req = Setup[SETUP_BREQUEST];
    UCHAR selector = Setup[SETUP_WVALUE_HI];

    if (Buffer == NULL) return -1;

    if (selector == UVC_VC_VIDEO_POWER_MODE_CONTROL) {
        if (req == UVC_SET_CUR) {
            if (BufferLength < 1) return -1;
            St->PowerMode = Buffer[0];
            *OutLength = 0;
            return 0;
        }
        if (req == UVC_GET_CUR && BufferLength >= 1) {
            Buffer[0] = St->PowerMode;
            *OutLength = 1;
            return 0;
        }
    }

    if (req == UVC_GET_INFO && BufferLength >= 1) {
        Buffer[0] = 0x03;
        *OutLength = 1;
        return 0;
    }

    if (req == UVC_GET_CUR || req == UVC_GET_MIN || req == UVC_GET_MAX ||
        req == UVC_GET_RES || req == UVC_GET_DEF) {
        if (BufferLength == 0) return -1;
        memset(Buffer, 0, BufferLength);
        *OutLength = BufferLength;
        return 0;
    }
    if (req == UVC_GET_LEN && BufferLength >= 1) {
        Buffer[0] = 1;
        *OutLength = 1;
        return 0;
    }
    if (req == UVC_SET_CUR) {
        *OutLength = 0;
        return 0;
    }
    return -1;   /* 其它请求 STALL */
}

int UvcClassControlEx(UVC_STREAM_STATE *St,
                      const UCHAR Setup[8],
                      UCHAR *Buffer,
                      ULONG BufferLength,
                      ULONG *OutLength,
                      int *StreamingOn,
                      int *FormatChanged)
{
    UCHAR localSetup[8];
    USHORT wIndex;

    if (St == NULL || Setup == NULL || OutLength == NULL) return -1;
    *OutLength = 0;
    if (StreamingOn   != NULL) *StreamingOn = 0;
    if (FormatChanged != NULL) *FormatChanged = 0;

    memcpy(localSetup, Setup, sizeof(localSetup));
    /* wLength 用实际缓冲长度覆盖：主机请求的长度可能大于我们手上的缓冲 */
    localSetup[SETUP_WLENGTH_LO] = (UCHAR)(BufferLength & 0xFF);
    localSetup[SETUP_WLENGTH_HI] = (UCHAR)((BufferLength >> 8) & 0xFF);

    wIndex = (USHORT)(localSetup[SETUP_WINDEX_LO] | (localSetup[SETUP_WINDEX_HI] << 8));
    /* VS 接口（高字节 0x03 或低字节 0x01）走 Probe/Commit，其余走 VC */
    if ((wIndex >> 8) == 0x03 || (wIndex & 0xFF) == 0x01) {
        return UvcVsControl(St, localSetup, Buffer, BufferLength, OutLength,
                            StreamingOn, FormatChanged);
    }
    return UvcVcControl(St, localSetup, Buffer, BufferLength, OutLength);
}

int UvcClassControl(UVC_STREAM_STATE *St,
                    const UCHAR Setup[8],
                    UCHAR *Buffer,
                    ULONG BufferLength,
                    ULONG *OutLength)
{
    return UvcClassControlEx(St, Setup, Buffer, BufferLength, OutLength, NULL, NULL);
}

/* ---- ISO 切包：把一帧拆成 N 个等时包，每包前带 UVC payload header ----
 *
 * UVC payload header 每个等时包都有一份：
 *   bHeaderLength(1) + bmHeaderInfo(1) [+ dwPresentationTime(4)]
 *   bmHeaderInfo: D7 EOH 恒 1；D0 FID 帧交替；D1 EOF 仅末包；D2 PTS 指示
 * 只有"正在切包"的一方才知道哪包是末包，所以这里（上层）负责 EOF。
 */
ULONG UvcBuildIsoPackets(const UCHAR *frame, ULONG frameLen,
                         ULONG payloadSize,
                         int   frameBased,
                         UCHAR fid,
                         ULONG pts90,
                         UCHAR *out, ULONG outCap)
{
    ULONG pos = 0;
    ULONG w = 0;
    int   first = 1;

    if (frame == NULL || out == NULL) return 0;
    if (frameLen == 0) return 0;
    /* 至少要能装下 6 字节头 + 1 字节数据，否则这个包容量没有意义 */
    if (payloadSize < 8) return 0;

    while (pos < frameLen) {
        ULONG headerLen = frameBased ? 6U : (first ? 6U : 2U);
        ULONG room      = payloadSize - headerLen;
        ULONG chunk     = ((frameLen - pos) < room) ? (frameLen - pos) : room;
        int   last      = (pos + chunk >= frameLen);

        if (chunk == 0) return 0;                       /* 包容量连数据都装不下 */
        if (w + headerLen + chunk > outCap) return 0;   /* 输出缓冲不足 */

        out[w] = (UCHAR)headerLen;
        out[w + 1] = (UCHAR)(0x80                                     /* EOH */
                             | (fid ? 0x01 : 0x00)                    /* FID */
                             | (last ? 0x02 : 0x00)                   /* EOF */
                             | ((frameBased || first) ? 0x04 : 0x00));/* PTS */
        w += 2;
        if (frameBased || first) {
            out[w + 0] = (UCHAR)(pts90 & 0xFFu);
            out[w + 1] = (UCHAR)((pts90 >> 8) & 0xFFu);
            out[w + 2] = (UCHAR)((pts90 >> 16) & 0xFFu);
            out[w + 3] = (UCHAR)((pts90 >> 24) & 0xFFu);
            w += 4;
        }
        memcpy(out + w, frame + pos, chunk);
        w += chunk;
        pos += chunk;
        first = 0;
    }
    return w;
}
