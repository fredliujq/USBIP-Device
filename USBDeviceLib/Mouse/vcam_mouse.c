/* vcam_mouse.c —— 用户态 HID 虚拟鼠标静态库实现（mouse_static.lib）
 *
 * 从原 Mouse\Source.c（VMouse.exe 命令行程序）库化：
 *   - CLI 解析/交互控制台移到 App\MouseApp（GUI+CLI 程序）
 *   - 多设备：内部 slot 表（port 1..16），每 slot 独立 bus 句柄 + 事件线程
 *   - 事件线程用独立 HANDLE 发起 GetEvent/Reply（避免与 PUSH 共用同步
 *     句柄造成 FILE_OBJECT 串行化互锁——见原 Source.c L390 注释）
 *   - 槽位维护当前按键状态 curBtns：Down/Up 精确置位/清位，
 *     Move/Wheel 报表携带当前按键 → 支持按住左键拖动
 *
 * HID 设备要点（沿袭原实现）：
 *   - Interface SubClass=0/Protocol=0（NonBoot）：Boot 模式会强制 3 字节
 *     报告，与本设备 4 字节报告（buttons+X+Y+wheel）不匹配 → Code 10
 *   - HID Report Descriptor (0x22) 经 Strings[Index=0xFF, LangId=0x0022]
 *     保留条目提交，驱动 Standard GET_DESCRIPTOR 直接应答（无事件竞态）
 *   - bInterval=4（HS 语义 1ms 轮询）：保证停车读消费速率 ≥ PUSH 节拍，
 *     位移 1:1（bInterval=10 时报告丢失 17%~42%）
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "vcam_app_api.h"
#include "vcam_mouse.h"

#define IOCTL_VCAM_REMOVE_DEVICE 0x220440UL

/* ---- 52 字节 HID Boot Mouse 报告描述符 ---- */
static const UCHAR g_HidReportDesc[] = {
    0x05, 0x01,     /* USAGE_PAGE (Generic Desktop)           */
    0x09, 0x02,     /* USAGE (Mouse)                          */
    0xA1, 0x01,     /* COLLECTION (Application)               */
    0x09, 0x01,     /*   USAGE (Pointer)                      */
    0xA1, 0x00,     /*   COLLECTION (Physical)                */
    0x05, 0x09,     /*     USAGE_PAGE (Button)                */
    0x19, 0x01,     /*     USAGE_MINIMUM (Button 1)           */
    0x29, 0x03,     /*     USAGE_MAXIMUM (Button 3)           */
    0x15, 0x00,     /*     LOGICAL_MINIMUM (0)                */
    0x25, 0x01,     /*     LOGICAL_MAXIMUM (1)                */
    0x95, 0x03,     /*     REPORT_COUNT (3)                   */
    0x75, 0x01,     /*     REPORT_SIZE (1)                    */
    0x81, 0x02,     /*     INPUT (Data,Var,Abs)               */
    0x95, 0x01,     /*     REPORT_COUNT (1)                   */
    0x75, 0x05,     /*     REPORT_SIZE (5)                    */
    0x81, 0x03,     /*     INPUT (Cnst,Var,Abs) —— padding    */
    0x05, 0x01,     /*     USAGE_PAGE (Generic Desktop)       */
    0x09, 0x30,     /*     USAGE (X)                          */
    0x09, 0x31,     /*     USAGE (Y)                          */
    0x09, 0x38,     /*     USAGE (Wheel)                      */
    0x15, 0x81,     /*     LOGICAL_MINIMUM (-127)             */
    0x25, 0x7F,     /*     LOGICAL_MAXIMUM (127)              */
    0x75, 0x08,     /*     REPORT_SIZE (8)                    */
    0x95, 0x03,     /*     REPORT_COUNT (3)                   */
    0x81, 0x06,     /*     INPUT (Data,Var,Rel)               */
    0xC0,           /*   END_COLLECTION                       */
    0xC0            /* END_COLLECTION                         */
}; /* 52 bytes */

/* 18B 设备描述符 */
static const UCHAR g_DeviceDesc[18] = {
    18, 0x01,
    0x00, 0x02,                 /* bcdUSB=2.00              */
    0x00, 0x00, 0x00,           /* DeviceClass/Sub/Prot=0   */
    0x08,                       /* bMaxPacketSize0=8        */
    0x34, 0x12,                 /* idVendor=0x1234          */
    0x78, 0x56,                 /* idProduct=0x5678         */
    0x00, 0x01,                 /* bcdDevice=1.00           */
    0x01, 0x02, 0x00,           /* iManufacturer=1, iProduct=2, iSerial=0 */
    0x01                        /* bNumConfigurations=1     */
};

/* 34B 配置描述符（9 + 9 + 9 + 7） */
#pragma pack(push, 1)
typedef struct _MouseCfgDesc_t {
    UCHAR cfg[9];
    UCHAR ifc[9];       /* HID class 3, SubClass=0 NonBoot */
    UCHAR hid[9];       /* HID 1.11, Report desc type 0x22 len=52 */
    UCHAR ep[7];        /* Interrupt IN 0x81 4B, bInterval=4 (HS:1ms) */
} MouseCfgDesc_t;
#pragma pack(pop)
static const MouseCfgDesc_t g_CfgDesc = {
    { 9, 2, 34, 0, 1, 1, 0, 0xA0, 50 },
    { 9, 4, 0, 0, 1, 0x03, 0x00, 0x00, 0 },
    { 9, 0x21, 0x11, 0x01, 0, 1, 0x22, sizeof(g_HidReportDesc), 0 },
    { 7, 5, 0x81, 0x03, 0x04, 0x00, 4 }
};

static const UCHAR g_String0[4] = { 4, 3, 0x09, 0x04 };  /* LANGID=0x0409 */

/* ---- 每鼠标运行时槽位 ---- */
typedef struct _MouseSlot {
    int          used;
    ULONG        Port;
    volatile LONG quit;
    volatile UCHAR curBtns;  /* 当前按下按键位（bit0=L,1=R,2=M），随报表发送 */
    HANDLE       hBus;       /* PUSH 用（调用线程） */
    HANDLE       hEvt;       /* GetEvent/Reply 专用（独立句柄防互锁） */
    HANDLE       hThread;
    ULONGLONG    addTick;    /* Add 时刻，首次动作前补足 HID 就绪时间 */
} MouseSlot;

static MouseSlot        g_MSlots[17];   /* 0 弃用，1..16 */
static CRITICAL_SECTION g_MCs;
static int              g_MCsInit = 0;

static void MLock(void)   { if (!g_MCsInit) { InitializeCriticalSection(&g_MCs); g_MCsInit = 1; } EnterCriticalSection(&g_MCs); }
static void MUnlock(void) { LeaveCriticalSection(&g_MCs); }

static LONG DoRemoveIoctl(MouseSlot *s);

static void FillStringEntry(VCAM_APP_STRING_ENTRY *e, UCHAR index,
                            USHORT langId, const WCHAR *wsz)
{
    int wlen = (int)wcslen(wsz);
    int bytes = 2 + wlen * 2;
    e->Index = index; e->LangId = langId;
    if (bytes > VCAM_APP_STR_MAX) bytes = VCAM_APP_STR_MAX;
    e->DataLen = (USHORT)bytes;
    e->Data[0] = (UCHAR)bytes;
    e->Data[1] = 0x03;
    memcpy(e->Data + 2, wsz, bytes - 2);
}

/* HID CTRL class 请求（事件路径兜底；描述符主路径由驱动保留缓存直答） */
static int HandleHidCtrl(const UCHAR setup[8],
                         UCHAR *replyBuf, ULONG *replyLen)
{
    UCHAR  bmReqType = setup[0];
    UCHAR  bReq      = setup[1];
    USHORT wValue, wLen;
    memcpy(&wValue, setup + 2, 2);
    memcpy(&wLen,   setup + 6, 2);

    if ((bmReqType & 0x7F) != 0x21 && (bmReqType & 0x7F) != 0xA1)
        return -1;

    switch (bReq) {
    case 0x06: { /* HID GET_DESCRIPTOR */
        UCHAR dType = (UCHAR)(wValue >> 8);
        const UCHAR *src = NULL;
        ULONG srcLen = 0;
        switch (dType) {
        case 0x21: src = g_CfgDesc.hid;   srcLen = sizeof(g_CfgDesc.hid);          break;
        case 0x22: src = g_HidReportDesc; srcLen = (ULONG)sizeof(g_HidReportDesc); break;
        default:   return -1;
        }
        ULONG n = (wLen < srcLen) ? wLen : srcLen;
        memcpy(replyBuf, src, n);
        *replyLen = n;
        return 0;
    }
    case 0x01: { /* GET_REPORT —— 4B 输入报表，初始全 0 */
        static const UCHAR def[4] = { 0, 0, 0, 0 };
        ULONG n = 4;
        if (wLen < n) n = wLen;
        memcpy(replyBuf, def, n);
        *replyLen = n;
        return 0;
    }
    case 0x02:   replyBuf[0] = 1; *replyLen = 1; return 0;  /* GET_PROTOCOL: report */
    case 0x03:   replyBuf[0] = 0; *replyLen = 1; return 0;  /* GET_IDLE */
    case 0x09:                                    /* SET_REPORT */
    case 0x0A:                                    /* SET_IDLE */
    case 0x0B:   *replyLen = 0; return 0;         /* SET_PROTOCOL */
    default:     return -1;
    }
}

/* 推一条 4B HID 报表：buttons + X/Y 相对 + wheel（buttons 取槽位当前状态） */
static LONG PushReport(MouseSlot *s, CHAR dx, CHAR dy, CHAR wheel)
{
    UCHAR rep[4];
    rep[0] = s->curBtns;
    rep[1] = (UCHAR)dx;
    rep[2] = (UCHAR)dy;
    rep[3] = (UCHAR)wheel;
    return VcamPush(s->hBus, s->Port, 0x81, rep, 4);
}

/* 事件应答线程：无限循环 GetEvent → Reply */
static DWORD WINAPI EvtThread(LPVOID param)
{
    MouseSlot *s = (MouseSlot *)param;
    VCAM_APP_EVENT evt;
    UCHAR replyData[VCAM_APP_DATA_MAX];
    while (InterlockedCompareExchange(&s->quit, 0, 0) == 0) {
        /* 1.0.18.111：按端口取事件（同 Camera 库，多设备必须带 Port） */
        LONG r = VcamGetEventEx(s->hEvt, s->Port, &evt);
        if (r == 0xC0000120L) break;      /* cancelled（正在退出） */
        if (r != 0) { Sleep(10); continue; }
        if (evt.Kind == VCAM_APP_EVT_CTRL) {
            /* 1.0.18.106：驱动将 SET_INTERFACE 也转应用层（相机状态通知），
             * 鼠标也会收到，直接 SUCCESS 应答（HID 通常无 alt 切换，安全兜底） */
            if (evt.Setup[1] == 0x0B) {
                VcamReply(s->hEvt, s->Port, evt.Seq, 0, NULL, 0);
                continue;
            }
            ULONG rLen = 0;
            int st = HandleHidCtrl(evt.Setup, replyData, &rLen);
            if (st == 0) VcamReply(s->hEvt, s->Port, evt.Seq, 0, replyData, rLen);
            else         VcamReply(s->hEvt, s->Port, evt.Seq, 0x00000004UL /* STALL */, NULL, 0);
        } else if (evt.Kind == VCAM_APP_EVT_DATA_OUT) {
            VcamReply(s->hEvt, s->Port, evt.Seq, 0, NULL, 0);
        } else {
            VcamReply(s->hEvt, s->Port, evt.Seq, 0x00000004UL, NULL, 0);
        }
    }
    return 0;
}

/* 首次动作前补足 HID 就绪等待（hidclass+mouhid+mouclass 链就绪约 2.5s，
 * 否则第一份报表可能被丢弃 → 位移比输入少） */
static void WaitHidReady(MouseSlot *s)
{
    const ULONGLONG readyMs = 2500;
    ULONGLONG now = GetTickCount64();
    ULONGLONG elapsed = now - s->addTick;
    if (elapsed < readyMs) Sleep((DWORD)(readyMs - elapsed));
}

/* 相对移动切成 ≤5px 小步 + 14ms 间隔：
 * 1) 低于指针加速阈值(6/10) → 净位移 ≈ 输入 1:1；
 * 2) 肉眼可见平滑滑动 */
static void PushMoveSteps(MouseSlot *s, int dx, int dy)
{
    while (dx != 0 || dy != 0) {
        CHAR x = 0, y = 0;
        if      (dx >= +5) { x = (CHAR)+5; dx -= 5; }
        else if (dx <= -5) { x = (CHAR)-5; dx += 5; }
        else               { x = (CHAR)dx;   dx = 0;  }
        if      (dy >= +5) { y = (CHAR)+5; dy -= 5; }
        else if (dy <= -5) { y = (CHAR)-5; dy += 5; }
        else               { y = (CHAR)dy;   dy = 0;  }
        PushReport(s, x, y, 0);
        Sleep(14);
    }
}

/* IOCTL_VCAM_REMOVE_DEVICE（驱动 1.0.18.97+ 统一清理路径） */
static LONG DoRemoveIoctl(MouseSlot *s)
{
#pragma pack(push, 1)
    struct { ULONG Port; ULONG HubType; } in;
#pragma pack(pop)
    DWORD ret = 0;
    HANDLE h = OpenVcamBus();
    if (h == INVALID_HANDLE_VALUE) return 0xC0000001;
    in.Port = s->Port; in.HubType = 1UL;    /* 鼠标固定 Hub20 */
    BOOL ok = DeviceIoControl(h, IOCTL_VCAM_REMOVE_DEVICE,
                              &in, sizeof(in), NULL, 0, &ret, NULL);
    CloseVcamBus(h);
    return ok ? 0 : 0xC0000001;
}

/* ---- 停一个 slot：cancel → close(hEvt) → REMOVE IOCTL → close(hBus) ----
 * 返回 0=完全成功；非 0=remove 阶段失败（调用方 VcamDetach 兜底） */
static LONG SlotStop(MouseSlot *s)
{
    LONG rmFail = 0;
    InterlockedExchange(&s->quit, 1);
    if (s->hEvt != NULL && s->hEvt != INVALID_HANDLE_VALUE) {
        CancelIoEx(s->hEvt, NULL);          /* 取消挂起的 GetEvent */
        CloseHandle(s->hEvt);
        s->hEvt = INVALID_HANDLE_VALUE;
    }
    if (DoRemoveIoctl(s) != 0) rmFail = 1;
    if (s->hBus != NULL && s->hBus != INVALID_HANDLE_VALUE) {
        CloseVcamBus(s->hBus);
        s->hBus = INVALID_HANDLE_VALUE;
    }
    if (s->hThread != NULL) {
        WaitForSingleObject(s->hThread, 2000);
        CloseHandle(s->hThread);
        s->hThread = NULL;
    }
    if (rmFail) {
        /* 兜底：独立句柄 VcamDetach（5 原语） */
        HANDLE h2 = OpenVcamBus();
        if (h2 != INVALID_HANDLE_VALUE) {
            VcamDetach(h2, s->Port);
            CloseVcamBus(h2);
        }
    }
    s->used = 0;
    return rmFail;
}

/* ============================ 导出接口 ============================ */

LONG VCamMouseAdd(const VCAM_MOUSE_DESC *desc, ULONG *outPort)
{
    if (desc == NULL) return 0xC000000D;
    MLock();

    ULONG port = (ULONG)desc->Port;
    if (port > 16) { MUnlock(); return 0xC000000D; }
    MouseSlot *s = (port == 0) ? NULL : &g_MSlots[port];
    if (port != 0 && s->used) { MUnlock(); return 0xC0000035; }

    const wchar_t *mfg  = desc->Mfg  ? desc->Mfg  : L"VCamProject";
    const wchar_t *name = desc->Name ? desc->Name : L"VMouse Virtual USB HID";
    ULONG hubType = desc->Usb3 ? 2 : 1;

    HANDLE hBus = OpenVcamBus();
    if (hBus == INVALID_HANDLE_VALUE) { MUnlock(); return 0xC0000001; }

    VCAM_APP_DEVICE_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.Port = port;                 /* 0=auto */
    cfg.HubType = hubType;
    cfg.Vid = 0x1234;
    cfg.Pid = 0x5678;
    cfg.DeviceDescLen = 18;
    cfg.ConfigDescLen = 34;
    cfg.StringCount = 4;             /* 0=LANGID 1=Mfg 2=Prod 3=保留(Report Desc) */
    memcpy(cfg.DeviceDesc, g_DeviceDesc, 18);
    memcpy(cfg.ConfigDesc, &g_CfgDesc, 34);
    {
        VCAM_APP_STRING_ENTRY *e;
        e = &cfg.Strings[0]; e->Index = 0; e->LangId = 0x0409;
        e->DataLen = 4; memcpy(e->Data, g_String0, 4);
        FillStringEntry(&cfg.Strings[1], 1, 0x0409, mfg);
        FillStringEntry(&cfg.Strings[2], 2, 0x0409, name);
        e = &cfg.Strings[3];         /* 保留条目：驱动 GET_DESCRIPTOR(0x22) 直答源 */
        e->Index   = VCAM_APP_STRIDX_RESERVED;
        e->LangId  = VCAM_APP_TYPEID_HID_REPORT;
        e->DataLen = (USHORT)sizeof(g_HidReportDesc);
        memcpy(e->Data, g_HidReportDesc, sizeof(g_HidReportDesc));
    }

    ULONG realPort = 0;
    LONG r = VcamAttach(hBus, &cfg, &realPort);
    if (r != 0 || realPort == 0) {
        CloseVcamBus(hBus);
        MUnlock();
        return (r != 0) ? r : 0xC0000001;
    }
    if (port == 0) s = &g_MSlots[realPort];

    s->Port = realPort;
    s->quit = 0;
    s->curBtns = 0;
    s->hBus = hBus;
    s->addTick = GetTickCount64();
    s->used = 1;

    /* 事件线程：独立句柄，避免与 PUSH 同步句柄互锁 */
    s->hEvt = OpenVcamBus();
    if (s->hEvt == INVALID_HANDLE_VALUE) {
        CloseVcamBus(hBus);
        s->used = 0;
        MUnlock();
        return 0xC0000001;
    }
    s->hThread = CreateThread(NULL, 0, EvtThread, s, 0, NULL);
    if (s->hThread == NULL) {
        CloseHandle(s->hEvt);
        CloseVcamBus(hBus);
        s->used = 0;
        MUnlock();
        return 0xC0000001;
    }
    MUnlock();
    if (outPort) *outPort = realPort;
    return 0;
}

LONG VCamMouseRemove(ULONG port)
{
    if (port > 16) return 0xC000000D;
    MLock();
    LONG anyFail = 0;
    if (port == 0) {
        for (ULONG i = 1; i <= 16; i++) {
            if (g_MSlots[i].used && SlotStop(&g_MSlots[i]) != 0) anyFail = 1;
        }
    } else if (g_MSlots[port].used) {
        if (SlotStop(&g_MSlots[port]) != 0) anyFail = 1;
    }
    MUnlock();
    return anyFail ? 0xC0000001 : 0;
}

static MouseSlot *FindSlot(ULONG port)
{
    /* 调用方需持锁 */
    if (port == 0 || port > 16) return NULL;
    return g_MSlots[port].used ? &g_MSlots[port] : NULL;
}

LONG VCamMouseMove(ULONG port, int dx, int dy)
{
    MLock();
    MouseSlot *s = FindSlot(port);
    if (s == NULL) { MUnlock(); return 0xC000000D; }
    WaitHidReady(s);
    PushMoveSteps(s, dx, dy);
    MUnlock();
    return 0;
}

LONG VCamMouseWheel(ULONG port, int notches)
{
    MLock();
    MouseSlot *s = FindSlot(port);
    if (s == NULL) { MUnlock(); return 0xC000000D; }
    WaitHidReady(s);
    CHAR step = (notches >= 0) ? (CHAR)1 : (CHAR)-1;
    int n = (notches >= 0) ? notches : -notches;
    for (int i = 0; i < n; i++) {
        PushReport(s, 0, 0, step);
        Sleep(10);
    }
    MUnlock();
    return 0;
}

LONG VCamMouseButtonDown(ULONG port, int buttons)
{
    MLock();
    MouseSlot *s = FindSlot(port);
    if (s == NULL) { MUnlock(); return 0xC000000D; }
    WaitHidReady(s);
    s->curBtns = (UCHAR)((s->curBtns | (buttons & 0x07)) & 0x07);
    PushReport(s, 0, 0, 0);
    MUnlock();
    return 0;
}

LONG VCamMouseButtonUp(ULONG port, int buttons)
{
    MLock();
    MouseSlot *s = FindSlot(port);
    if (s == NULL) { MUnlock(); return 0xC000000D; }
    s->curBtns = (UCHAR)(s->curBtns & ~(buttons & 0x07));
    PushReport(s, 0, 0, 0);
    MUnlock();
    return 0;
}

LONG VCamMouseClick(ULONG port, int button, int count)
{
    if (button != VCAM_MOUSE_BTN_LEFT && button != VCAM_MOUSE_BTN_RIGHT &&
        button != VCAM_MOUSE_BTN_MIDDLE) return 0xC000000D;
    if (count < 1) count = 1;
    MLock();
    MouseSlot *s = FindSlot(port);
    if (s == NULL) { MUnlock(); return 0xC000000D; }
    WaitHidReady(s);
    for (int i = 0; i < count; i++) {
        s->curBtns = (UCHAR)(s->curBtns | (UCHAR)button);
        PushReport(s, 0, 0, 0);
        Sleep(120);
        s->curBtns = (UCHAR)(s->curBtns & (UCHAR)~button);
        PushReport(s, 0, 0, 0);
        Sleep(80);
    }
    MUnlock();
    return 0;
}
