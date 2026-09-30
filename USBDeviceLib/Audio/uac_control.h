/* uac_control.h —— UAC1 类请求（AudioControl / AudioStreaming）的状态与解析
 *
 * 只处理"主机为了调音量/静音/采样率"发来的那几个类请求：
 *   - Feature Unit：Mute（1 字节）、Volume（2 字节，单位 1/256 dB）
 *   - AudioStreaming：Sampling Frequency（3 字节，小端）
 * 其余（未知实体 / 未知控制）一律 STALL —— 与摄像头库对 UVC 的处理一致。
 */
#ifndef UAC_CONTROL_H
#define UAC_CONTROL_H

#include <windows.h>

typedef struct _UAC_STATE {
    ULONG SampleRate;
    ULONG Channels;
    ULONG Bits;
    UCHAR Mute;      /* 0/1 */
    SHORT Volume;    /* 1/256 dB；0 = 0 dB（最大），负值 = 衰减 */
} UAC_STATE;

void UacStateInit(UAC_STATE *st, ULONG rate, ULONG ch, ULONG bits);

/* 处理一条 class 请求。
 *   setup[8]  = SETUP 包；buf/bufLen = 数据阶段缓冲（IN 时填应答，OUT 时含下发数据）
 *   outLen    = 应答字节数（OUT 请求填 0）
 * 返回 0 = 成功应答；-1 = STALL（调用方回 USBD_STATUS 0x00000004）。 */
int  UacClassControl(UAC_STATE *st, const UCHAR setup[8],
                     UCHAR *buf, ULONG bufLen, ULONG *outLen);

#endif /* UAC_CONTROL_H */
