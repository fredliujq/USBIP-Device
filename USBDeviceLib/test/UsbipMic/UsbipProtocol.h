/*
 * UsbipProtocol.h  —— 网络麦克风（UsbipMic）库自带的 USB/IP 线协议定义
 *
 * 与网络摄像头库（Usbip/UsbipProtocol.h）内容等价、各留一份：两个库互相独立，
 * 以后任一侧要按自己的需要调整，不会牵动另一边。
 *
 * USB/IP v1.1.1 wire protocol constants & structures (network byte order
 * for all multi-byte fields, except where noted).
 *
 * References:
 *   <linux>/Documentation/usb/usbip_protocol.rst
 *   usbip-win include/usbip/proto.h
 */
#pragma once

#include <cstdint>
#include <cstring>

namespace usbip {

inline constexpr uint16_t VERSION = 0x0111;

// OP codes
inline constexpr uint16_t OP_REQ_DEVLIST = 0x8005;
inline constexpr uint16_t OP_REP_DEVLIST = 0x0005;
inline constexpr uint16_t OP_REQ_IMPORT  = 0x8003;
inline constexpr uint16_t OP_REP_IMPORT  = 0x0003;

// URB phase commands
inline constexpr uint32_t CMD_SUBMIT = 1;
inline constexpr uint32_t CMD_UNLINK = 2;
inline constexpr uint32_t RET_SUBMIT = 3;
inline constexpr uint32_t RET_UNLINK = 4;

// Linux errno values used by usbip
inline constexpr int ENOENT_LNX     = 2;
inline constexpr int EPIPE_LNX      = 32;
inline constexpr int ECONNRESET_LNX = 104;

inline constexpr int BUS_ID_SIZE  = 32;
inline constexpr int DEV_PATH_MAX = 256;

// usbip_usb_device: packed, 312 bytes
#pragma pack(push, 1)
struct usb_device {
    char     path[DEV_PATH_MAX];   // 256
    char     busid[BUS_ID_SIZE];   //  32
    uint32_t busnum;               //   4
    uint32_t devnum;               //   4
    uint32_t speed;                //   4  (USB_SPEED_*)
    uint16_t idVendor;             //   2
    uint16_t idProduct;            //   2
    uint16_t bcdDevice;            //   2
    uint8_t  bDeviceClass;         //   1
    uint8_t  bDeviceSubClass;      //   1
    uint8_t  bDeviceProtocol;      //   1
    uint8_t  bConfigurationValue;  //   1
    uint8_t  bNumConfigurations;   //   1
    uint8_t  bNumInterfaces;       //   1
}; // = 312

struct usb_interface {
    uint8_t bInterfaceClass;
    uint8_t bInterfaceSubClass;
    uint8_t bInterfaceProtocol;
    uint8_t padding;
}; // = 4
#pragma pack(pop)

static_assert(sizeof(usb_device) == 312, "usbip_usb_device size");
static_assert(sizeof(usb_interface) == 4, "usbip_usb_interface size");

// USBIP_CMD_SUBMIT / USBIP_RET_SUBMIT header: 48 bytes
#pragma pack(push, 1)
struct header {
    uint32_t command;                //   0
    uint32_t seqnum;                 //   4
    uint32_t devid;                  //   8
    uint32_t direction;              //  12
    uint32_t ep;                     //  16
    uint32_t transfer_flags;         //  20
    int32_t  transfer_buffer_length; //  24
    int32_t  start_frame;            //  28
    int32_t  number_of_packets;      //  32
    int32_t  interval;               //  36
    uint8_t  setup[8];               //  40
}; // = 48
#pragma pack(pop)

static_assert(sizeof(header) == 48, "usbip header size");

// Per-isochronous-packet descriptor carried after a RET_SUBMIT header.
// 16 bytes each; server sends compacted data (offsets are 0..n-1 of the
// actual payload, no gaps).
struct iso_packet_descriptor {
    uint32_t offset;        // byte offset within the transfer buffer
    uint32_t length;        // expected length
    uint32_t actual_length; // returned length
    uint32_t status;        // Linux errno-ish status (0 = success)
}; // = 16

// Endpoint direction helpers
inline constexpr uint32_t EP_DIR_IN = 1;

} // namespace usbip
