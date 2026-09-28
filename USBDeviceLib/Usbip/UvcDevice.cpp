/*
 * UvcDevice.cpp
 *
 * UVC 1.5 descriptors + minimal ep0 class-request handling.
 *
 * Descriptors are generated dynamically from the Config (name / geometry),
 * so multiple cameras with different resolutions / frame rates / names can
 * coexist. Each camera exposes a single YUY2 frame descriptor matching its
 * configured resolution and frame rate.
 */
#include "UvcDevice.h"

#include <cstring>
#include "UsbipProtocol.h" // for EPIPE_LNX

// ------------------------------------------------------------------
// Endianness helpers (little-endian, UVC is LE).
// ------------------------------------------------------------------
static inline void put_le16(uint8_t* p, uint16_t v)
{ p[0] = (uint8_t)(v & 0xFF); p[1] = (uint8_t)(v >> 8); }

static inline void put_le32(uint8_t* p, uint32_t v)
{ p[0] = (uint8_t)(v & 0xFF); p[1] = (uint8_t)((v >> 8) & 0xFF);
  p[2] = (uint8_t)((v >> 16) & 0xFF); p[3] = (uint8_t)((v >> 24) & 0xFF); }

// Greatest common divisor (for reducing the frame's aspect ratio to its
// simplest X:Y form for the UVC bAspectRatioX/Y fields).
static inline int gcd_int(int a, int b)
{ a = a < 0 ? -a : a; b = b < 0 ? -b : b; while (b) { int t = a % b; a = b; b = t; } return a; }

// ------------------------------------------------------------------
// Constructor / destructor
// ------------------------------------------------------------------
UvcDevice::UvcDevice(Config cfg) : m_cfg(std::move(cfg))
{
    if (m_cfg.width <= 0)  m_cfg.width = 640;
    if (m_cfg.height <= 0) m_cfg.height = 480;
    if (m_cfg.fps <= 0)    m_cfg.fps = 30;
    if (m_cfg.name.empty()) m_cfg.name = "VCam Virtual Camera";
    // YUY2 (4:2:2) requires an even width: each pair of pixels shares one
    // U/V sample. An odd width corrupts the chroma sampling -> color/geometry
    // artifacts in the client. Force width down to the nearest even value.
    m_cfg.width &= ~1;

    buildDeviceDescriptor();
    buildConfigDescriptor();
    buildStringDescriptors();
}

UvcDevice::~UvcDevice() = default;

// ------------------------------------------------------------------
// Device descriptor (18 B)
// ------------------------------------------------------------------
void UvcDevice::buildDeviceDescriptor()
{
    m_devDesc.assign({
        0x12, 0x01,                 /* bLength, bDescriptorType */
        0x00, 0x02,                 /* bcdUSB 0x0200 (USB 2.0 High-Speed) */
        0xEF, 0x02, 0x01,           /* Misc / Common / IAD */
        0x40,                       /* bMaxPacketSize0 = 64 */
        (uint8_t)(m_cfg.idVendor & 0xFF), (uint8_t)(m_cfg.idVendor >> 8),
        (uint8_t)(m_cfg.idProduct & 0xFF), (uint8_t)(m_cfg.idProduct >> 8),
        (uint8_t)(m_cfg.bcdDevice & 0xFF), (uint8_t)(m_cfg.bcdDevice >> 8),
        0x01,                       /* iManufacturer */
        0x02,                       /* iProduct */
        0x00,                       /* iSerialNumber (0 = none) */
        0x01                        /* bNumConfigurations */
    });
}

// ------------------------------------------------------------------
// Configuration descriptor (variable length)
//
// Layout (mirrors the verified 216-byte USB2 HS UVC set, but with a single
// frame descriptor sized to the configured resolution):
//
//   0x09 config (wTotalLength = total)
//   0x08 IAD (VC + VS)
//   0x09 iface 0 alt0  VideoControl
//       VC header 13 (bcdUVC=1.50) + camera 18 + PU 12 + out 9
//   0x07 EP 0x83 intr
//   0x09 iface 1 alt0  VideoStreaming (no EP)
//   0x09 iface 1 alt1  VideoStreaming (ISO IN)
//       VS input header 13 (1 format) + YUY2 27 + frame 30 + color 6 + EP 7
// ------------------------------------------------------------------
void UvcDevice::buildConfigDescriptor()
{
    std::vector<uint8_t>& d = m_cfgDesc;
    d.clear();

    const bool mjpgDesc = (m_cfg.format == "mjpeg");
    // YUY2 is uncompressed: frame size = width*height*2 bytes. MJPEG is
    // compressed: use width*height as a safe upper bound for the frame buffer
    // and a bandwidth figure that stays well under USB2.0 HS ISO (~197Mbps).
    // Using the YUY2 size for MJPEG made dwMaxBitRate absurdly high (e.g.
    // ~1Gbps for 4K) which can make usbvideo.sys stop delivering frames after
    // a few of them ("plays a few frames then stops").
    const uint32_t frameBytes = mjpgDesc ? (uint32_t)(m_cfg.width * m_cfg.height)
                                         : (uint32_t)(m_cfg.width * m_cfg.height * 2);
    // For MJPEG, bandwidth is the *compressed* stream rate, far below the
    // uncompressed width*height*2*fps. Use width*height (bytes/sec) so 4K MJPEG
    // advertises ~8.3MB/s (~66Mbps), comfortably under USB2.0 HS ISO ~197Mbps.
    const uint32_t bitRate    = mjpgDesc ? (uint32_t)(m_cfg.width * m_cfg.height)
                                         : frameBytes * (uint32_t)m_cfg.fps;
    const uint32_t interval   = (uint32_t)(10000000 / m_cfg.fps); // 100ns units


    // Configuration header placeholder (9 bytes); wTotalLength patched at end.
    const size_t cfgPos = d.size();
    d.push_back(0x09); d.push_back(0x02);
    d.push_back(0x00); d.push_back(0x00);  // wTotalLength (patched)
    d.push_back(0x02);                      // bNumInterfaces
    d.push_back(0x01);                      // bConfigurationValue
    d.push_back(0x00);                      // iConfiguration
    d.push_back(0x80);                      // bmAttributes
    d.push_back(0xFA);                      // bMaxPower 250mA

    // IAD
    d.insert(d.end(), { 0x08, 0x0B, 0x00, 0x02, 0x0E, 0x03, 0x00, 0x00 });

    // Interface 0, alt 0 : VideoControl
    d.insert(d.end(), { 0x09, 0x04, 0x00, 0x00, 0x01, 0x0E, 0x01, 0x00, 0x00 });

    // VC Header (13): bcdUVC 0x0150, wTotalLength (VC iface total, patched)
    const size_t vcHdrPos = d.size();
    d.push_back(0x0D); d.push_back(0x24); d.push_back(0x01);
    d.push_back(0x50); d.push_back(0x01);
    d.push_back(0x00); d.push_back(0x00);   // wTotalLength (patched)
    d.push_back(0x80); d.push_back(0xC3); d.push_back(0xC9); d.push_back(0x01);
    d.push_back(0x01); d.push_back(0x01);   // bInCollection, baInterfaceNr[0]=1

    // Camera Terminal (18): ID 1, type 0x0201
    d.insert(d.end(), { 0x12, 0x24, 0x02, 0x01, 0x01, 0x02, 0x00, 0x00,
                        0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                        0x03, 0x00, 0x00, 0x00 });

    // Processing Unit (12): ID 2, src 1, bmControls 0x177B
    d.insert(d.end(), { 0x0C, 0x24, 0x05, 0x02, 0x01,
                        0x00, 0x00, 0x02, 0x7B, 0x17, 0x00, 0x00 });

    // Output Terminal (9): ID 3, TT_USB_STREAMING 0x0101, src 2
    d.insert(d.end(), { 0x09, 0x24, 0x03, 0x03, 0x01, 0x01, 0x00, 0x02, 0x00 });

    // EP 0x83 interrupt IN, 16 B, bInterval 1
    d.insert(d.end(), { 0x07, 0x05, 0x83, 0x03, 0x10, 0x00, 0x01 });

    // Interface 1, alt 0 : VideoStreaming (descriptors only)
    d.insert(d.end(), { 0x09, 0x04, 0x01, 0x00, 0x00, 0x0E, 0x02, 0x00, 0x00 });

    // Interface 1, alt 1 : VideoStreaming (ISO IN)
    d.insert(d.end(), { 0x09, 0x04, 0x01, 0x01, 0x01, 0x0E, 0x02, 0x00, 0x00 });

    // VS Input Header (13): 1 format, wTotalLength (patched), EP 0x82
    const size_t vsHdrPos = d.size();
    d.push_back(0x0D); d.push_back(0x24); d.push_back(0x01);
    d.push_back(0x01);
    d.push_back(0x00); d.push_back(0x00);   // wTotalLength (patched)
    d.push_back(0x82);
    d.push_back(0x01);                       // bmInfo
    d.push_back(0x03);                       // bTerminalLink
    d.push_back(0x01);                       // bStillCaptureMethod
    d.push_back(0x01); d.push_back(0x00);    // bTriggerSupport, bTriggerUsage
    d.push_back(0x00);                       // bControlSize

    const bool mjpg = (m_cfg.format == "mjpeg");
    // bAspectRatioX/Y: the frame's pixel-aspect-independent width:height in
    // simplest form (e.g. 16:9). Setting 0,0 (unspecified) makes VLC fall back
    // to a default (often 4:3) DAR, which stretches a 16:9 picture vertically
    // ("画面拉高"). Compute the real X:Y from the configured resolution so
    // usbvideo/VLC display the correct aspect ratio.
    const int g = gcd_int(m_cfg.width, m_cfg.height);
    const uint8_t arx = (uint8_t)(m_cfg.width  / g);
    const uint8_t ary = (uint8_t)(m_cfg.height / g);
    if (mjpg) {
        // VS Format (11) VS_FORMAT_MJPEG (0x06): per UVC spec MJPEG is a
        // standard compressed format and has NO GUID and NO bBitsPerPixel
        // (those belong to VS_FORMAT_UNCOMPRESSED). bLength=0x0B.
        d.insert(d.end(), { 0x0B, 0x24, 0x06, 0x01, 0x01,
                            0x00, /* bmFlags: sample size not fixed */
                            0x01, /* bDefaultFrameIndex */
                            arx, ary, /* aspect ratio (e.g. 16, 9) */
                            0x00, 0x00 }); /* interlace, copy */
    } else {
        // VS Format (27) VS_FORMAT_UNCOMPRESSED (0x04) + "YUY2" GUID.
        d.push_back(0x1B); d.push_back(0x24);
        d.push_back(0x04);                      // VS_FORMAT_UNCOMPRESSED
        d.push_back(0x01);                      // bFormatIndex
        d.push_back(0x01);                      // bNumFrameDescriptors
        d.insert(d.end(), { 0x59, 0x55, 0x59, 0x32, 0x00, 0x00, 0x10, 0x00,
                            0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 });
        d.push_back(0x10);                      /* bBitsPerPixel = 16 */
        d.push_back(0x01);                      /* bDefaultFrameIndex */
        d.push_back(arx); d.push_back(ary);     /* aspect ratio (e.g. 16, 9) */
        d.push_back(0x00); d.push_back(0x00);   /* interlace, copy */
    }

    // VS Frame 1 (30): YUY2 uses VS_FRAME_UNCOMPRESSED (0x05); MJPEG uses
    // VS_FRAME_MJPEG (0x07). Same 30-byte layout.
    d.push_back(0x1E); d.push_back(0x24);
    d.push_back(mjpg ? 0x07 : 0x05);
    d.push_back(0x01);                              // bFrameIndex
    d.push_back(0x00);                              // bmCapabilities
    d.push_back((uint8_t)(m_cfg.width & 0xFF));  d.push_back((uint8_t)(m_cfg.width >> 8));   // wWidth
    d.push_back((uint8_t)(m_cfg.height & 0xFF)); d.push_back((uint8_t)(m_cfg.height >> 8));  // wHeight
    {
        uint8_t tmp[4];
        put_le32(tmp, bitRate); d.insert(d.end(), tmp, tmp + 4);   // dwMinBitRate
        put_le32(tmp, bitRate); d.insert(d.end(), tmp, tmp + 4);   // dwMaxBitRate
        put_le32(tmp, frameBytes); d.insert(d.end(), tmp, tmp + 4);// dwMaxVideoFrameBufferSize
        put_le32(tmp, interval);  d.insert(d.end(), tmp, tmp + 4); // dwDefaultFrameInterval
    }
    d.push_back(0x01);                              // bFrameIntervalType = 1 discrete
    {
        uint8_t tmp[4];
        put_le32(tmp, interval); d.insert(d.end(), tmp, tmp + 4);  // dwFrameInterval[0]
    }

    // VS Color Matching (6): sRGB, BT.601, BT.601 matrix
    d.insert(d.end(), { 0x06, 0x24, 0x0D, 0x01, 0x01, 0x04 });

    // EP 0x82 isochronous IN (bmAttributes 0x05), wMaxPacketSize 0x1400.
    // NOTE: do NOT change this to a USB2.0 "legal" 0x0C00 (3072) -- tested
    // 2026-08-25 and it produced a black screen. usbvideo.sys negotiates its
    // own packet size regardless (tlen 393216/128), and 0x1400 works (22-25fps
    // after the cross-URB fix). Keep 0x1400.
    d.insert(d.end(), { 0x07, 0x05, 0x82, 0x05, 0x00, 0x14, 0x01 });

    // Patch wTotalLength (config header) and VS input header wTotalLength.
    const uint16_t cfgTotal = (uint16_t)d.size();
    put_le16(d.data() + cfgPos + 2, cfgTotal);

    // VS Input Header wTotalLength = length of the VS descriptor block
    // (from the VS input header through the last VS frame descriptor),
    // EXCLUDING the trailing VS Color Matching and ISO EP descriptors.
    // YUY2 format = 27 B, MJPEG format = 11 B (VS_FORMAT_MJPEG, no GUID).
    // wTotalLength sits at offset +4/+5 from vsHdrPos.
    const uint16_t vsFmtLen = m_cfg.format == "mjpeg" ? 11 : 27;
    const uint16_t vsTotal = 13 + vsFmtLen + 30;   // header + format + 1 frame
    put_le16(d.data() + vsHdrPos + 4, vsTotal);

    // VC Header wTotalLength = length of the VC descriptor block from the VC
    // input header through the Output Terminal, EXCLUDING the interrupt EP —
    // matching the verified baseline (VC header+cam+PU+OT = 13+18+12+9=52).
    // wTotalLength sits at offset +5/+6 from vcHdrPos.
    const uint16_t vcTotal = 13 + 18 + 12 + 9;
    put_le16(d.data() + vcHdrPos + 5, vcTotal);
}

// ------------------------------------------------------------------
// String descriptors (UTF-16LE, incl. 2-byte header)
// ------------------------------------------------------------------
void UvcDevice::appendUtf16Descriptor(std::vector<uint8_t>& out,
                                      const std::string& text)
{
    out.clear();
    size_t chars = text.size(); // ASCII assumption; multi-byte would need conversion
    out.push_back((uint8_t)((2 + chars * 2) & 0xFF));
    out.push_back(0x03); // STRING descriptor type
    for (char c : text)
        out.push_back((uint8_t)c), out.push_back(0);
}

void UvcDevice::buildStringDescriptors()
{
    m_strLang.clear();
    m_strLang.insert(m_strLang.end(), { 0x04, 0x03, 0x09, 0x04 }); // LANGID en-US

    appendUtf16Descriptor(m_strMfg, "VCam");
    appendUtf16Descriptor(m_strProd, m_cfg.name);
    if (!m_cfg.serial.empty())
        appendUtf16Descriptor(m_strSerial, m_cfg.serial);
}

const uint8_t* UvcDevice::stringDescriptor(uint8_t idx) const
{
    switch (idx) {
    case 0:  return m_strLang.data();
    case 1:  return m_strMfg.data();
    case 2:  return m_strProd.data();
    case 3:  return m_cfg.serial.empty() ? nullptr : m_strSerial.data();
    default: return nullptr;
    }
}

size_t UvcDevice::stringDescriptorLen(uint8_t idx) const
{
    switch (idx) {
    case 0:  return m_strLang.size();
    case 1:  return m_strMfg.size();
    case 2:  return m_strProd.size();
    case 3:  return m_cfg.serial.empty() ? 0 : m_strSerial.size();
    default: return 0;
    }
}

// ------------------------------------------------------------------
// VS_PROBE_CONTROL / VS_COMMIT_CONTROL (48 B, UVC 1.5)
// MIN/MAX/DEF/CUR must return *different* ranges so usbvideo.sys's
// MIN <= DEF <= MAX check passes (CamUVC-verified).
// ------------------------------------------------------------------
void UvcDevice::buildProbeControl(uint8_t* dst, int mode) const
{
    memset(dst, 0, 48);

    put_le16(dst + 0, 0x0001);      /* bmHint */
    dst[2] = 1;                     /* bFormatIndex = YUY2 */
    put_le32(dst + 4, 10000000u / (uint32_t)m_cfg.fps); /* dwFrameInterval */
    put_le16(dst + 8, 0);           /* wKeyFrameRate */
    put_le16(dst + 10, 0);          /* wPFrameRate */
    put_le16(dst + 12, 0);          /* wCompQuality */
    put_le16(dst + 14, 0);          /* wCompWindowSize */
    put_le16(dst + 16, 0x000A);     /* wDelay = 10 */
    put_le32(dst + 26, 1);          /* dwClockFrequency = 1 */
    dst[30] = 0;                    /* bmFramingInfo */
    dst[31] = 0x50;                 /* bPreferedVersion */
    dst[32] = 0x00;                 /* bMinVersion */
    dst[33] = 0x50;                 /* bMaxVersion */

    if (mode == PROBE_RES)
        return;

    /* GET_DEF / GET_MIN / GET_MAX / GET_CUR：恒用配置帧（与 MediaPipeline 产出一致） */
    dst[3] = 1;                                     /* bFrameIndex */
    {
        const bool mjpgDesc = (m_cfg.format == "mjpeg");
        const uint32_t frameSize = mjpgDesc ? (uint32_t)(m_cfg.width * m_cfg.height)
                                            : (uint32_t)(m_cfg.width * m_cfg.height * 2);
        put_le32(dst + 18, frameSize);              /* dwMaxVideoFrameSize */
    }
    put_le32(dst + 22, 3072);                       /* dwMaxPayloadTransferSize */
}

int UvcDevice::parseProbeControl(const uint8_t* src, size_t len)
{
    (void)src; (void)len;
    return 0; /* accept anything */
}

// ------------------------------------------------------------------
// ep0: standard + UVC class requests
// ------------------------------------------------------------------
int UvcDevice::handleSetup(const uint8_t setup[8],
                           uint8_t* outData, size_t outCap, size_t* outLen)
{
    const uint8_t  bmReq   = setup[0];
    const uint8_t  bReq    = setup[1];
    const uint16_t wValue  = (uint16_t)(setup[2] | (setup[3] << 8));
    const uint16_t wIndex  = (uint16_t)(setup[4] | (setup[5] << 8));
    const uint16_t wLength = (uint16_t)(setup[6] | (setup[7] << 8));
    *outLen = 0;

    /* Standard requests (type = 0) */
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
        case 0x0B: /* SET_INTERFACE */
            return 0;
        case 0x06: { /* GET_DESCRIPTOR */
            const uint8_t type = (uint8_t)(wValue >> 8);
            const uint8_t idx  = (uint8_t)(wValue & 0xFF);
            const uint8_t* desc = nullptr;
            size_t len = 0;
            switch (type) {
            case 0x01: desc = devDescriptor();            len = m_devDesc.size(); break;
            case 0x02: desc = cfgDescriptor();            len = m_cfgDesc.size(); break;
            case 0x03:
                desc = stringDescriptor(idx);
                len  = stringDescriptorLen(idx);
                if (!desc) return -usbip::EPIPE_LNX;
                break;
            case 0x05: { /* ENDPOINT: extract Nth endpoint from config */
                const uint8_t* cfg = m_cfgDesc.data();
                size_t off = 0; int n = 0;
                while (off + 2 <= m_cfgDesc.size()) {
                    uint8_t dl = cfg[off];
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
            case 0x06: /* DEVICE_QUALIFIER: USB 2.0 -> STALL */
                return -usbip::EPIPE_LNX;
            case 0x0F: /* BOS: none -> STALL */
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
        case 0x0A: /* GET_INTERFACE */
            if (outCap >= 1) { outData[0] = 0; *outLen = 1; }
            return 0;
        default:
            return -usbip::EPIPE_LNX;
        }
    }

    /* Class requests (type = 1) */
    if ((bmReq & 0x60) == 0x20)
        return handleUvcClassRequest(bmReq, bReq, wValue, wIndex, wLength,
                                     outData, outCap, outLen);

    /* Vendor requests (type = 2): accept silently */
    if ((bmReq & 0x60) == 0x40)
        return 0;

    return -usbip::EPIPE_LNX;
}

int UvcDevice::handleUvcClassRequest(uint8_t bmReq, uint8_t bReq,
                                     uint16_t wValue, uint16_t wIndex,
                                     uint16_t wLength,
                                     uint8_t* outData, size_t outCap,
                                     size_t* outLen)
{
    const uint8_t  cs    = (uint8_t)(wValue >> 8); /* control selector */
    const uint8_t  iface = (uint8_t)(wIndex & 0xFF);
    const bool     isIn  = (bmReq & 0x80) != 0;

    if (iface == 1) { /* VideoStreaming */
        switch (cs) {
        case 0x01: /* VS_PROBE_CONTROL */
        case 0x02: /* VS_COMMIT_CONTROL */
            if (bReq == 0x01) { /* SET_CUR: payload was drained */
                (void)wLength;
                return 0;
            }
            if (isIn) {
                switch (bReq) {
                case 0x85: /* GET_LEN (UVC 1.5 Probe/Commit = 48 B) */
                    if (outCap >= 2) { outData[0] = 48; outData[1] = 0; *outLen = 2; }
                    return 0;
                case 0x86: /* GET_INFO */
                    if (outCap >= 1) { outData[0] = 0x03; *outLen = 1; }
                    return 0;
                case 0x81: /* GET_CUR */
                    if (outCap >= 48) { buildProbeControl(outData, PROBE_CUR); *outLen = 48; }
                    return 0;
                case 0x82: /* GET_MIN */
                    if (outCap >= 48) { buildProbeControl(outData, PROBE_MIN); *outLen = 48; }
                    return 0;
                case 0x83: /* GET_MAX */
                    if (outCap >= 48) { buildProbeControl(outData, PROBE_MAX); *outLen = 48; }
                    return 0;
                case 0x84: /* GET_RES */
                    if (outCap >= 48) { buildProbeControl(outData, PROBE_RES); *outLen = 48; }
                    return 0;
                case 0x87: /* GET_DEF */
                    if (outCap >= 48) { buildProbeControl(outData, PROBE_DEF); *outLen = 48; }
                    return 0;
                default:
                    return -usbip::EPIPE_LNX;
                }
            }
            return -usbip::EPIPE_LNX;
        default:
            return -usbip::EPIPE_LNX;
        }
    }

    if (iface == 0) { /* VideoControl */
        switch (bReq) {
        case 0x01: /* SET_CUR */
            return 0;
        case 0x86: /* GET_INFO: support GET+SET */
            if (outCap >= 1) { outData[0] = 0x03; *outLen = 1; }
            return 0;
        case 0x81: case 0x82: case 0x83: case 0x84: case 0x87:
            {
                size_t n = wLength > 2 ? 2 : wLength;
                if (n > outCap) n = outCap;
                memset(outData, 0, n);
                if (bReq == 0x83) outData[0] = 100;
                if (bReq == 0x84) outData[0] = 1;
                *outLen = n;
            }
            return 0;
        default:
            return -usbip::EPIPE_LNX;
        }
    }

    return -usbip::EPIPE_LNX;
}
