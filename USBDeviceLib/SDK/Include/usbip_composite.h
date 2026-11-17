#ifndef USBIP_COMPOSITE_H
#define USBIP_COMPOSITE_H
/* usbip_composite.h —— 【USB/IP 复合设备】稳定 C ABI
 *
 * 一个句柄 = 一台【复合 USB 设备】：同一条 USB/IP 连接、同一份配置描述符里
 * 同时声明 UVC（摄像头）与 UAC（麦克风）两个功能，Windows 侧由 usbccgp.sys
 * 按 IAD 拆成两个子设备，分别被 usbvideo.sys 与 usbaudio.sys 认领。
 *
 *   配置描述符布局（4 个接口，2 个 IAD）：
 *     IAD #1 (Video)   iface0 VideoControl        EP 0x83 中断 IN
 *                      iface1 VideoStreaming      EP 0x82 等时 IN
 *     IAD #2 (Audio)   iface2 AudioControl
 *                      iface3 AudioStreaming      EP 0x81 等时 IN
 *
 * 媒体侧与【本地复合库】（composite_source.h）完全同构 —— 直接复用它：
 *   一个句柄 = 一个复合媒体源：同一个文件、同一个解码循环，
 *     视频帧（YUY2 / MJPEG）→ UVC 等时端点；
 *     音频 PCM（S16）       → UAC 等时端点。
 *   因此音画同步（主时钟 = 音频已播位置、开麦裁剪对齐、接入窗口压音频）
 *   与本地 Composite 是同一份实现，不是另写一套。
 *
 * 与本地版本的差别只有"出口"：
 *   本地  = 帧推给 Camera 库的 VCamCameraPushFrame、PCM 交给 MicDevice 回调；
 *   这里  = 帧切成 UVC 等时负载、PCM 切成 UAC 等时包，都从同一条 TCP 连接回给
 *           usbip-win2。开播边沿也从"本地摄像头状态回调"换成"USB/IP 的
 *           VS_COMMIT / SET_INTERFACE"。
 */
#include <stdint.h>
#include <wchar.h>

#if defined(_WIN32) && defined(USBIP_COMP_SHARED)
#  if defined(USBIP_COMP_BUILD)
#    define USBIP_COMP_API __declspec(dllexport)
#  else
#    define USBIP_COMP_API __declspec(dllimport)
#  endif
#else
#  define USBIP_COMP_API
#endif

#if defined(_WIN32)
#  define USBIP_COMP_CALL __cdecl
#else
#  define USBIP_COMP_CALL
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef void* USBIP_COMP_HANDLE;
typedef void (USBIP_COMP_CALL *USBIP_COMP_LOG_FN)(const char* messageUtf8, void* context);

enum {
    USBIP_COMP_OK = 0,
    USBIP_COMP_E_INVALID_ARGUMENT = -1,
    USBIP_COMP_E_FILE = -2,
    USBIP_COMP_E_SOCKET = -3,
    USBIP_COMP_E_STATE = -4,
    USBIP_COMP_E_INTERNAL = -5
};

/* 视频输出格式：与 composite_source.h 的 COMP_VIDEO_FORMAT 同一套取值。
 * 描述符侧只声明一路格式：YUY2 = 未压缩格式描述符；MJPEG = MJPEG 格式描述符。
 * （UVC 侧的 H.264 / H.265 描述符本库尚未实现，故不支持。） */
enum {
    USBIP_COMP_VF_YUY2  = 0,
    USBIP_COMP_VF_MJPEG = 3
};

/* 媒体文件探测结果 */
typedef struct USBIP_COMP_FILE_INFO {
    uint32_t structSize;
    int      hasVideo;
    int      hasAudio;
    int      width;
    int      height;
    int      fps;              /* 0 = 拿不到（取默认 30） */
    int      sampleRate;
    int      channels;
    uint64_t durationMs;
    char     videoCodec[32];
    char     audioCodec[32];
} USBIP_COMP_FILE_INFO;

typedef struct USBIP_COMP_CONFIG {
    uint32_t structSize;
    uint16_t tcpPort;               /* 0 = 3240 */
    uint16_t idVendor;              /* 0 = 0xBB20 */
    uint16_t idProduct;             /* 0 = 0xCD10（复合设备，区别于单功能设备） */
    uint16_t reserved0;

    int  width;                     /* <=0 = 跟随源；拿不到源时 640 */
    int  height;                    /* <=0 = 跟随源；拿不到源时 480 */
    int  fps;                       /* <=0 = 跟随源；拿不到源时 30 */
    int  videoFormat;               /* USBIP_COMP_VF_*（默认 MJPEG） */

    int  sampleRate;                /* <=0 = 跟随源；拿不到源时 48000 */
    int  channels;                  /* <=0 = 跟随源；拿不到源时 2 */
    int  mjpegQuality;              /* 1..100，<=0 = 库内默认 95 */
    int  loop;                      /* 非 0 = 循环播放（复合源默认即循环列表） */

    const wchar_t* deviceName;      /* iProduct；NULL = 默认名 */
    const wchar_t* filePath;        /* 媒体文件（UTF-16）；NULL/空 = 彩条 + 静音 */

    USBIP_COMP_LOG_FN logCallback;
    void* logContext;

    /* 诊断开关：非 0 = 描述符里【不含】对应功能。默认两者都含（这才是复合
     * 设备）。单独关掉一个可以把设备退化成单功能设备，用来隔离定位主机侧的
     * 问题（例如某一半导致驱动异常时，先确认是哪一半）。 */
    int  disableVideo;
    int  disableAudio;
    int  reserved1;
} USBIP_COMP_CONFIG;

typedef struct USBIP_COMP_STATS {
    uint32_t structSize;
    uint32_t running;
    uint32_t attached;              /* 已被 usbip 客户端 import */
    uint32_t videoStreaming;        /* 主机打开视频流（VS_COMMIT） */
    uint32_t audioStreaming;        /* 主机打开音频流（UAC alt1） */
    uint32_t playing;               /* 复合源已开播 */
    uint32_t reserved0;
    uint64_t isoRequests;           /* 等时 URB 总数（视频 + 音频） */
    uint64_t videoFrames;           /* 已送出的完整视频帧数 */
    uint64_t videoBytes;            /* 视频等时负载字节数 */
    uint64_t audioPackets;          /* 音频等时包数（1 包 = 1ms） */
    uint64_t audioBytes;            /* 音频 PCM 字节数 */
    uint64_t audioUnderruns;        /* 音频供数不足（补静音）次数 */
} USBIP_COMP_STATS;

/* ---- 媒体文件探测（供 UI "选文件后自动填参数"）----
 * 成功返回 USBIP_COMP_OK；打不开返回 USBIP_COMP_E_FILE。 */
USBIP_COMP_API int USBIP_COMP_CALL UsbipCompProbeFile(
    const wchar_t* filePath, USBIP_COMP_FILE_INFO* info);

USBIP_COMP_API USBIP_COMP_HANDLE USBIP_COMP_CALL UsbipCompCreate(void);
USBIP_COMP_API void USBIP_COMP_CALL UsbipCompDestroy(USBIP_COMP_HANDLE handle);

/* 启动复合设备服务：建媒体源 + 生成描述符 + 监听 TCP 端口。
 * 之后由 usbip 客户端（usbip-win2: usbip.exe attach -r 127.0.0.1 -b 1-1）挂载。 */
USBIP_COMP_API int USBIP_COMP_CALL UsbipCompStart(
    USBIP_COMP_HANDLE handle, const USBIP_COMP_CONFIG* config);
USBIP_COMP_API void USBIP_COMP_CALL UsbipCompStop(USBIP_COMP_HANDLE handle);
USBIP_COMP_API int USBIP_COMP_CALL UsbipCompGetStats(
    USBIP_COMP_HANDLE handle, USBIP_COMP_STATS* stats);
USBIP_COMP_API const char* USBIP_COMP_CALL UsbipCompVersion(void);

#ifdef __cplusplus
}
#endif

#endif /* USBIP_COMPOSITE_H */
