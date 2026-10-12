#include "usbip_mic.h"

#include "AudioFileSource.h"
#include "UsbipMicServer.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <vector>

namespace {

struct MicHandle {
    std::mutex mutex;
    UsbipMicServer server;
};

bool validFileInfo(USBIP_MIC_FILE_INFO* info)
{
    return info != nullptr && info->structSize >= sizeof(USBIP_MIC_FILE_INFO);
}

bool validConfig(const USBIP_MIC_CONFIG* config)
{
    return config != nullptr && config->structSize >= sizeof(USBIP_MIC_CONFIG) &&
           config->filePath != nullptr && config->filePath[0] != L'\0';
}

} // namespace

extern "C" USBIP_MIC_API int USBIP_MIC_CALL UsbipMicProbeFile(
    const wchar_t* filePath, USBIP_MIC_FILE_INFO* info)
{
    if (filePath == nullptr || filePath[0] == L'\0' || !validFileInfo(info))
        return USBIP_MIC_E_INVALID_ARGUMENT;

    AudioFileInfo sourceInfo;
    if (!AudioFileSource::probe(filePath, sourceInfo))
        return USBIP_MIC_E_FILE;

    std::memset(info, 0, sizeof(*info));
    info->structSize = sizeof(*info);
    info->sampleRate = sourceInfo.sampleRate;
    info->channels = sourceInfo.channels;
    info->sourceBitsPerSample = sourceInfo.bitsPerSample;
    info->durationMs = sourceInfo.durationMs;
    std::strncpy(info->codec, sourceInfo.codec.c_str(), sizeof(info->codec) - 1);
    info->codec[sizeof(info->codec) - 1] = '\0';
    return USBIP_MIC_OK;
}

extern "C" USBIP_MIC_API int USBIP_MIC_CALL UsbipMicAnalyzeFile(
    const wchar_t* filePath, uint32_t sampleRate, uint32_t channels,
    uint32_t seconds, USBIP_MIC_AUDIO_METRICS* metrics)
{
    if (filePath == nullptr || filePath[0] == L'\0' || metrics == nullptr ||
        metrics->structSize < sizeof(USBIP_MIC_AUDIO_METRICS))
        return USBIP_MIC_E_INVALID_ARGUMENT;

    AudioFileInfo info;
    if (!AudioFileSource::probe(filePath, info))
        return USBIP_MIC_E_FILE;
    if (sampleRate == 0)
        sampleRate = std::clamp<uint32_t>(info.sampleRate, 8000, 96000);
    if (channels == 0)
        channels = std::clamp<uint32_t>(info.channels, 1, 2);
    if (sampleRate < 8000 || sampleRate > 96000 || channels < 1 || channels > 2)
        return USBIP_MIC_E_INVALID_ARGUMENT;
    seconds = std::clamp<uint32_t>(seconds == 0 ? 5u : seconds, 1u, 30u);

    AudioFileSource source;
    if (!source.open(filePath, sampleRate, channels, false))
        return USBIP_MIC_E_FILE;

    const uint64_t wantedFrames = static_cast<uint64_t>(sampleRate) * seconds;
    const size_t blockAlign = static_cast<size_t>(channels) * sizeof(int16_t);
    std::vector<uint8_t> buffer(4096u * blockAlign);
    uint64_t frames = 0;
    long double sumSquares = 0.0;
    long double sum = 0.0;
    double peak = 0.0;
    uint64_t crossings = 0;
    double previous = 0.0;
    bool havePrevious = false;

    while (frames < wantedFrames) {
        const uint64_t leftFrames = wantedFrames - frames;
        const size_t requestFrames = static_cast<size_t>(
            std::min<uint64_t>(leftFrames, buffer.size() / blockAlign));
        const size_t received = source.read(buffer.data(), requestFrames * blockAlign);
        const size_t receivedFrames = received / blockAlign;
        if (receivedFrames == 0)
            break;
        const int16_t* samples = reinterpret_cast<const int16_t*>(buffer.data());
        for (size_t frame = 0; frame < receivedFrames; ++frame) {
            double mono = 0.0;
            for (uint32_t channel = 0; channel < channels; ++channel)
                mono += static_cast<double>(samples[frame * channels + channel]) / 32768.0;
            mono /= static_cast<double>(channels);
            sumSquares += mono * mono;
            sum += mono;
            peak = std::max(peak, std::abs(mono));
            if (havePrevious && ((previous < 0.0 && mono >= 0.0) ||
                                 (previous >= 0.0 && mono < 0.0)))
                ++crossings;
            previous = mono;
            havePrevious = true;
        }
        frames += receivedFrames;
    }

    if (frames == 0)
        return USBIP_MIC_E_FILE;
    const double rms = std::sqrt(static_cast<double>(sumSquares / frames));
    std::memset(metrics, 0, sizeof(*metrics));
    metrics->structSize = sizeof(*metrics);
    metrics->sampleRate = sampleRate;
    metrics->channels = channels;
    metrics->analyzedFrames = frames;
    metrics->rmsDbfs = 20.0 * std::log10(std::max(rms, 1.0e-12));
    metrics->peakDbfs = 20.0 * std::log10(std::max(peak, 1.0e-12));
    metrics->dcOffset = static_cast<double>(sum / frames);
    metrics->zeroCrossingRate = frames > 1
        ? static_cast<double>(crossings) / static_cast<double>(frames - 1) : 0.0;
    return USBIP_MIC_OK;
}

extern "C" USBIP_MIC_API USBIP_MIC_HANDLE USBIP_MIC_CALL UsbipMicCreate(void)
{
    return new (std::nothrow) MicHandle();
}

extern "C" USBIP_MIC_API void USBIP_MIC_CALL UsbipMicDestroy(USBIP_MIC_HANDLE handle)
{
    delete static_cast<MicHandle*>(handle);
}

extern "C" USBIP_MIC_API int USBIP_MIC_CALL UsbipMicStart(
    USBIP_MIC_HANDLE handle, const USBIP_MIC_CONFIG* config)
{
    MicHandle* instance = static_cast<MicHandle*>(handle);
    if (instance == nullptr || !validConfig(config))
        return USBIP_MIC_E_INVALID_ARGUMENT;

    USBIP_MIC_CONFIG effective = *config;
    AudioFileInfo info;
    if ((effective.sampleRate == 0 || effective.channels == 0) &&
        !AudioFileSource::probe(effective.filePath, info))
        return USBIP_MIC_E_FILE;
    if (effective.sampleRate == 0)
        effective.sampleRate = std::clamp<uint32_t>(info.sampleRate, 8000, 96000);
    if (effective.channels == 0)
        effective.channels = std::clamp<uint32_t>(info.channels, 1, 2);
    effective.bitsPerSample = 16;
    effective.sampleRate = std::clamp<uint32_t>(effective.sampleRate, 8000, 96000);
    effective.channels = std::clamp<uint32_t>(effective.channels, 1, 2);
    effective.initialVolumePercent = std::min<uint32_t>(effective.initialVolumePercent, 100);

    std::lock_guard<std::mutex> lock(instance->mutex);
    return instance->server.start(effective);
}

extern "C" USBIP_MIC_API void USBIP_MIC_CALL UsbipMicStop(USBIP_MIC_HANDLE handle)
{
    MicHandle* instance = static_cast<MicHandle*>(handle);
    if (instance == nullptr)
        return;
    std::lock_guard<std::mutex> lock(instance->mutex);
    instance->server.stop();
}

extern "C" USBIP_MIC_API int USBIP_MIC_CALL UsbipMicGetStats(
    USBIP_MIC_HANDLE handle, USBIP_MIC_STATS* stats)
{
    MicHandle* instance = static_cast<MicHandle*>(handle);
    if (instance == nullptr || stats == nullptr ||
        stats->structSize < sizeof(USBIP_MIC_STATS))
        return USBIP_MIC_E_INVALID_ARGUMENT;
    instance->server.getStats(*stats);
    return USBIP_MIC_OK;
}

extern "C" USBIP_MIC_API const char* USBIP_MIC_CALL UsbipMicVersion(void)
{
    return "1.1.0";
}
