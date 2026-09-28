


#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "vcam_app_api.h"
#include "uvc_tables.h"
#include "vcam_camera.h"

#define IOCTL_VCAM_REMOVE_DEVICE   0x220440UL
#define IOCTL_VCAM_PUSH_FRAME      0x00222044UL
#define IOCTL_VCAM_GET_STREAM_CFG  0x00222048UL

/* 通用 ISO IN 推送（对齐 driver.h）：不带视频语义字段 */
#define IOCTL_VCAM_APP_PUSH_ISO    0x00222094UL
#define IOCTL_VCAM_GET_ISO_PKT_CAP 0x0022204CUL

typedef struct _VCAM_ISO_PUSH_INPUT {
    ULONG   Port;
    UCHAR   EpAddr;
    UCHAR   Reserved[3];
    ULONG   DataLen;
    UCHAR   Data[1];
} VCAM_ISO_PUSH_INPUT, *PVCAM_ISO_PUSH_INPUT;

typedef struct _VCAM_ISO_PKT_CAP {
    ULONG Port;
    ULONG PacketCap;
} VCAM_ISO_PKT_CAP, *PVCAM_ISO_PKT_CAP;

/* H.264 是 Frame-Based：规范要求【每个】payload 都带 6 字节头（含 4 字节 PTS） */
static ULONG H264BuildIsoPackets(const UCHAR *frame, ULONG frameLen,
                                 ULONG payloadSize, UCHAR fid, ULONG pts90,
                                 UCHAR *out, ULONG outCap)
{
    ULONG pos = 0, w = 0;
    if (frame == NULL || out == NULL || frameLen == 0) return 0;
    if (payloadSize < 8) return 0;

    while (pos < frameLen) {
        const ULONG headerLen = 6;
        ULONG room  = payloadSize - headerLen;
        ULONG chunk = ((frameLen - pos) < room) ? (frameLen - pos) : room;
        int   last  = (pos + chunk >= frameLen);

        if (chunk == 0) return 0;
        if (w + headerLen + chunk > outCap) return 0;

        out[w]     = (UCHAR)headerLen;
        out[w + 1] = (UCHAR)(0x80 | (fid ? 0x01 : 0x00)
                                  | (last ? 0x02 : 0x00)
                                  | 0x04 /* PTS */);
        out[w + 2] = (UCHAR)(pts90 & 0xFFu);
        out[w + 3] = (UCHAR)((pts90 >> 8) & 0xFFu);
        out[w + 4] = (UCHAR)((pts90 >> 16) & 0xFFu);
        out[w + 5] = (UCHAR)((pts90 >> 24) & 0xFFu);
        w += headerLen;
        memcpy(out + w, frame + pos, chunk);
        w += chunk;
        pos += chunk;
    }
    return w;
}

static ULONG QueryIsoPktCap(HANDLE hBus, ULONG port)
{
    VCAM_ISO_PKT_CAP q;
    DWORD ret = 0;
    if (hBus == NULL || hBus == INVALID_HANDLE_VALUE || port == 0) return 0;
    memset(&q, 0, sizeof(q));
    q.Port = port;
    if (!DeviceIoControl(hBus, IOCTL_VCAM_GET_ISO_PKT_CAP,
                         &q, (DWORD)sizeof(q), &q, (DWORD)sizeof(q), &ret, NULL)) {
        return 0;
    }
    return q.PacketCap;
}

typedef struct _VCAM_FRAME_PAYLOAD {
    ULONG Port;
    ULONG Format;
    ULONG Width;
    ULONG Height;
    ULONG Fps;
    ULONG DataLen;
    UCHAR Data[1];
} VCAM_FRAME_PAYLOAD, *PVCAM_FRAME_PAYLOAD;

typedef struct _VCAM_REMOVE_INPUT {
    ULONG Port;
    ULONG HubType;
} VCAM_REMOVE_INPUT;


typedef struct _VCAM_IOCTL_STREAM_CFG {
    ULONG Port;
    ULONG FormatIndex;
    ULONG NumFormats;
    ULONG Format;
    ULONG Width;
    ULONG Height;
    ULONG Fps;
    ULONG Streaming;
} VCAM_IOCTL_STREAM_CFG, *PVCAM_IOCTL_STREAM_CFG;

typedef struct _CamCtx {
    int   used;
    ULONG Port;
    ULONG HubType;
    ULONG W, H, Fps;
    volatile LONG quit;
    volatile LONG state;
    HANDLE hBus;        
    HANDLE hEvt;        
    HANDLE hEvtTh;
    UCHAR *Pay;         
    ULONG  PayCap;
    VCAM_CAMERA_STATE_CB stateCb;
    void  *cbCtx;
} CamCtx;

static CamCtx g_Cam;
static CRITICAL_SECTION g_Cs;
static int g_CsInit = 0;

static void CamLock(void)
{
    if (!g_CsInit) { InitializeCriticalSection(&g_Cs); g_CsInit = 1; }
    EnterCriticalSection(&g_Cs);
}
static void CamUnlock(void) { LeaveCriticalSection(&g_Cs); }


static void FillStringEntry(VCAM_APP_STRING_ENTRY *e, UCHAR index,
                            USHORT langId, const WCHAR *wsz)
{
    int wlen = (int)wcslen(wsz);
    int bytes = 2 + wlen * 2;
    e->Index = index;
    e->LangId = langId;
    if (bytes > VCAM_APP_STR_MAX) bytes = VCAM_APP_STR_MAX;
    e->DataLen = (USHORT)bytes;
    e->Data[0] = (UCHAR)bytes;
    e->Data[1] = 0x03;
    memcpy(e->Data + 2, wsz, bytes - 2);
}

/* 单摄像头，这几个状态用文件级静态量即可（库里是放在槽位上的） */
static ULONG g_IsoPktCap = 0;
static UCHAR g_IsoFid    = 0;
static ULONG g_Pts90     = 0;

/* 通用 ISO 推送：先切包（每包 6 字节头 + PTS），再整段提交；驱动只搬运 */
static LONG DoPushIso(HANDLE hBus, PVCAM_ISO_PUSH_INPUT pay, ULONG payCap,
                      ULONG port, ULONG fps,
                      const UCHAR *data, ULONG dataBytes)
{
    ULONG headLen = (ULONG)(sizeof(VCAM_ISO_PUSH_INPUT) - 1);
    ULONG pktCap  = g_IsoPktCap;
    ULONG built;
    DWORD ret = 0;

    if (pay == NULL || data == NULL || dataBytes == 0 || payCap <= headLen) {
        return 0xC000000D;
    }
    if (pktCap == 0) {
        pktCap = QueryIsoPktCap(hBus, port);
        if (pktCap != 0) g_IsoPktCap = pktCap;
    }
    if (pktCap == 0) pktCap = 3072UL;   /* 还没收到 ISO URB 时的兜底（SS） */

    built = H264BuildIsoPackets(data, dataBytes, pktCap, g_IsoFid, g_Pts90,
                                pay->Data, payCap - headLen);
    if (built == 0) return 0xC000000D;

    /* 时间戳按帧率累加（90kHz），FID 每帧交替 */
    if (fps > 0) g_Pts90 += 90000UL / fps;
    g_IsoFid = (UCHAR)(g_IsoFid ? 0 : 1);

    pay->Port = port;
    pay->EpAddr = 0x82;                 /* VS ISO IN */
    pay->Reserved[0] = pay->Reserved[1] = pay->Reserved[2] = 0;
    pay->DataLen = built;
    BOOL ok = DeviceIoControl(hBus, IOCTL_VCAM_APP_PUSH_ISO,
                              pay, headLen + built, NULL, 0, &ret, NULL);
    // Return the real Win32 error code (e.g. ERROR_BUSY=170 when the driver's
    // pending buffer is full) so the caller can distinguish "retry" failures
    // from permanent ones instead of a single generic code.
    return ok ? 0 : (LONG)GetLastError();
}

static LONG DoRemoveCameraIoctl(HANDLE hBus, ULONG port, ULONG hubType)
{
    VCAM_REMOVE_INPUT in;
    DWORD ret = 0;
    in.Port = port;
    in.HubType = hubType;
    return DeviceIoControl(hBus, IOCTL_VCAM_REMOVE_DEVICE,
                           &in, sizeof(in), NULL, 0, &ret, NULL) ? 0 : 0xC0000001;
}

static BOOL QueryHostStreamCfg(HANDLE hBus, ULONG port,
                               VCAM_IOCTL_STREAM_CFG *out)
{
    DWORD ret = 0;
    if (hBus == NULL || hBus == INVALID_HANDLE_VALUE || out == NULL) return FALSE;
    memset(out, 0, sizeof(*out));
    out->Port = port;
    return DeviceIoControl(hBus, IOCTL_VCAM_GET_STREAM_CFG,
                           out, (DWORD)sizeof(*out),
                           out, (DWORD)sizeof(*out), &ret, NULL) ? TRUE : FALSE;
}


static DWORD WINAPI EvtThread(LPVOID param)
{
    CamCtx *c = (CamCtx *)param;
    VCAM_APP_EVENT evt;
    while (InterlockedCompareExchange(&c->quit, 0, 0) == 0) {
        LONG r = VcamGetEventEx(c->hEvt, c->Port, &evt);
        if (r == 0xC0000120L) break;            
        if (r != 0) { Sleep(10); continue; }
        if (evt.Kind == VCAM_APP_EVT_CTRL) {
            if (evt.Setup[1] == 0x0B) {         
                UCHAR alt = evt.Setup[2];
                LONG st = (alt >= 1) ? (LONG)VCAM_CAM_STATE_OPENED
                                     : (LONG)VCAM_CAM_STATE_CLOSED;
                
                VcamReply(c->hEvt, c->Port, evt.Seq, 0, NULL, 0);
                if (InterlockedExchange(&c->state, st) != st) {
                    if (c->stateCb)
                        c->stateCb(c->Port, (VCAM_CAMERA_STATE)st, c->cbCtx);
                }
            } else {
                VcamReply(c->hEvt, c->Port, evt.Seq, 0, NULL, 0);
            }
        } else if (evt.Kind == VCAM_APP_EVT_DATA_OUT) {
            VcamReply(c->hEvt, c->Port, evt.Seq, 0, NULL, 0);
        } else {
            VcamReply(c->hEvt, c->Port, evt.Seq, 0x00000004UL , NULL, 0);
        }
    }
    return 0;
}


static LONG CamStopLocked(void)
{
    LONG rmFail = 0;
    InterlockedExchange(&g_Cam.quit, 1);
    if (g_Cam.hEvt != NULL && g_Cam.hEvt != INVALID_HANDLE_VALUE) {
        CancelIoEx(g_Cam.hEvt, NULL);
        if (g_Cam.hEvtTh != NULL) {
            WaitForSingleObject(g_Cam.hEvtTh, 2000);
            CloseHandle(g_Cam.hEvtTh);
            g_Cam.hEvtTh = NULL;
        }
        CloseHandle(g_Cam.hEvt);
        g_Cam.hEvt = INVALID_HANDLE_VALUE;
    }
    if (g_Cam.hBus != NULL && g_Cam.hBus != INVALID_HANDLE_VALUE) {
        if (DoRemoveCameraIoctl(g_Cam.hBus, g_Cam.Port, g_Cam.HubType) != 0) {
            rmFail = 1;
            if (VcamDetach(g_Cam.hBus, g_Cam.Port) != 0) rmFail = 2;
        }
        CloseVcamBus(g_Cam.hBus);
        g_Cam.hBus = INVALID_HANDLE_VALUE;
    }
    if (g_Cam.Pay != NULL) { HeapFree(GetProcessHeap(), 0, g_Cam.Pay); g_Cam.Pay = NULL; g_Cam.PayCap = 0; }
    g_Cam.used = 0;
    return rmFail;
}



LONG VCamCameraAdd(const VCAM_CAMERA_DESC *desc, ULONG *outPort)
{
    if (desc == NULL) return 0xC000000D;
    CamLock();
    if (g_Cam.used) { CamUnlock(); return 0xC0000035; }   

    ULONG port = (ULONG)desc->Port;
    if (port > 16) { CamUnlock(); return 0xC000000D; }

    ULONG hubType = desc->Usb3 ? 2 : 1;
    ULONG w = (desc->Width  > 0) ? (ULONG)desc->Width  : (hubType == 2 ? 3840 : 1920);
    ULONG h = (desc->Height > 0) ? (ULONG)desc->Height : (hubType == 2 ? 2160 : 1080);
    ULONG f = (desc->Fps    > 0) ? (ULONG)desc->Fps    : 30;
    if (w < 160) w = 160; if (w > 7680) w = 7680;
    if (h < 120) h = 120; if (h > 4320) h = 4320;
    if (f < 1)   f = 1;   if (f > 240)  f = 240;
    if (w & 1UL) w--;
    if (h & 1UL) h--;

    WCHAR defName[80];
    const WCHAR *name = desc->Name;
    if (name == NULL || name[0] == L'\0') {
        _snwprintf_s(defName, _countof(defName), _TRUNCATE,
                     L"H264 Passthrough Camera (%ux%u@%u)", w, h, f);
        name = defName;
    }

    HANDLE hBus = OpenVcamBus();
    if (hBus == INVALID_HANDLE_VALUE) { CamUnlock(); return 0xC0000001; }

    VCAM_APP_DEVICE_CONFIG ac;
    memset(&ac, 0, sizeof(ac));
    ac.Port = port;                  
    ac.HubType = hubType;
    ac.Vid = 0xBB10;
    ac.Pid = 0xCC10;
    ac.DeviceDescLen = VCAM_APP_DEVDESC_LEN;
    if (hubType == 2) {
        memcpy(ac.DeviceDesc, g_UvcDeviceSS, 18);
        ac.ConfigDescLen = BuildCfgSS(ac.ConfigDesc, w, h, f, UVC_FMT_H264);
    } else {
        memcpy(ac.DeviceDesc, g_UvcDeviceHS, 18);
        ac.ConfigDescLen = BuildCfgHS(ac.ConfigDesc, w, h, f, UVC_FMT_H264);
    }
    /* 设备无关传输参数：H.264 是压缩格式，一帧字节上界取 W*H。 */
    ac.MaxTransferBytes = (ULONG)w * (ULONG)h;
    ac.TransferPeriodUs = (f > 0) ? (1000000UL / (ULONG)f) : 33333UL;
    
    ac.StringCount = 3;
    ac.Strings[0].Index = 0;
    ac.Strings[0].LangId = 0x0409;
    ac.Strings[0].DataLen = 4;
    ac.Strings[0].Data[0] = 4;
    ac.Strings[0].Data[1] = 3;
    ac.Strings[0].Data[2] = 0x09;
    ac.Strings[0].Data[3] = 0x04;
    FillStringEntry(&ac.Strings[1], 1, 0x0409, L"VCamProject");
    FillStringEntry(&ac.Strings[2], 2, 0x0409, name);

    ULONG realPort = 0;
    LONG r = VcamAttach(hBus, &ac, &realPort);
    if (r != 0 || realPort == 0) {
        CloseVcamBus(hBus);
        CamUnlock();
        return (r != 0) ? r : 0xC0000001;
    }

    g_Cam.Port = realPort;
    g_Cam.HubType = hubType;
    g_Cam.W = w; g_Cam.H = h; g_Cam.Fps = f;
    g_Cam.quit = 0;
    g_Cam.state = (LONG)VCAM_CAM_STATE_CLOSED;
    g_Cam.hBus = hBus;
    g_Cam.hEvt = INVALID_HANDLE_VALUE;
    g_Cam.hEvtTh = NULL;
    g_Cam.stateCb = desc->StateCallback;
    g_Cam.cbCtx = desc->CbCtx;
    g_Cam.used = 1;

    g_Cam.hEvt = OpenVcamBus();
    if (g_Cam.hEvt == INVALID_HANDLE_VALUE) {
        CamStopLocked();
        CamUnlock();
        return 0xC0000001;
    }
    g_Cam.hEvtTh = CreateThread(NULL, 0, EvtThread, &g_Cam, 0, NULL);
    if (g_Cam.hEvtTh == NULL) {
        CamStopLocked();
        CamUnlock();
        return 0xC0000001;
    }

    CamUnlock();
    if (outPort) *outPort = realPort;
    return 0;
}

LONG VCamCameraRemove(ULONG port)
{
    LONG fail;
    CamLock();
    if (!g_Cam.used || (port != 0 && port != g_Cam.Port)) { CamUnlock(); return 0xC000000D; }
    fail = CamStopLocked();
    CamUnlock();
    return fail ? 0xC0000001 : 0;
}

LONG VCamCameraPushFrame(ULONG port, const void *frame, ULONG bytes)
{
    LONG r;
    CamLock();
    if (!g_Cam.used || port != g_Cam.Port || frame == NULL) { CamUnlock(); return 0xC000000D; }
    if (bytes == 0 || bytes > g_Cam.W * g_Cam.H) { CamUnlock(); return 0xC000000D; }

    
    if (g_Cam.Pay == NULL) {
        /* 缓冲里现在放的是【切包后】的数据：每个等时包额外 6 字节头，
         * 按最坏情况（每 1018 字节负载一个包）预留头部空间。 */
        SIZE_T frameCap = (SIZE_T)g_Cam.W * g_Cam.H * 2ULL;
        SIZE_T maxPkts  = frameCap / 1018ULL + 2ULL;
        g_Cam.PayCap = (ULONG)(sizeof(VCAM_ISO_PUSH_INPUT) - 1 + frameCap
                               + maxPkts * 6ULL + 64ULL);
        g_Cam.Pay = (UCHAR *)HeapAlloc(GetProcessHeap(), 0, g_Cam.PayCap);
        if (g_Cam.Pay == NULL) { g_Cam.PayCap = 0; CamUnlock(); return 0xC000009A; }
    }
    r = DoPushIso(g_Cam.hBus, (PVCAM_ISO_PUSH_INPUT)g_Cam.Pay, g_Cam.PayCap,
                  g_Cam.Port, g_Cam.Fps, (const UCHAR *)frame, bytes);
    {
        static ULONG    s_ok = 0, s_fail = 0;
        static LONG     s_lastErr = 0;
        static ULONGLONG s_t0 = 0;
        ULONGLONG now = GetTickCount64();
        if (s_t0 == 0) s_t0 = now;
        if (r == 0) ++s_ok; else { ++s_fail; s_lastErr = (LONG)r; }
        if (now - s_t0 >= 1000ULL) {
            fprintf(stderr, "[stat] win=%llums ok=%u fail=%u lastErr=0x%08lX fps=%.2f\n",
                    (unsigned long long)(now - s_t0), s_ok, s_fail,
                    (unsigned long)s_lastErr, s_ok * 1000.0 / (double)(now - s_t0));
            fflush(stderr);
            s_t0 = now; s_ok = 0; s_fail = 0;
        }
    }
    CamUnlock();
    return r;
}

LONG VCamCameraGetStreamCfg(ULONG port, VCAM_STREAM_CFG *cfg)
{
    CamLock();
    if (!g_Cam.used || port != g_Cam.Port || cfg == NULL) { CamUnlock(); return 0xC000000D; }

    /* 驱动已是纯总线、不再保存 UVC 协商结果：这里直接用本库槽位里维护的值。
     * 本摄像头只声明 H.264 一种格式，不存在"主机选定哪个索引"的问题。 */
    memset(cfg, 0, sizeof(*cfg));
    cfg->Format      = VCAM_FMT_H264;
    cfg->NumFormats  = 1;
    cfg->FormatIndex = 1;
    cfg->Width       = g_Cam.W;
    cfg->Height      = g_Cam.H;
    cfg->Fps         = g_Cam.Fps;
    cfg->Streaming   = (g_Cam.state == (LONG)VCAM_CAM_STATE_OPENED) ? 1UL : 0UL;
    CamUnlock();
    return 0;
}

ULONG VCamCameraFrameBytes(ULONG port)
{
    ULONG n = 0;
    CamLock();
    if (g_Cam.used && port == g_Cam.Port) n = g_Cam.W * g_Cam.H;
    CamUnlock();
    return n;
}
