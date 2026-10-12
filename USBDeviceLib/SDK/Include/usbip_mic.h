#ifndef USBIP_MIC_H
#define USBIP_MIC_H

#include <stdint.h>
#include <wchar.h>

#if defined(_WIN32) && defined(USBIP_MIC_SHARED)
#  if defined(USBIP_MIC_BUILD)
#    define USBIP_MIC_API __declspec(dllexport)
#  else
#    define USBIP_MIC_API __declspec(dllimport)
#  endif
#else
#  define USBIP_MIC_API
#endif

#if defined(_WIN32)
#  define USBIP_MIC_CALL __cdecl
#else
#  define USBIP_MIC_CALL
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef void* USBIP_MIC_HANDLE;
typedef void (USBIP_MIC_CALL *USBIP_MIC_LOG_FN)(const char* messageUtf8, void* context);

enum {
    USBIP_MIC_OK = 0,
    USBIP_MIC_E_INVALID_ARGUMENT = -1,
    USBIP_MIC_E_FILE = -2,
    USBIP_MIC_E_SOCKET = -3,
    USBIP_MIC_E_STATE = -4,
    USBIP_MIC_E_INTERNAL = -5
};

typedef struct USBIP_MIC_FILE_INFO {
    uint32_t structSize;
    uint32_t sampleRate;
    uint32_t channels;
    uint32_t sourceBitsPerSample;
    uint64_t durationMs;
    char codec[32];
} USBIP_MIC_FILE_INFO;

typedef struct USBIP_MIC_CONFIG {
    uint32_t structSize;
    uint16_t tcpPort;
    uint16_t idVendor;
    uint16_t idProduct;
    uint16_t reserved0;
    uint32_t sampleRate;
    uint32_t channels;
    uint32_t bitsPerSample;
    uint32_t loop;
    uint32_t initialVolumePercent;
    const wchar_t* deviceName;
    const wchar_t* filePath;
    USBIP_MIC_LOG_FN logCallback;
    void* logContext;
} USBIP_MIC_CONFIG;

typedef struct USBIP_MIC_STATS {
    uint32_t structSize;
    uint32_t running;
    uint32_t attached;
    uint32_t streaming;
    uint32_t playing;
    uint64_t isoRequests;
    uint64_t isoPackets;
    uint64_t audioBytes;
    uint64_t sourceUnderruns;
} USBIP_MIC_STATS;

typedef struct USBIP_MIC_AUDIO_METRICS {
    uint32_t structSize;
    uint32_t sampleRate;
    uint32_t channels;
    uint32_t reserved0;
    uint64_t analyzedFrames;
    double rmsDbfs;
    double peakDbfs;
    double dcOffset;
    double zeroCrossingRate;
} USBIP_MIC_AUDIO_METRICS;

USBIP_MIC_API int USBIP_MIC_CALL UsbipMicProbeFile(
    const wchar_t* filePath, USBIP_MIC_FILE_INFO* info);
USBIP_MIC_API int USBIP_MIC_CALL UsbipMicAnalyzeFile(
    const wchar_t* filePath, uint32_t sampleRate, uint32_t channels,
    uint32_t seconds, USBIP_MIC_AUDIO_METRICS* metrics);
USBIP_MIC_API USBIP_MIC_HANDLE USBIP_MIC_CALL UsbipMicCreate(void);
USBIP_MIC_API void USBIP_MIC_CALL UsbipMicDestroy(USBIP_MIC_HANDLE handle);
USBIP_MIC_API int USBIP_MIC_CALL UsbipMicStart(
    USBIP_MIC_HANDLE handle, const USBIP_MIC_CONFIG* config);
USBIP_MIC_API void USBIP_MIC_CALL UsbipMicStop(USBIP_MIC_HANDLE handle);
USBIP_MIC_API int USBIP_MIC_CALL UsbipMicGetStats(
    USBIP_MIC_HANDLE handle, USBIP_MIC_STATS* stats);
USBIP_MIC_API const char* USBIP_MIC_CALL UsbipMicVersion(void);

#ifdef __cplusplus
}
#endif

#endif
