

#ifndef VCAM_APP_API_H
#define VCAM_APP_API_H

#include <windows.h>
#include <winioctl.h>
#include <usb.h>

#ifdef __cplusplus
extern "C" {
#endif

#define IOCTL_VCAM_APP_ATTACH     0x00222080UL
#define IOCTL_VCAM_APP_DETACH     0x00222084UL
#define IOCTL_VCAM_APP_GET_EVENT  0x00222088UL
#define IOCTL_VCAM_APP_REPLY      0x0022208CUL
#define IOCTL_VCAM_APP_PUSH       0x00222090UL

#define VCAM_APP_DATA_MAX         1024
#define VCAM_APP_CFG_MAX          2048
#define VCAM_APP_STR_MAX          254
#define VCAM_APP_STRING_MAX       8
#define VCAM_APP_DEVDESC_LEN      18

#define VCAM_APP_STRIDX_RESERVED        0xFF
#define VCAM_APP_TYPEID_HID_REPORT      0x0022
#define VCAM_APP_TYPEID_HID_PHYSICAL    0x0023

#define VCAM_APP_EVT_CTRL         1
#define VCAM_APP_EVT_DATA_OUT     2
#define VCAM_APP_EVT_ISO_FETCH    3   /* PULL：驱动索取数据（见 driver.h） */

/* 等时数据模式（VCAM_APP_DEVICE_CONFIG.IsoMode；与 driver.h 一致） */
#define VCAM_ISO_MODE_PUSH        0
#define VCAM_ISO_MODE_PULL        1

typedef struct _VCAM_APP_STRING_ENTRY {
    USHORT LangId;
    USHORT DataLen;
    UCHAR  Index;
    UCHAR  Data[VCAM_APP_STR_MAX];
} VCAM_APP_STRING_ENTRY, *PVCAM_APP_STRING_ENTRY;

typedef struct _VCAM_APP_DEVICE_CONFIG {
    ULONG  Port;
    ULONG  HubType;
    USHORT Vid;
    USHORT Pid;
    ULONG  DeviceDescLen;
    ULONG  ConfigDescLen;
    ULONG  StringCount;
    ULONG  MaxTransferBytes;
    ULONG  TransferPeriodUs;
    ULONG  IsoMode;
    UCHAR  DeviceDesc[VCAM_APP_DEVDESC_LEN];
    UCHAR  ConfigDesc[VCAM_APP_CFG_MAX];
    VCAM_APP_STRING_ENTRY Strings[VCAM_APP_STRING_MAX];
} VCAM_APP_DEVICE_CONFIG, *PVCAM_APP_DEVICE_CONFIG;

typedef struct _VCAM_APP_ATTACH_RESULT {
    LONG   Result;
    ULONG  Port;
} VCAM_APP_ATTACH_RESULT, *PVCAM_APP_ATTACH_RESULT;

typedef struct _VCAM_APP_DETACH_INPUT {
    ULONG Port;
    ULONG HubType;
} VCAM_APP_DETACH_INPUT, *PVCAM_APP_DETACH_INPUT;

typedef struct _VCAM_APP_EVENT {
    ULONG  Seq;
    ULONG  Kind;
    UCHAR  Setup[8];
    UCHAR  EpAddr;
    UCHAR  Reserved0;
    USHORT Reserved1;
    ULONG  DataLen;
    UCHAR  Data[VCAM_APP_DATA_MAX];
} VCAM_APP_EVENT, *PVCAM_APP_EVENT;

typedef struct _VCAM_APP_REPLY {
    ULONG  Port;
    ULONG  Seq;
    ULONG  UsbdStatus;
    ULONG  DataLen;
    UCHAR  Data[VCAM_APP_DATA_MAX];
} VCAM_APP_REPLY, *PVCAM_APP_REPLY;

typedef struct _VCAM_APP_PUSH_INPUT {
    ULONG  Port;
    UCHAR  EpAddr;
    UCHAR  Reserved[3];
    ULONG  DataLen;
    UCHAR  Data[VCAM_APP_DATA_MAX];
} VCAM_APP_PUSH_INPUT, *PVCAM_APP_PUSH_INPUT;

static inline HANDLE OpenVcamBus(VOID)
{
    return CreateFileA("\\\\.\\VCamBus",
        GENERIC_READ | GENERIC_WRITE, 0, NULL,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
}
static inline VOID CloseVcamBus(HANDLE h) { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }

static inline LONG VcamAttach(HANDLE h, const VCAM_APP_DEVICE_CONFIG *cfg,
                              ULONG *outPort)
{
    union { VCAM_APP_DEVICE_CONFIG c; VCAM_APP_ATTACH_RESULT r; } buf;
    DWORD returned = 0; BOOL ok;
    memcpy(&buf.c, cfg, sizeof(VCAM_APP_DEVICE_CONFIG));
    ok = DeviceIoControl(h, IOCTL_VCAM_APP_ATTACH,
                         &buf, sizeof(buf.c),
                         &buf, sizeof(buf),
                         &returned, NULL);
    if (!ok) return (LONG)0xC0000001;
    if (outPort) *outPort = buf.r.Port;
    return buf.r.Result;
}

static inline LONG VcamDetach(HANDLE h, ULONG port)
{
    VCAM_APP_DETACH_INPUT in = { port, 0 };
    DWORD returned = 0;
    if (!DeviceIoControl(h, IOCTL_VCAM_APP_DETACH,
                         &in, sizeof(in), NULL, 0, &returned, NULL))
        return (LONG)0xC0000001;
    return 0;
}

static inline LONG VcamGetEvent(HANDLE h, VCAM_APP_EVENT *evtOut)
{
    DWORD returned = 0;
    if (!DeviceIoControl(h, IOCTL_VCAM_APP_GET_EVENT,
                         NULL, 0,
                         evtOut, sizeof(VCAM_APP_EVENT),
                         &returned, NULL)) {
        DWORD e = GetLastError();
        if (e == ERROR_OPERATION_ABORTED) return (LONG)0xC0000120L;
        return (LONG)0xC0000001L;
    }
    return 0;
}

static inline LONG VcamGetEventEx(HANDLE h, ULONG port, VCAM_APP_EVENT *evtOut)
{
    ULONG in = port;
    DWORD returned = 0;
    if (!DeviceIoControl(h, IOCTL_VCAM_APP_GET_EVENT,
                         &in, sizeof(in),
                         evtOut, sizeof(VCAM_APP_EVENT),
                         &returned, NULL)) {
        DWORD e = GetLastError();
        if (e == ERROR_OPERATION_ABORTED) return (LONG)0xC0000120L;
        return (LONG)0xC0000001L;
    }
    if (returned < sizeof(VCAM_APP_EVENT)) return (LONG)0xC0000001L;
    return 0;
}

static inline LONG VcamReply(HANDLE h, ULONG port, ULONG seq,
                             ULONG usbdStatus, const void *data, ULONG dataLen)
{
    VCAM_APP_REPLY r; DWORD returned = 0;
    if (dataLen > VCAM_APP_DATA_MAX) return (LONG)0xC000000DL;
    memset(&r, 0, sizeof(r));
    r.Port = port; r.Seq = seq; r.UsbdStatus = usbdStatus; r.DataLen = dataLen;
    if (dataLen) memcpy(r.Data, data, dataLen);
    if (!DeviceIoControl(h, IOCTL_VCAM_APP_REPLY,
                         &r, (DWORD)(sizeof(r) - VCAM_APP_DATA_MAX + dataLen),
                         NULL, 0, &returned, NULL))
        return (LONG)0xC0000001L;
    return 0;
}

static inline LONG VcamPush(HANDLE h, ULONG port, UCHAR epAddr,
                            const void *data, ULONG dataLen)
{
    VCAM_APP_PUSH_INPUT p; DWORD returned = 0;
    if (dataLen > VCAM_APP_DATA_MAX) return (LONG)0xC000000DL;
    memset(&p, 0, sizeof(p));
    p.Port = port; p.EpAddr = epAddr; p.DataLen = dataLen;
    if (dataLen) memcpy(p.Data, data, dataLen);
    if (!DeviceIoControl(h, IOCTL_VCAM_APP_PUSH,
                         &p, (DWORD)(sizeof(p) - VCAM_APP_DATA_MAX + dataLen),
                         NULL, 0, &returned, NULL))
        return (LONG)0xC0000001L;
    return 0;
}

#ifdef __cplusplus
}
#endif
#endif
