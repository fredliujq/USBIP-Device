/* uac_tables.h —— UAC1(USB Audio Class 1.0) 麦克风描述符字节表
 *
 * 为什么是 UAC1 而不是 UAC2：
 *   Win7 只内置 UAC1（usbaudio.sys）；UAC2（usbaudio2.sys）是 Win10 才有的。
 *   要在 Win7 上被认成麦克风，必须声明 UAC1。UAC1 的 48kHz/16bit/2ch
 *   （192 B/ms）对麦克风已经够用。
 *
 * 设备结构（class 定义在接口层，故 bDeviceClass/SubClass/Protocol 全 0）：
 *   接口 0 —— AudioControl（bInterfaceClass=0x01 子类 0x01）
 *       IT(输入端子, 麦克风) → FU(特性单元, 静音+音量) → OT(输出端子, USB 流)
 *   接口 1 —— AudioStreaming（子类 0x02）
 *       alt0：0 带宽（不占总线）
 *       alt1：1 个等时 IN 端点（0x81），端点负载 = rate*ch*bits/8/1000 字节/ms
 *
 * 数据端点用的是【等时】(bmAttributes=0x05：等时 + 异步 + 数据端点)，
 * 与摄像头那条路同一套驱动机制（ISO PUSH / ISO PULL），不是中断端点。
 */
#ifndef UAC_TABLES_H
#define UAC_TABLES_H

#include <windows.h>
#include <stdlib.h>   /* strtol：IAD 字段的环境变量覆盖（诊断用） */

/* ---- UAC 类请求码（audio 10.pdf 表 5-2） ---- */
#define UAC_SET_CUR  0x01
#define UAC_SET_MIN  0x02
#define UAC_SET_MAX  0x03
#define UAC_SET_RES  0x04
#define UAC_SET_MEM  0x05
#define UAC_GET_CUR  0x81
#define UAC_GET_MIN  0x82
#define UAC_GET_MAX  0x83
#define UAC_GET_RES  0x84
#define UAC_GET_MEM  0x85
#define UAC_GET_INFO 0x86   /* 查询"是否支持 GET/SET" */
#define UAC_GET_DEF  0x87   /* 出厂默认值 */
#define UAC_GET_STAT 0xFF

/* ---- Feature Unit 控制选择子（CS, wValue 高字节） ---- */
#define UAC_FU_MUTE_CONTROL        0x01
#define UAC_FU_VOLUME_CONTROL      0x02
#define UAC_FU_BASS_CONTROL        0x03
#define UAC_FU_MID_CONTROL         0x04
#define UAC_FU_TREBLE_CONTROL      0x05
#define UAC_FU_AGC_CONTROL         0x07

/* ---- AudioStreaming 端点控制选择子 ---- */
#define UAC_AS_SAMPLING_FREQ_CONTROL 0x01
#define UAC_AS_PITCH_CONTROL         0x02

/* ---- 描述符里的实体/接口/端点 ID（uac_control.c 解析请求时按这些值匹配） ---- */
#define UAC_IF_AC          0       /* AudioControl 接口号 */
#define UAC_IF_AS          1       /* AudioStreaming 接口号 */
#define UAC_ID_IT          1       /* 输入端子（麦克风） */
#define UAC_ID_FU          2       /* 特性单元（静音/音量） */
#define UAC_ID_OT          3       /* 输出端子（USB 流） */
#define UAC_EP_ISO_IN      0x81    /* 等时 IN 端点地址 */

/* ---- USB2.0 HS 设备描述符 ----
 * 【bDeviceClass/SubClass/Protocol 必须是 EF/02/01，不能写 0】
 * 本设备用 IAD 把 AudioControl(接口0) 与 AudioStreaming(接口1) 声明成同一个
 * 音频功能；按 USB IAD 规范，使用 IAD 的设备必须在【设备级】声明
 *   bDeviceClass=0xEF, bDeviceSubClass=0x02, bDeviceProtocol=0x01
 * Windows 的 usbccgp 据此才知道要按 IAD 分组 —— 写 0/0/0 时它会把两个接口
 * 拆开（实测流接口没被交给 usbaudio.sys → 没有任何音频格式 → 应用看不到
 * 麦克风、音量控件建不起来）。摄像头描述符里同样是 EF 02 01。 */
static const UCHAR g_UacDeviceHS[18] = {
    0x12, 0x01, 0x00, 0x02, 0xEF, 0x02, 0x01, 0x40,
    0x10, 0xBB, 0x20, 0xCC,             /* VID 0xBB10 / PID 0xCC20（麦克风，区别于摄像头 0xCC10） */
    0x00, 0x01, 0x01, 0x02, 0x03, 0x01  /* iMfg=1 iProduct=2 iSerial=3, 1 个配置 */
};

/* ---- USB3.0 SS 设备描述符（bcdUSB=3.00，EP0 最大包 512） ---- */
static const UCHAR g_UacDeviceSS[18] = {
    0x12, 0x01, 0x00, 0x03, 0xEF, 0x02, 0x01, 0x09,
    0x10, 0xBB, 0x20, 0xCC,
    0x00, 0x01, 0x01, 0x02, 0x03, 0x01
};

/* 读整数环境变量（支持 0x 前缀）；未设置返回 def。
 * 【诊断用】IAD 的函数类/子类/协议不同组合会影响 Windows 是否把
 * AudioControl + AudioStreaming 归成同一个功能，故做成可覆盖：
 *   VCAM_UAC_IAD_CLASS / VCAM_UAC_IAD_SUB / VCAM_UAC_IAD_PROTO
 * 定位完成后应固定为实测可用的那一组（见 UacBuildConfig 里的注释）。 */
static inline int UacEnvInt(const char *name, int def)
{
    char  buf[32];
    DWORD n = GetEnvironmentVariableA(name, buf, (DWORD)sizeof(buf));
    if (n == 0 || n >= (DWORD)sizeof(buf)) return def;
    return (int)strtol(buf, NULL, 0);
}

/* 生成 UAC1 配置描述符。
 *   rate / ch / bits 决定端点负载与描述符里的采样率字段，结构长度随之微调
 *   （Feature Unit 的长度随声道数变）。
 * 返回实际长度（字节）。buf 至少 256 字节。 */
static inline ULONG UacBuildConfig(UCHAR *buf, ULONG rate, ULONG ch, ULONG bits)
{
    UCHAR *p = buf;
    const ULONG frameBytes = ch * (bits / 8UL);              /* 每个采样帧字节数 */
    ULONG bytesPerMs = rate * frameBytes / 1000UL;           /* 每毫秒字节数 */
    if (bytesPerMs == 0) bytesPerMs = 1;
    if (bytesPerMs > 1023UL) bytesPerMs = 1023UL;            /* HS 等时单包上限 */

    const ULONG fuLen      = 7UL + (ch + 1UL);               /* FU: bControlSize=1 */
    const ULONG acClassLen = 9UL + 12UL + fuLen + 9UL;       /* AC Header + IT + FU + OT */
    /* AudioControl 是否带中断 IN 端点（UAC1 里它是可选的"通知"端点，
     * 但 Windows 的 usbaudio.sys 建滤波器时可能要求它存在）。
     * 诊断开关：VCAM_UAC_AC_INT_EP=1 时加上（7 字节）。 */
    const int  acIntEp = (UacEnvInt("VCAM_UAC_AC_INT_EP", 0) != 0) ? 1 : 0;
    /* 8(IAD) + 9(配置) + 9(AC接口) + acClassLen + (acIntEp?7:0) + 9(AS alt0) + 9(AS alt1)
     *        + 7(AS_GENERAL) + 11(FORMAT_TYPE_I) + 9(端点) + 7(CS 端点)
     * 【为什么必须有 IAD】没有它时，Windows 会把 bDeviceClass=0 的多接口设备
     * 当成"复合设备"，把 AudioControl(接口0) 与 AudioStreaming(接口1) 拆成
     * 两个函数 —— 实测子设备只剩 ...&MI_00（音视频控制接口），流接口被丢在外面，
     * usbaudio.sys 于是拿不到任何音频格式（GetMixFormat 失败 → 应用看不到麦克风、
     * 音量控件建不起来、主机也从不开流）。IAD 把两个接口声明为同一个音频功能。 */
    const ULONG total = 8UL + 9UL + 9UL + acClassLen + (acIntEp ? 7UL : 0UL)
                      + 9UL + 9UL + 7UL + 11UL + 9UL + 7UL;

#define PB(b)  (*p++ = (UCHAR)(b))

    /* ---- 标准配置描述符 (9) ---- */
    PB(9); PB(0x02);
    PB(total & 0xFF); PB((total >> 8) & 0xFF);               /* wTotalLength */
    PB(0x02);        /* bNumInterfaces = AC + AS */
    PB(0x01);        /* bConfigurationValue */
    PB(0x00);        /* iConfiguration */
    PB(0x80);        /* bmAttributes：总线供电 */
    PB(0x32);        /* bMaxPower = 100 mA */

    /* ---- IAD：把接口 0(AudioControl) + 1(AudioStreaming) 声明成一个音频功能 ----
     * bFunctionClass=0x01(Audio) / SubClass=0x01 / Protocol=0x00 —— Windows 据此
     * 给"整个功能"匹配 usbaudio.sys，而不是只给接口 0 建一个子设备。 */
    PB(0x08); PB(0x0B);                 /* bLength=8, bDescriptorType=INTERFACE_ASSOCIATION */
    PB(UAC_IF_AC);                      /* bFirstInterface = 0 */
    PB(0x02);                           /* bInterfaceCount = 2（AC + AS） */
    PB((UCHAR)UacEnvInt("VCAM_UAC_IAD_CLASS", 0x01));   /* bFunctionClass（默认 AUDIO） */
    PB((UCHAR)UacEnvInt("VCAM_UAC_IAD_SUB",   0x01));   /* bFunctionSubClass */
    PB((UCHAR)UacEnvInt("VCAM_UAC_IAD_PROTO", 0x00));   /* bFunctionProtocol */
    PB(0x00);                           /* iFunction */

    /* ---- AudioControl 接口 (9) ---- */
    PB(9); PB(0x04);
    PB(UAC_IF_AC); PB(0x00);        /* bInterfaceNumber, bAlternateSetting */
    PB((UCHAR)(acIntEp ? 1 : 0));   /* bNumEndpoints（可选的通知中断端点） */
    PB(0x01);                       /* bInterfaceClass = AUDIO */
    PB(0x01);                       /* bInterfaceSubClass = AUDIOCONTROL */
    PB(0x00);                       /* bInterfaceProtocol */
    PB(0x00);                       /* iInterface */

    /* ---- AC Header (9) ---- */
    PB(0x09); PB(0x24); PB(0x01);   /* CS_INTERFACE, HEADER */
    PB(0x00); PB(0x01);             /* bcdADC = 1.00 */
    PB(acClassLen & 0xFF); PB((acClassLen >> 8) & 0xFF);  /* wTotalLength（仅 class 部分） */
    PB(0x01);                       /* bInCollection */
    PB(UAC_IF_AS);                  /* baInterfaceNr(1) */

    /* ---- Input Terminal (12)：麦克风 ---- */
    PB(0x0C); PB(0x24); PB(0x02);   /* INPUT_TERMINAL */
    PB(UAC_ID_IT);                  /* bTerminalID */
    PB(0x01); PB(0x02);             /* wTerminalType = 0x0201 Microphone */
    PB(0x00);                       /* bAssocTerminal */
    PB((UCHAR)ch);                  /* bNrChannels */
    /* wChannelConfig：立体声通常 0x0003(前左+前右)。
     * 【诊断开关】VCAM_UAC_CHCFG 可覆盖（0 = 不声明空间位置）。 */
    PB((UCHAR)(UacEnvInt("VCAM_UAC_CHCFG", (ch >= 2) ? 3 : 0) & 0xFF));
    PB((UCHAR)((UacEnvInt("VCAM_UAC_CHCFG", (ch >= 2) ? 3 : 0) >> 8) & 0xFF));
    PB(0x00);                       /* iChannelNames */
    PB(0x00);                       /* iTerminal */

    /* ---- Feature Unit (7 + ch + 1)：静音 + 音量 ---- */
    PB((UCHAR)fuLen); PB(0x24); PB(0x06);   /* FEATURE_UNIT */
    PB(UAC_ID_FU);                  /* bUnitID */
    PB(UAC_ID_IT);                  /* bSourceID（接输入端子） */
    PB(0x01);                       /* bControlSize = 1 字节 */
    PB(0x03);                       /* bmaControls[0] 主声道：Mute(bit0) + Volume(bit1) */
    { ULONG i; for (i = 0; i < ch; i++) PB(0x00); }   /* 各声道：不支持独立控制 */
    PB(0x00);                       /* iFeature */

    /* ---- Output Terminal (9)：USB 流 ---- */
    PB(0x09); PB(0x24); PB(0x03);   /* OUTPUT_TERMINAL */
    PB(UAC_ID_OT);                  /* bTerminalID */
    PB(0x01); PB(0x01);             /* wTerminalType = 0x0101 USB Streaming */
    PB(0x00);                       /* bAssocTerminal */
    PB(UAC_ID_FU);                  /* bSourceID（接特性单元） */
    PB(0x00);                       /* iTerminal */

    /* ---- 可选：AC 中断 IN 端点（通知用，0x83/中断/16B）---- */
    if (acIntEp) {
        PB(0x07); PB(0x05);
        PB(0x83);                   /* bEndpointAddress = IN 3 */
        PB(0x03);                   /* bmAttributes = 中断 */
        PB(0x10); PB(0x00);         /* wMaxPacketSize = 16 */
        PB(0x04);                   /* bInterval */
    }

    /* ---- AudioStreaming 接口 alt0 (9)：0 带宽 ---- */
    PB(9); PB(0x04);
    PB(UAC_IF_AS); PB(0x00);
    PB(0x00);                       /* bNumEndpoints = 0 */
    PB(0x01);                       /* AUDIO */
    PB(0x02);                       /* AUDIOSTREAMING */
    PB(0x00); PB(0x00);

    /* ---- AudioStreaming 接口 alt1 (9)：1 个等时 IN ---- */
    PB(9); PB(0x04);
    PB(UAC_IF_AS); PB(0x01);
    PB(0x01);                       /* bNumEndpoints = 1 */
    PB(0x01); PB(0x02); PB(0x00); PB(0x00);

    /* ---- AS_GENERAL (7) ---- */
    PB(0x07); PB(0x24); PB(0x01);   /* AS_GENERAL */
    PB(UAC_ID_OT);                  /* bTerminalLink（接输出端子） */
    PB(0x01);                       /* bDelay = 1 帧 */
    PB(0x01); PB(0x00);             /* wFormatTag = 0x0001 PCM */

    /* ---- FORMAT_TYPE_I (11) ---- */
    PB(0x0B); PB(0x24); PB(0x02);   /* FORMAT_TYPE */
    PB(0x01);                       /* bFormatType = FORMAT_TYPE_I */
    PB((UCHAR)ch);                  /* bNrChannels */
    PB((UCHAR)(bits / 8UL));        /* bSubFrameSize = 单个采样的字节数（16bit→2）。
                                     * 【不能写成 frameBytes=ch*(bits/8)】那是"一帧"（含全部
                                     * 声道）的字节数：单声道时两者碰巧相等（1×2=2）所以一直
                                     * 没暴露；双声道时写成 4，usbaudio 按它算需求带宽
                                     * 4B×2ch×48k=384B/ms，而端点 wMaxPacketSize 是按正确
                                     * 公式给的 192B/ms → 带宽矛盾 → 格式被拒 → 端点
                                     * GetMixFormat 失败，应用里"设备存在但没声"。 */
    PB((UCHAR)bits);                /* bBitResolution */
    PB(0x01);                       /* bSamFreqType = 1（单一离散采样率） */
    PB(rate & 0xFF); PB((rate >> 8) & 0xFF); PB((rate >> 16) & 0xFF);  /* tSamFreq */

    /* ---- 标准等时 IN 端点 (9) ----
     * bmAttributes = 0x07：等时(bits1:0=01) + 同步(bits3:2=11) + 数据端点(bits5:4=00)
     * 【必须声明同步而非异步】本设备的数据时钟就是总线帧时钟（每 1ms 总线时间
     * 交付 1ms 内容，与主机同一墙钟），按规范应声明 synchronous。原声明 0x05
     * （异步）却没有反馈端点（bSynchAddress=0）—— 规范违例组合：usbaudio 只能
     * 靠数据到达时刻猜设备时钟，推送/取数的抖动直接变成主机侧时钟晃动 ——
     * 缓冲紧的播放器（PotPlayer）明显失真、宽松的（ffplay）无感（实测矩阵）。
     * 声明同步后：usbaudio 知道包与帧严格对齐，不再做时钟恢复。 */
    PB(0x09); PB(0x05);
    PB(UAC_EP_ISO_IN);
    PB(0x07);
    PB(bytesPerMs & 0xFF); PB((bytesPerMs >> 8) & 0xFF);   /* wMaxPacketSize */
    /* bInterval：HS 下是 2^(n-1) 个微帧（4 = 1ms），FS 下直接是毫秒（4 = 4ms！）。
     * 【诊断开关】VCAM_UAC_EP_INTERVAL 可覆盖（1 = FS/HS 都等价于 1ms 更密）。
     * 若虚拟口实际是 Full-Speed，间隔 4 会被理解成 4ms → 192B/4ms 带不动
     * 48kHz/16bit/2ch（需 192B/ms）→ usbaudio 判格式不可用 → 没有端点。 */
    PB((UCHAR)UacEnvInt("VCAM_UAC_EP_INTERVAL", 4));
    PB(0x00);                       /* bRefresh */
    PB(0x00);                       /* bSynchAddress */

    /* ---- CS 等时音频数据端点 (7) ---- */
    PB(0x07); PB(0x25); PB(0x01);   /* CS_ENDPOINT, EP_GENERAL */
    PB(0x00);                       /* bmAttributes：不支持采样率/音高/padding 控制 */
    PB(0x00);                       /* bLockDelayUnits */
    PB(0x00); PB(0x00);             /* wLockDelay */

#undef PB
    return (ULONG)(p - buf);
}

#endif /* UAC_TABLES_H */
