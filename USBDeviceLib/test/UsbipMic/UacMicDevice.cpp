/*
 * UacMicDevice.cpp —— 网络麦克风的 UAC1 描述符 + ep0 请求处理
 *
 * 描述符布局与本地虚拟麦克风库（USBDeviceLib/Audio/uac_tables.h 的
 * UacBuildConfig）一致 —— 那套已在 vcambus 上实测被 usbaudio.sys 识别，
 * 这里改成按 Config 动态生成（采样率 / 声道可配，多台麦克风可共存）。
 */
#include "UacMicDevice.h"

#include <cstring>
#include "UsbipProtocol.h"   // for EPIPE_LNX

namespace {

void put_le16(uint8_t* p, uint16_t v)
{ p[0] = (uint8_t)(v & 0xFF); p[1] = (uint8_t)(v >> 8); }

void put_le24(uint8_t* p, uint32_t v)
{ p[0] = (uint8_t)(v & 0xFF); p[1] = (uint8_t)((v >> 8) & 0xFF); p[2] = (uint8_t)((v >> 16) & 0xFF); }

/* UAC1 请求码（audio 1.0 规范 表 5-2） */
enum {
    kSetCur = 0x01, kSetMin = 0x02, kSetMax = 0x03, kSetRes = 0x04,
    kSetMem = 0x05,
    kGetCur = 0x81, kGetMin = 0x82, kGetMax = 0x83, kGetRes = 0x84,
    kGetMem = 0x85, kGetInfo = 0x86, kGetDef = 0x87, kGetStat = 0xFF,
};

/* Feature Unit 控制选择子 */
enum { kFUMute = 0x01, kFUVolume = 0x02 };
/* AudioStreaming 端点控制选择子 */
enum { kASSamplingFreq = 0x01 };

/* 控制项分类 */
enum { kCtlNone = 0, kCtlMute, kCtlVolume, kCtlSampleRate };

} // namespace

// ------------------------------------------------------------------
// 工具：每毫秒字节数 / 音量换算
// ------------------------------------------------------------------
uint32_t UacMicDevice::BytesPerMs(uint32_t rate, int channels, int bits)
{
    if (rate == 0)     rate = 48000;
    if (channels <= 0) channels = 2;
    if (bits <= 0)     bits = 16;
    const uint32_t frameBytes = (uint32_t)channels * ((uint32_t)bits / 8u);
    uint32_t b = (uint32_t)(((uint64_t)rate * frameBytes + 999ull) / 1000ull);
    b = (b + frameBytes - 1u) / frameBytes * frameBytes;  // 向上对齐到采样帧
    if (b == 0) b = frameBytes;
    if (b > 1023u) b = 1023u;   // USB2.0 HS 等时单包上限
    return b;
}

int16_t UacMicDevice::PercentToUacVolume(int percent)
{
    // UAC 音量：1/256 dB，0 = 0dB（不衰减），0x8000 = -128dB（静音端）
    if (percent >= 100) return 0;
    if (percent <= 0)   return (int16_t)(-32768);
    return (int16_t)((0x8000u * (uint32_t)(100 - percent)) / 100u);
}

int UacMicDevice::UacVolumeToPercent(int16_t uac)
{
    const uint32_t raw = (uint32_t)(uint16_t)uac;
    if (raw == 0)       return 100;
    if (raw >= 0x8000u) return 0;
    return 100 - (int)((raw * 100u) / 0x8000u);
}

// ------------------------------------------------------------------
// 构造 / 析构
// ------------------------------------------------------------------
UacMicDevice::UacMicDevice(Config cfg) : m_cfg(std::move(cfg))
{
    if (m_cfg.rate == 0)     m_cfg.rate = 48000;
    if (m_cfg.channels <= 0) m_cfg.channels = 2;
    if (m_cfg.channels > 2)  m_cfg.channels = 2;
    if (m_cfg.bits <= 0)     m_cfg.bits = 16;
    if (m_cfg.name.empty())  m_cfg.name = "VCam Net Microphone";
    if (m_cfg.volumePercent < 0)   m_cfg.volumePercent = 0;
    if (m_cfg.volumePercent > 100) m_cfg.volumePercent = 100;

    m_bytesPerMs = BytesPerMs((uint32_t)m_cfg.rate, m_cfg.channels, m_cfg.bits);
    m_volumePercent.store(m_cfg.volumePercent);
    m_volumeRaw.store(PercentToUacVolume(m_cfg.volumePercent));
    m_rateCur.store((uint32_t)m_cfg.rate);

    buildDeviceDescriptor();
    buildConfigDescriptor();
    buildStringDescriptors();
}

UacMicDevice::~UacMicDevice() = default;

// ------------------------------------------------------------------
// 设备描述符（18B）
// ------------------------------------------------------------------
void UacMicDevice::buildDeviceDescriptor()
{
    m_devDesc.assign({
        0x12, 0x01,                     /* bLength, DEVICE */
        0x00, 0x02,                     /* bcdUSB 0x0200 */
        /* 【必须是 EF/02/01】用 IAD 的设备要在设备级声明：usbccgp 据此把
         * AudioControl + AudioStreaming 归成同一个音频功能。写 0/0/0 时两个
         * 接口会被拆开，usbaudio.sys 拿不到音频格式（本地麦克风库踩过）。 */
        0xEF, 0x02, 0x01,
        0x40,                           /* bMaxPacketSize0 = 64 */
        (uint8_t)(m_cfg.idVendor & 0xFF), (uint8_t)(m_cfg.idVendor >> 8),
        (uint8_t)(m_cfg.idProduct & 0xFF), (uint8_t)(m_cfg.idProduct >> 8),
        (uint8_t)(m_cfg.bcdDevice & 0xFF), (uint8_t)(m_cfg.bcdDevice >> 8),
        0x01,                           /* iManufacturer */
        0x02,                           /* iProduct */
        (uint8_t)(m_cfg.serial.empty() ? 0x00 : 0x03),  /* iSerialNumber */
        0x01                            /* bNumConfigurations */
    });
}

// ------------------------------------------------------------------
// 配置描述符
//
//   0x09 config
//   0x08 IAD (AC + AS 声明成同一个音频功能)
//   0x09 iface 0 alt0 AudioControl
//       AC Header 9 + InputTerminal 12 + FeatureUnit (7+ch+1) + OutputTerminal 9
//   0x09 iface 1 alt0 AudioStreaming（0 带宽）
//   0x09 iface 1 alt1 AudioStreaming（1 个等时 IN）
//       AS_GENERAL 7 + FORMAT_TYPE_I 11 + 标准 EP 9 + CS EP 7
// ------------------------------------------------------------------
void UacMicDevice::buildConfigDescriptor()
{
    std::vector<uint8_t>& d = m_cfgDesc;
    d.clear();

    const int      ch         = m_cfg.channels;
    const uint32_t fuLen      = 7u + (uint32_t)ch + 1u;   /* bControlSize = 1 */
    const uint32_t acClassLen = 9u + 12u + fuLen + 9u;    /* AC Header+IT+FU+OT */
    const uint32_t total      = 9u + 8u + 9u + acClassLen
                              + 9u + 9u + 7u + 11u + 9u + 7u;

    // ---- 标准配置描述符 (9) ----
    const size_t cfgPos = d.size();
    d.push_back(0x09); d.push_back(0x02);
    d.push_back((uint8_t)(total & 0xFF)); d.push_back((uint8_t)((total >> 8) & 0xFF));
    d.push_back(0x02);          /* bNumInterfaces = AC + AS */
    d.push_back(0x01);          /* bConfigurationValue */
    d.push_back(0x00);          /* iConfiguration */
    d.push_back(0x80);          /* bmAttributes：总线供电 */
    d.push_back(0x32);          /* bMaxPower = 100mA */
    (void)cfgPos;

    // ---- IAD ----
    d.insert(d.end(), { 0x08, 0x0B, (uint8_t)kIfAC, 0x02,
                        0x01, 0x01, 0x00, 0x00 });

    // ---- AudioControl 接口 (9)：无通知端点 ----
    d.insert(d.end(), { 0x09, 0x04, (uint8_t)kIfAC, 0x00, 0x00,
                        0x01, 0x01, 0x00, 0x00 });

    // ---- AC Header (9) ----
    d.insert(d.end(), { 0x09, 0x24, 0x01,
                        0x00, 0x01,                                  /* bcdADC 1.00 */
                        (uint8_t)(acClassLen & 0xFF), (uint8_t)((acClassLen >> 8) & 0xFF),
                        0x01,                                       /* bInCollection */
                        (uint8_t)kIfAS });                          /* baInterfaceNr[0] */

    // ---- Input Terminal (12)：0x0201 = Microphone ----
    {
        const uint16_t chCfg = (ch >= 2) ? 0x0003 : 0x0000;   /* 前左 + 前右 */
        d.insert(d.end(), { 0x0C, 0x24, 0x02,
                            (uint8_t)kIdIT, 0x01, 0x02, 0x00,
                            (uint8_t)ch,
                            (uint8_t)(chCfg & 0xFF), (uint8_t)(chCfg >> 8),
                            0x00, 0x00 });
    }

    // ---- Feature Unit (7 + ch + 1)：Mute + Volume ----
    d.push_back((uint8_t)fuLen); d.push_back(0x24); d.push_back(0x06);
    d.push_back((uint8_t)kIdFU);        /* bUnitID */
    d.push_back((uint8_t)kIdIT);        /* bSourceID */
    d.push_back(0x01);                  /* bControlSize = 1 */
    d.push_back(0x03);                  /* 主声道：Mute(bit0) + Volume(bit1) */
    for (int i = 0; i < ch; i++)
        d.push_back(0x00);              /* 各声道不支持独立控制 */
    d.push_back(0x00);                  /* iFeature */

    // ---- Output Terminal (9)：0x0101 = USB Streaming ----
    d.insert(d.end(), { 0x09, 0x24, 0x03,
                        (uint8_t)kIdOT, 0x01, 0x01, 0x00,
                        (uint8_t)kIdFU, 0x00 });

    // ---- AudioStreaming alt0 (9)：0 带宽 ----
    d.insert(d.end(), { 0x09, 0x04, (uint8_t)kIfAS, 0x00, 0x00,
                        0x01, 0x02, 0x00, 0x00 });

    // ---- AudioStreaming alt1 (9)：1 个等时 IN ----
    d.insert(d.end(), { 0x09, 0x04, (uint8_t)kIfAS, 0x01, 0x01,
                        0x01, 0x02, 0x00, 0x00 });

    // ---- AS_GENERAL (7) ----
    d.insert(d.end(), { 0x07, 0x24, 0x01,
                        (uint8_t)kIdOT,      /* bTerminalLink */
                        0x01,                /* bDelay = 1 帧 */
                        0x01, 0x00 });       /* wFormatTag = PCM */

    // ---- FORMAT_TYPE_I (11) ----
    d.insert(d.end(), { 0x0B, 0x24, 0x02,
                        0x01,                              /* bFormatType = I */
                        (uint8_t)ch,                       /* bNrChannels */
                        /* bSubFrameSize = 单个采样的字节数（16bit → 2）。
                         * 【不能写成 ch*(bits/8)】那是"一帧"（含全部声道）的字节数：
                         * 单声道时恰好相等所以一直没暴露；双声道写成 4 会让 usbaudio
                         * 按 4B×2ch×48k = 384B/ms 算需求带宽，与端点 192B/ms 矛盾
                         * → 格式被拒 → "设备存在但没声"（本地库踩过）。 */
                        (uint8_t)(m_cfg.bits / 8),
                        (uint8_t)m_cfg.bits,               /* bBitResolution */
                        0x01,                              /* bSamFreqType = 1 离散 */
                        0x00, 0x00, 0x00 });               /* tSamFreq（下面填） */
    put_le24(d.data() + d.size() - 3, (uint32_t)m_cfg.rate);

    // ---- 标准等时 IN 端点 (9) ----
    d.push_back(0x09); d.push_back(0x05);
    d.push_back((uint8_t)kEpIsoIn);
    d.push_back(m_cfg.epAttributes);                       /* 见头文件说明 */
    d.push_back((uint8_t)(m_bytesPerMs & 0xFF));
    d.push_back((uint8_t)((m_bytesPerMs >> 8) & 0xFF));    /* wMaxPacketSize */
    d.push_back(m_cfg.epInterval);                         /* HS：4 = 1ms */
    d.push_back(0x00);                                     /* bRefresh */
    d.push_back(0x00);                                     /* bSynchAddress */

    // ---- CS 等时音频数据端点 (7) ----
    d.insert(d.end(), { 0x07, 0x25, 0x01, 0x00, 0x00, 0x00, 0x00 });

    put_le16(d.data() + cfgPos + 2, (uint16_t)d.size());   /* wTotalLength */
}

// ------------------------------------------------------------------
// 字符串描述符
// ------------------------------------------------------------------
void UacMicDevice::appendUtf16Descriptor(std::vector<uint8_t>& out, const std::string& text)
{
    out.clear();
    const size_t chars = text.size();   /* ASCII 假定 */
    out.push_back((uint8_t)((2 + chars * 2) & 0xFF));
    out.push_back(0x03);
    for (char c : text)
        out.push_back((uint8_t)c), out.push_back(0);
}

void UacMicDevice::buildStringDescriptors()
{
    m_strLang.clear();
    m_strLang.insert(m_strLang.end(), { 0x04, 0x03, 0x09, 0x04 });  /* en-US */

    appendUtf16Descriptor(m_strMfg, "VCam");
    appendUtf16Descriptor(m_strProd, m_cfg.name);
    if (!m_cfg.serial.empty())
        appendUtf16Descriptor(m_strSerial, m_cfg.serial);
}

const uint8_t* UacMicDevice::stringDescriptor(uint8_t idx) const
{
    switch (idx) {
    case 0:  return m_strLang.data();
    case 1:  return m_strMfg.data();
    case 2:  return m_strProd.data();
    case 3:  return m_cfg.serial.empty() ? nullptr : m_strSerial.data();
    default: return nullptr;
    }
}

size_t UacMicDevice::stringDescriptorLen(uint8_t idx) const
{
    switch (idx) {
    case 0:  return m_strLang.size();
    case 1:  return m_strMfg.size();
    case 2:  return m_strProd.size();
    case 3:  return m_cfg.serial.empty() ? 0 : m_strSerial.size();
    default: return 0;
    }
}

void UacMicDevice::ifaceInfo(int i, uint8_t out[4]) const
{
    /* 接口 0 = AudioControl（class 0x01 子类 0x01），接口 1 = AudioStreaming（子类 0x02） */
    if (i == 0) { out[0] = 0x01; out[1] = 0x01; }
    else        { out[0] = 0x01; out[1] = 0x02; }
    out[2] = 0x00;
    out[3] = 0x00;
}

// ------------------------------------------------------------------
// "主机是否在播放"
// ------------------------------------------------------------------
bool UacMicDevice::isStreamStart(const uint8_t setup[8]) const
{
    /* usbaudio.sys 取流前会标准 SET_INTERFACE(接口 1, alt 1)。采样率 SET_CUR
     * 也可能紧随其后，但那不改变"已开流"的判定，故不参与。 */
    const uint8_t  bmReq  = setup[0];
    const uint8_t  bReq   = setup[1];
    const uint16_t wValue = (uint16_t)(setup[2] | (setup[3] << 8));
    const uint16_t wIndex = (uint16_t)(setup[4] | (setup[5] << 8));
    return (bmReq & 0x60) == 0x00 && bReq == 0x0B &&
           (wIndex & 0xFF) == kIfAS && (wValue & 0xFF) == 1;
}

bool UacMicDevice::isStreamStop(const uint8_t setup[8]) const
{
    const uint8_t  bmReq  = setup[0];
    const uint8_t  bReq   = setup[1];
    const uint16_t wValue = (uint16_t)(setup[2] | (setup[3] << 8));
    const uint16_t wIndex = (uint16_t)(setup[4] | (setup[5] << 8));
    return (bmReq & 0x60) == 0x00 && bReq == 0x0B &&
           (wIndex & 0xFF) == kIfAS && (wValue & 0xFF) == 0;
}

// ------------------------------------------------------------------
// 音量
// ------------------------------------------------------------------
void UacMicDevice::setVolumePercent(int percent)
{
    if (percent < 0)   percent = 0;
    if (percent > 100) percent = 100;
    m_volumeRaw.store(PercentToUacVolume(percent));
    m_volumePercent.store(percent);
    /* 【刻意不回调】这是宿主自己设的值，回调只会绕回去。主机改的才回调。 */
}

void UacMicDevice::setVolumeCallback(std::function<void(int)> cb)
{
    std::lock_guard<std::mutex> lk(m_cbMx);
    m_volCb = std::move(cb);
}

void UacMicDevice::notifyVolume()
{
    std::function<void(int)> cb;
    {
        std::lock_guard<std::mutex> lk(m_cbMx);
        cb = m_volCb;
    }
    if (cb)
        cb(m_volumePercent.load());
}

// ------------------------------------------------------------------
// ep0：标准请求 + UAC 类请求
// ------------------------------------------------------------------
int UacMicDevice::handleSetup(const uint8_t setup[8], const uint8_t* inData, size_t inLen,
                              uint8_t* outData, size_t outCap, size_t* outLen)
{
    const uint8_t  bmReq   = setup[0];
    const uint8_t  bReq    = setup[1];
    const uint16_t wValue  = (uint16_t)(setup[2] | (setup[3] << 8));
    const uint16_t wIndex  = (uint16_t)(setup[4] | (setup[5] << 8));
    const uint16_t wLength = (uint16_t)(setup[6] | (setup[7] << 8));
    *outLen = 0;

    /* ---- 标准请求 ---- */
    if ((bmReq & 0x60) == 0x00) {
        switch (bReq) {
        case 0x00: /* GET_STATUS */
            if ((bmReq & 0x80) && outCap >= 2) {
                outData[0] = 0; outData[1] = 0; *outLen = 2;
            }
            return 0;
        case 0x01: /* CLEAR_FEATURE */
        case 0x03: /* SET_FEATURE */
        case 0x05: /* SET_ADDRESS */
        case 0x09: /* SET_CONFIGURATION */
            return 0;
        case 0x0B: /* SET_INTERFACE：记录 AS 的 alt（开流/停流的唯一依据） */
            if ((wIndex & 0xFF) == kIfAS)
                m_altSetting.store(wValue & 0xFF);
            return 0;
        case 0x0A: /* GET_INTERFACE */
            if (outCap >= 1) {
                outData[0] = (uint8_t)((wIndex & 0xFF) == kIfAS ? m_altSetting.load() : 0);
                *outLen = 1;
            }
            return 0;
        case 0x06: { /* GET_DESCRIPTOR */
            const uint8_t type = (uint8_t)(wValue >> 8);
            const uint8_t idx  = (uint8_t)(wValue & 0xFF);
            const uint8_t* desc = nullptr;
            size_t len = 0;
            switch (type) {
            case 0x01: desc = devDescriptor(); len = m_devDesc.size(); break;
            case 0x02: desc = cfgDescriptor(); len = m_cfgDesc.size(); break;
            case 0x03:
                desc = stringDescriptor(idx);
                len  = stringDescriptorLen(idx);
                if (!desc) return -usbip::EPIPE_LNX;
                break;
            case 0x05: { /* ENDPOINT：从配置描述符里取第 idx 个端点描述符 */
                const uint8_t* cfg = m_cfgDesc.data();
                size_t off = 0; int n = 0;
                while (off + 2 <= m_cfgDesc.size()) {
                    const uint8_t dl = cfg[off];
                    if (dl == 0 || off + dl > m_cfgDesc.size()) break;
                    if (cfg[off + 1] == 0x05) {
                        if (n == idx) { desc = cfg + off; len = dl; break; }
                        ++n;
                    }
                    off += dl;
                }
                if (!desc) return -usbip::EPIPE_LNX;
                break;
            }
            case 0x06: /* DEVICE_QUALIFIER：USB2.0 设备 -> STALL */
            case 0x0F: /* BOS */
                return -usbip::EPIPE_LNX;
            default:
                return -usbip::EPIPE_LNX;
            }
            size_t n = wLength < len ? wLength : len;
            if (n > outCap) n = outCap;
            memcpy(outData, desc, n);
            *outLen = n;
            return 0;
        }
        default:
            return -usbip::EPIPE_LNX;
        }
    }

    /* ---- 类请求（Audio class） ---- */
    if ((bmReq & 0x60) == 0x20)
        return handleUacClassRequest(bmReq, bReq, wValue, wIndex, wLength,
                                     inData, inLen, outData, outCap, outLen);

    /* ---- 厂商请求：静默接受 ---- */
    if ((bmReq & 0x60) == 0x40)
        return 0;

    return -usbip::EPIPE_LNX;
}

int UacMicDevice::handleUacClassRequest(uint8_t bmReq, uint8_t bReq,
                                        uint16_t wValue, uint16_t wIndex,
                                        uint16_t wLength,
                                        const uint8_t* inData, size_t inLen,
                                        uint8_t* outData, size_t outCap, size_t* outLen)
{
    (void)bmReq;
    const uint8_t cs     = (uint8_t)(wValue >> 8);   /* 控制选择子 */
    const uint8_t iface  = (uint8_t)(wIndex & 0xFF); /* 接口号 */
    const uint8_t entity = (uint8_t)(wIndex >> 8);   /* 实体 ID / 端点地址 */

    /* 分类。必须【同时校验接口号】：只看"实体 ID + 选择子"会撞车 —— 摄像头
     * 设备的 Processing Unit 实体号同样是 2，选择子 0x01/0x02 正好是亮度/对比度
     * （2 字节带符号），被当成 SET_CUR(Mute) 存下来后音量恒 %（本地库实测踩过）。 */
    int kind = kCtlNone;
    if (entity == kIdFU && iface == kIfAC) {
        if (cs == kFUMute)        kind = kCtlMute;
        else if (cs == kFUVolume) kind = kCtlVolume;
    } else if ((iface == kIfAS || iface == kEpIsoIn) && cs == kASSamplingFreq) {
        kind = kCtlSampleRate;
    }
    if (kind == kCtlNone)
        return -usbip::EPIPE_LNX;

    /* 方向按【请求码】判断，不看 bmRequestType：UAC 里 SET_* = 0x01~0x05
     * （主机→设备），GET_* = 0x81~0x87（设备→主机）。 */
    const bool setReq = (bReq >= kSetCur && bReq <= kSetMem);
    const bool getReq = (bReq >= kGetCur && bReq <= kGetDef);
    (void)wLength;

    if (setReq) {
        if (kind == kCtlMute) {
            if (inLen < 1) return -usbip::EPIPE_LNX;
            const bool m = (inData[0] != 0);
            if (m_mute.exchange(m) != m)
                notifyVolume();
            return 0;
        }
        if (kind == kCtlVolume) {
            if (inLen < 2) return -usbip::EPIPE_LNX;
            const int16_t raw = (int16_t)(inData[0] | ((uint16_t)inData[1] << 8));
            m_volumeRaw.store(raw);
            const int p = UacVolumeToPercent(raw);
            if (m_volumePercent.exchange(p) != p)
                notifyVolume();
            return 0;
        }
        if (kind == kCtlSampleRate) {
            if (inLen < 3) return -usbip::EPIPE_LNX;
            const uint32_t r = (uint32_t)inData[0] | ((uint32_t)inData[1] << 8)
                             | ((uint32_t)inData[2] << 16);
            /* 只记回读值：数据节拍恒按描述符声明的采样率（wMaxPacketSize 已固定，
             * 运行期改不了）。主机一般只会设成声明值。 */
            m_rateCur.store(r ? r : (uint32_t)m_cfg.rate);
            return 0;
        }
        return -usbip::EPIPE_LNX;
    }

    if (bReq == kGetInfo) {   /* 支持 GET + SET */
        if (outCap >= 1) { outData[0] = 0x03; *outLen = 1; }
        return 0;
    }

    if (getReq) {
        uint8_t tmp[4];
        memset(tmp, 0, sizeof(tmp));
        size_t size = 0;
        if (kind == kCtlMute) {
            tmp[0] = m_mute.load() ? 1 : 0;
            size = 1;
        } else if (kind == kCtlVolume) {
            int16_t v = m_volumeRaw.load();
            if (bReq == kGetMin)      v = (int16_t)(-32768);  /* -128dB */
            else if (bReq == kGetMax) v = 0;                  /* 0dB */
            else if (bReq == kGetRes) v = 256;                /* 1dB */
            put_le16(tmp, (uint16_t)v);
            size = 2;
        } else {
            put_le24(tmp, m_rateCur.load());
            size = 3;
        }
        size_t n = size;
        if (n > outCap) n = outCap;
        memcpy(outData, tmp, n);
        *outLen = n;
        return 0;
    }

    return -usbip::EPIPE_LNX;   /* 其余请求 STALL（含 GET_STAT） */
}
