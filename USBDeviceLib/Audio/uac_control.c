/* uac_control.c —— UAC1 类请求应答实现（见 uac_control.h 说明） */
#include "uac_control.h"
#include "uac_tables.h"
#include <string.h>

void UacStateInit(UAC_STATE *st, ULONG rate, ULONG ch, ULONG bits)
{
    if (st == NULL) return;
    st->SampleRate = rate ? rate : 48000UL;
    st->Channels   = ch   ? ch   : 2UL;
    st->Bits       = bits ? bits : 16UL;
    st->Mute       = 0;
    st->Volume     = 0;      /* 0 dB：不衰减 */
}

/* 控制项分类：0 = 不支持（STALL） */
enum { CTL_NONE = 0, CTL_MUTE, CTL_VOLUME, CTL_SAMPFREQ };

/* 【重要】不要依赖 bmRequestType(setup[0]) 判断"是不是 class 请求"：
 * 实测驱动送来的类请求里 setup[0] 是 0x00（wLength 也是 0，长度改由事件的
 * DataLen 指示）—— 若按规范判定"必须是 Class(0xA1)"，所有音量/静音查询都会
 * 被判成不支持并 STALL，表现就是 Windows 里音量滑块显示 0 且不可调。
 * （摄像头那套不受影响，因为它的分发只看 wIndex，不看类型字节。）
 * 因此这里只看【实体/接口 + 控制选择子】；方向由请求码本身决定（见下面
 * UacClassControl：GET_* = 0x81~0x87，SET_* = 0x01~0x05）。 */
static int ClassifyControl(const UCHAR setup[8])
{
    const UCHAR cs    = setup[3];      /* wValue 高字节 = 控制选择子 */
    const UCHAR idxLo = setup[4];      /* wIndex 低字节 = 接口号 / 端点地址 */
    const UCHAR idxHi = setup[5];      /* wIndex 高字节 = 实体 ID */

    /* AudioControl 接口上的 Feature Unit（静音 / 音量）。
     * 【必须同时校验接口号】：只看"实体 ID + 选择子"会撞车 —— 摄像头的 Processing
     * Unit 实体号同样是 2，而它的选择子 0x01/0x02 正好是 亮度 / 对比度（2 字节带
     * 符号）。这类请求一旦被投递到麦克风队列，就会被当成 SET_CUR(Mute)=1 存下来
     * （低字节非零），此后该麦每次音量 SET 都被静音分支抹成 0%（实测症状：系统里
     * 怎么拖，界面上那个音量恒为 0%）。UAC 的 AC 接口号是 0（见 uac_tables.h
     * UAC_IF_AC），实际抓到的 FU 请求 wIndex 也全是 0x0200（if=0, ent=2）。 */
    if (idxHi == UAC_ID_FU && idxLo == UAC_IF_AC) {
        if (cs == UAC_FU_MUTE_CONTROL)   return CTL_MUTE;
        if (cs == UAC_FU_VOLUME_CONTROL) return CTL_VOLUME;
        return CTL_NONE;
    }
    /* AudioStreaming 接口 / 等时 IN 端点上的采样率 */
    if ((idxLo == UAC_IF_AS || idxLo == UAC_EP_ISO_IN) &&
        cs == UAC_AS_SAMPLING_FREQ_CONTROL)
        return CTL_SAMPFREQ;

    return CTL_NONE;
}

/* 按请求类型取"应该返回给主机"的值；size = 该控制项的字节数 */
static void FillValue(int kind, const UAC_STATE *st, UCHAR req, UCHAR *dst, ULONG *size)
{
    switch (kind) {
    case CTL_MUTE:
        dst[0] = st->Mute ? 1 : 0;
        *size  = 1;
        break;
    case CTL_VOLUME: {
        SHORT v = st->Volume;
        if (req == UAC_GET_MIN)      v = (SHORT)0x8000;   /* -128 dB（静音端） */
        else if (req == UAC_GET_MAX) v = 0;               /* 0 dB（不衰减） */
        else if (req == UAC_GET_RES) v = 256;             /* 1 dB */
        dst[0] = (UCHAR)(v & 0xFF);
        dst[1] = (UCHAR)((v >> 8) & 0xFF);
        *size  = 2;
        break;
    }
    case CTL_SAMPFREQ: {
        ULONG r = st->SampleRate;
        dst[0] = (UCHAR)(r & 0xFF);
        dst[1] = (UCHAR)((r >> 8) & 0xFF);
        dst[2] = (UCHAR)((r >> 16) & 0xFF);
        *size  = 3;
        break;
    }
    default:
        *size = 0;
        break;
    }
}

int UacClassControl(UAC_STATE *st, const UCHAR setup[8],
                    UCHAR *buf, ULONG bufLen, ULONG *outLen)
{
    const UCHAR req = setup[1];
    const USHORT wLen = (USHORT)(setup[6] | ((USHORT)setup[7] << 8));
    const int kind = ClassifyControl(setup);
    ULONG size = 0;
    /* wLength 可能为 0（驱动把长度放在事件的 DataLen 里）—— 这时按控制项长度回 */
    const ULONG want = (wLen != 0) ? (ULONG)wLen : 0UL;

    if (outLen == NULL) return -1;
    *outLen = 0;
    if (st == NULL || buf == NULL || bufLen == 0) return -1;
    if (kind == CTL_NONE) return -1;

    /* 方向按【请求码】判断，不看 bmRequestType（实测它可能是 0x00）：
     * UAC 里 SET_* = 0x01~0x05（主机 -> 设备），GET_* = 0x81~0x87（设备 -> 主机）。 */
    const int hostToDev = (req < 0x80);

    /* 主机下发（SET_*） */
    if (req == UAC_SET_CUR || req == UAC_SET_MIN || req == UAC_SET_MAX ||
        req == UAC_SET_RES || req == UAC_SET_MEM) {
        if (!hostToDev) return -1;
        if (kind == CTL_MUTE) {
            if (bufLen < 1) return -1;
            st->Mute = buf[0] ? 1 : 0;
            *outLen = 0;
            return 0;
        }
        if (kind == CTL_VOLUME) {
            if (bufLen < 2) return -1;
            st->Volume = (SHORT)(buf[0] | ((USHORT)buf[1] << 8));
            *outLen = 0;
            return 0;
        }
        if (kind == CTL_SAMPFREQ) {
            if (bufLen < 3) return -1;
            st->SampleRate = (ULONG)buf[0] | ((ULONG)buf[1] << 8) | ((ULONG)buf[2] << 16);
            *outLen = 0;
            return 0;
        }
        return -1;
    }

    /* GET_INFO：答复"支持 GET/SET" */
    if (req == UAC_GET_INFO) {
        buf[0] = 0x03;
        *outLen = 1;
        return 0;
    }

    /* 主机读取（GET_*） */
    if (req == UAC_GET_CUR || req == UAC_GET_MIN || req == UAC_GET_MAX ||
        req == UAC_GET_RES || req == UAC_GET_MEM || req == UAC_GET_DEF) {
        UCHAR tmp[4];
        memset(tmp, 0, sizeof(tmp));
        FillValue(kind, st, req, tmp, &size);
        if (size == 0) return -1;
        *outLen = ((want != 0) && (want < size)) ? want : size;
        if (*outLen > bufLen) *outLen = bufLen;
        memcpy(buf, tmp, *outLen);
        return 0;
    }

    return -1;   /* 其余请求 STALL */
}
