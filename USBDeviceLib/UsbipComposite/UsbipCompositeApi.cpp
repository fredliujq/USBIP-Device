/* UsbipCompositeApi.cpp —— USB/IP 复合设备的 C 接口实现
 * 接口定义见 SDK\Include\usbip_composite.h。 */
#include "UsbipCompositeServer.h"

#include "../SDK/Include/usbip_composite.h"

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
}

#include <cstring>
#include <string>

namespace {

std::string wideToUtf8(const wchar_t* input)
{
    if (input == nullptr || input[0] == L'\0')
        return {};
    const int count = WideCharToMultiByte(CP_UTF8, 0, input, -1, nullptr, 0,
                                          nullptr, nullptr);
    if (count <= 1)
        return {};
    std::string output(static_cast<size_t>(count), '\0');
    WideCharToMultiByte(CP_UTF8, 0, input, -1, output.data(), count,
                        nullptr, nullptr);
    output.pop_back();
    return output;
}

void copyCodecName(char* destination, size_t capacity, const char* name)
{
    if (capacity == 0)
        return;
    std::memset(destination, 0, capacity);
    if (name == nullptr)
        return;
    std::strncpy(destination, name, capacity - 1);
}

} // namespace

extern "C" {

int UsbipCompProbeFile(const wchar_t* filePath, USBIP_COMP_FILE_INFO* info)
{
    if (filePath == nullptr || info == nullptr)
        return USBIP_COMP_E_INVALID_ARGUMENT;
    std::memset(info, 0, sizeof(*info));
    info->structSize = sizeof(*info);

    const std::string path = wideToUtf8(filePath);
    if (path.empty())
        return USBIP_COMP_E_FILE;

    AVFormatContext* format = nullptr;
    if (avformat_open_input(&format, path.c_str(), nullptr, nullptr) != 0)
        return USBIP_COMP_E_FILE;
    if (avformat_find_stream_info(format, nullptr) < 0) {
        avformat_close_input(&format);
        return USBIP_COMP_E_FILE;
    }

    const int videoIndex = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO,
                                               -1, -1, nullptr, 0);
    if (videoIndex >= 0) {
        AVStream* stream = format->streams[videoIndex];
        info->hasVideo = 1;
        info->width = stream->codecpar->width;
        info->height = stream->codecpar->height;
        AVRational frameRate = stream->avg_frame_rate;
        if (frameRate.num <= 0 || frameRate.den <= 0)
            frameRate = stream->r_frame_rate;
        if (frameRate.num > 0 && frameRate.den > 0)
            info->fps = static_cast<int>(llround(static_cast<double>(
                frameRate.num) / static_cast<double>(frameRate.den)));
        const AVCodecDescriptor* descriptor =
            avcodec_descriptor_get(stream->codecpar->codec_id);
        copyCodecName(info->videoCodec, sizeof(info->videoCodec),
                      descriptor != nullptr ? descriptor->name : nullptr);
    }

    const int audioIndex = av_find_best_stream(format, AVMEDIA_TYPE_AUDIO,
                                               -1, -1, nullptr, 0);
    if (audioIndex >= 0) {
        AVStream* stream = format->streams[audioIndex];
        info->hasAudio = 1;
        info->sampleRate = stream->codecpar->sample_rate;
        info->channels = stream->codecpar->ch_layout.nb_channels;
        const AVCodecDescriptor* descriptor =
            avcodec_descriptor_get(stream->codecpar->codec_id);
        copyCodecName(info->audioCodec, sizeof(info->audioCodec),
                      descriptor != nullptr ? descriptor->name : nullptr);
    }

    if (format->duration > 0)
        info->durationMs = static_cast<uint64_t>(format->duration / (AV_TIME_BASE / 1000));

    avformat_close_input(&format);
    return (info->hasVideo || info->hasAudio) ? USBIP_COMP_OK
                                              : USBIP_COMP_E_FILE;
}

USBIP_COMP_HANDLE UsbipCompCreate(void)
{
    return new UsbipCompositeServer();
}

void UsbipCompDestroy(USBIP_COMP_HANDLE handle)
{
    delete static_cast<UsbipCompositeServer*>(handle);
}

int UsbipCompStart(USBIP_COMP_HANDLE handle, const USBIP_COMP_CONFIG* config)
{
    if (handle == nullptr || config == nullptr)
        return USBIP_COMP_E_INVALID_ARGUMENT;
    return static_cast<UsbipCompositeServer*>(handle)->start(*config);
}

void UsbipCompStop(USBIP_COMP_HANDLE handle)
{
    if (handle == nullptr)
        return;
    static_cast<UsbipCompositeServer*>(handle)->stop();
}

int UsbipCompGetStats(USBIP_COMP_HANDLE handle, USBIP_COMP_STATS* stats)
{
    if (handle == nullptr || stats == nullptr)
        return USBIP_COMP_E_INVALID_ARGUMENT;
    static_cast<UsbipCompositeServer*>(handle)->getStats(*stats);
    return USBIP_COMP_OK;
}

const char* UsbipCompVersion(void)
{
    return "usbip-composite 1.0 (UVC + UAC, single composite device)";
}

} // extern "C"
