/*
 * UvcDevice.h
 *
 * Emulated UVC (USB Video Class) device for usbip-win (WDM).
 *
 * Layout:  IAD + VideoControl interface (alt 0, with status EP) +
 *          VideoStreaming interface (alt 0 descriptors-only, alt 1 ISO IN).
 *
 * This device is now *parameterised*: each instance is created with a
 * Config (name / width / height / fps / VID / PID / serial). Descriptors
 * are generated dynamically in the constructor so multiple cameras with
 * different geometry / names can coexist (multi-camera support).
 *
 * Descriptor set = USB 2.0 High-Speed UVC (derived from the UDECX verified
 * video-out baseline): bcdUVC=0x0150, bcdUSB=0x0200, bcdDevice=0x0000,
 * OutTerm wTerminalType=0x0101, ISO EP wMaxPacketSize=0x1400
 * (3 x 1024 = 3072 B/microframe), no SS EP Companion, no BOS,
 * Probe dwMaxPayloadTransferSize=3072.
 */
#pragma once

#include <cstdint>
#include <cstddef>
#include <vector>
#include <string>

class UvcDevice {
public:
    struct Config {
        std::string name    = "VCam Virtual Camera";
        int         width   = 640;
        int         height  = 480;
        int         fps     = 30;
        uint16_t    idVendor  = 0xBB20;
        uint16_t    idProduct = 0xCC10;
        uint16_t    bcdDevice = 0x0000;
        uint32_t    speed   = 3;            // USB_SPEED_HIGH
        std::string serial  = "";           // optional iSerial
        int         serialIdx = 0;          // per-device serial desc index (0=none)
        bool        pidExplicit = false;    // true if the caller set idProduct explicitly
        std::string format = "yuy2";        // "yuy2" / "mjpeg" (h264/h265 reserved)
        std::string videoPath = "";         // optional local video file to play
    };

    explicit UvcDevice(Config cfg = {});
    ~UvcDevice();

    const Config& config() const { return m_cfg; }

    // ---- descriptors (generated in ctor) ----
    const uint8_t* devDescriptor() const   { return m_devDesc.data(); }
    const uint8_t* cfgDescriptor() const   { return m_cfgDesc.data(); }
    size_t cfgDescriptorLen() const        { return m_cfgDesc.size(); }
    const uint8_t* stringDescriptor(uint8_t idx) const;
    size_t stringDescriptorLen(uint8_t idx) const;

    // Video stream geometry.
    int width()  const { return m_cfg.width; }
    int height() const { return m_cfg.height; }
    int fps()    const { return m_cfg.fps; }

    // ---- URB-phase ep0 handling ----
    // setup: 8-byte SETUP packet. For IN transfers fills outData;
    // returns Linux errno (0 = success).
    int handleSetup(const uint8_t setup[8],
                    uint8_t* outData, size_t outCap, size_t* outLen);

private:
    Config m_cfg;

    // Generated descriptor buffers.
    std::vector<uint8_t> m_devDesc;
    std::vector<uint8_t> m_cfgDesc;
    std::vector<uint8_t> m_strLang;
    std::vector<uint8_t> m_strMfg;
    std::vector<uint8_t> m_strProd;
    std::vector<uint8_t> m_strSerial;

    void buildDeviceDescriptor();
    void buildConfigDescriptor();
    void buildStringDescriptors();
    // Encode a UTF-8 std::string into UTF-16LE descriptor bytes (incl. header).
    void appendUtf16Descriptor(std::vector<uint8_t>& out, const std::string& text);

    int handleUvcClassRequest(uint8_t bmReq, uint8_t bReq,
                              uint16_t wValue, uint16_t wIndex, uint16_t wLength,
                              uint8_t* outData, size_t outCap, size_t* outLen);

    // VS_PROBE_CONTROL / VS_COMMIT_CONTROL helpers (UVC 1.5, 48 bytes).
    // mode: 0=MIN 1=MAX 2=DEF 3=CUR 4=RES.
    enum { PROBE_MIN = 0, PROBE_MAX = 1, PROBE_DEF = 2, PROBE_CUR = 3, PROBE_RES = 4 };
    void buildProbeControl(uint8_t* dst, int mode) const;
    static int  parseProbeControl(const uint8_t* src, size_t len);
};
