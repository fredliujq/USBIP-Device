#include "AudioFileSource.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/mathematics.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}

#include <algorithm>
#include <cstring>
#include <limits>
#include <new>

namespace {

std::string wideToUtf8(const std::wstring& input)
{
    if (input.empty())
        return {};
    const int length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
        input.data(), static_cast<int>(input.size()), nullptr, 0, nullptr, nullptr);
    if (length <= 0)
        return {};
    std::string output(static_cast<size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, input.data(),
        static_cast<int>(input.size()), output.data(), length, nullptr, nullptr);
    return output;
}

std::string ffmpegError(int code)
{
    char buffer[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(code, buffer, sizeof(buffer));
    return buffer;
}

void setError(std::string* error, const std::string& message)
{
    if (error != nullptr)
        *error = message;
}

} // namespace

struct AudioFileSource::Impl {
    AVFormatContext* format = nullptr;
    AVCodecContext* codec = nullptr;
    SwrContext* resampler = nullptr;
    AVPacket* packet = nullptr;
    AVFrame* frame = nullptr;
    int streamIndex = -1;
    uint32_t outputRate = 0;
    uint32_t outputChannels = 0;
    bool loop = true;
    bool draining = false;
    bool ended = false;
    std::vector<uint8_t> pending;
    size_t pendingOffset = 0;

    ~Impl()
    {
        if (frame != nullptr)
            av_frame_free(&frame);
        if (packet != nullptr)
            av_packet_free(&packet);
        if (resampler != nullptr)
            swr_free(&resampler);
        if (codec != nullptr)
            avcodec_free_context(&codec);
        if (format != nullptr)
            avformat_close_input(&format);
    }

    bool restart()
    {
        if (format == nullptr || codec == nullptr)
            return false;
        if (av_seek_frame(format, streamIndex, 0, AVSEEK_FLAG_BACKWARD) < 0 &&
            av_seek_frame(format, -1, 0, AVSEEK_FLAG_BACKWARD) < 0)
            return false;
        avcodec_flush_buffers(codec);
        swr_close(resampler);
        if (swr_init(resampler) < 0)
            return false;
        pending.clear();
        pendingOffset = 0;
        draining = false;
        ended = false;
        return true;
    }

    bool convertFrame()
    {
        if (frame == nullptr || frame->nb_samples <= 0)
            return false;
        const int inputRate = codec->sample_rate > 0 ? codec->sample_rate
                                                     : static_cast<int>(outputRate);
        const int64_t delayed = swr_get_delay(resampler, inputRate);
        const int outputSamples = static_cast<int>(av_rescale_rnd(
            delayed + frame->nb_samples, outputRate, inputRate, AV_ROUND_UP));
        if (outputSamples <= 0)
            return false;

        const size_t bytes = static_cast<size_t>(outputSamples) * outputChannels * 2u;
        pending.assign(bytes, 0);
        uint8_t* outputs[1] = {pending.data()};
        const int converted = swr_convert(resampler, outputs, outputSamples,
            const_cast<const uint8_t**>(frame->extended_data), frame->nb_samples);
        av_frame_unref(frame);
        if (converted <= 0) {
            pending.clear();
            return false;
        }
        pending.resize(static_cast<size_t>(converted) * outputChannels * 2u);
        pendingOffset = 0;
        return !pending.empty();
    }

    bool decodeNext()
    {
        if (ended)
            return false;

        for (int guard = 0; guard < 100000; ++guard) {
            int result = avcodec_receive_frame(codec, frame);
            if (result >= 0) {
                if (convertFrame())
                    return true;
                continue;
            }
            if (result != AVERROR(EAGAIN) && result != AVERROR_EOF) {
                ended = true;
                return false;
            }

            if (result == AVERROR_EOF || draining) {
                if (!loop || !restart()) {
                    ended = true;
                    return false;
                }
                continue;
            }

            bool submitted = false;
            while (!submitted) {
                result = av_read_frame(format, packet);
                if (result < 0) {
                    avcodec_send_packet(codec, nullptr);
                    draining = true;
                    submitted = true;
                    break;
                }
                if (packet->stream_index == streamIndex) {
                    result = avcodec_send_packet(codec, packet);
                    av_packet_unref(packet);
                    if (result == AVERROR(EAGAIN))
                        submitted = true;
                    else if (result < 0) {
                        ended = true;
                        return false;
                    } else {
                        submitted = true;
                    }
                } else {
                    av_packet_unref(packet);
                }
            }
        }
        ended = true;
        return false;
    }
};

AudioFileSource::AudioFileSource() = default;
AudioFileSource::~AudioFileSource()
{
    close();
}

bool AudioFileSource::probe(const std::wstring& path, AudioFileInfo& info,
                            std::string* error)
{
    info = {};
    const std::string utf8Path = wideToUtf8(path);
    if (utf8Path.empty()) {
        setError(error, "音频文件路径为空或无法转换为 UTF-8");
        return false;
    }

    AVFormatContext* format = nullptr;
    int result = avformat_open_input(&format, utf8Path.c_str(), nullptr, nullptr);
    if (result < 0) {
        setError(error, "无法打开音频文件: " + ffmpegError(result));
        return false;
    }
    result = avformat_find_stream_info(format, nullptr);
    if (result < 0) {
        setError(error, "无法读取媒体流信息: " + ffmpegError(result));
        avformat_close_input(&format);
        return false;
    }

    const int streamIndex = av_find_best_stream(format, AVMEDIA_TYPE_AUDIO,
                                                 -1, -1, nullptr, 0);
    if (streamIndex < 0) {
        setError(error, "所选文件不包含可解码的音频流");
        avformat_close_input(&format);
        return false;
    }

    const AVStream* stream = format->streams[streamIndex];
    const AVCodecParameters* parameters = stream->codecpar;
    info.sampleRate = parameters->sample_rate > 0
        ? static_cast<uint32_t>(parameters->sample_rate) : 48000u;
    info.channels = parameters->ch_layout.nb_channels > 0
        ? static_cast<uint32_t>(parameters->ch_layout.nb_channels) : 1u;
    int bits = parameters->bits_per_raw_sample;
    if (bits <= 0)
        bits = parameters->bits_per_coded_sample;
    if (bits <= 0 && parameters->format >= 0)
        bits = av_get_bytes_per_sample(static_cast<AVSampleFormat>(parameters->format)) * 8;
    info.bitsPerSample = bits > 0 ? static_cast<uint32_t>(bits) : 16u;
    info.codec = avcodec_get_name(parameters->codec_id);

    int64_t durationUs = format->duration;
    if (durationUs <= 0 && stream->duration > 0)
        durationUs = av_rescale_q(stream->duration, stream->time_base,
                                  AVRational{1, AV_TIME_BASE});
    if (durationUs > 0)
        info.durationMs = static_cast<uint64_t>(durationUs / 1000);

    avformat_close_input(&format);
    return true;
}

bool AudioFileSource::open(const std::wstring& path, uint32_t outputRate,
                           uint32_t outputChannels, bool loop,
                           std::string* error)
{
    close();
    if (outputRate < 8000 || outputRate > 96000 ||
        outputChannels < 1 || outputChannels > 2) {
        setError(error, "输出音频参数超出支持范围");
        return false;
    }

    const std::string utf8Path = wideToUtf8(path);
    if (utf8Path.empty()) {
        setError(error, "音频文件路径为空或无法转换为 UTF-8");
        return false;
    }

    Impl* impl = new (std::nothrow) Impl();
    if (impl == nullptr) {
        setError(error, "内存分配失败");
        return false;
    }

    int result = avformat_open_input(&impl->format, utf8Path.c_str(), nullptr, nullptr);
    if (result < 0) {
        setError(error, "无法打开音频文件: " + ffmpegError(result));
        delete impl;
        return false;
    }
    result = avformat_find_stream_info(impl->format, nullptr);
    if (result < 0) {
        setError(error, "无法读取媒体流信息: " + ffmpegError(result));
        delete impl;
        return false;
    }

    const AVCodec* decoder = nullptr;
    impl->streamIndex = av_find_best_stream(impl->format, AVMEDIA_TYPE_AUDIO,
                                             -1, -1, &decoder, 0);
    if (impl->streamIndex < 0 || decoder == nullptr) {
        setError(error, "所选文件不包含可解码的音频流");
        delete impl;
        return false;
    }

    impl->codec = avcodec_alloc_context3(decoder);
    impl->packet = av_packet_alloc();
    impl->frame = av_frame_alloc();
    if (impl->codec == nullptr || impl->packet == nullptr || impl->frame == nullptr) {
        setError(error, "FFmpeg 解码器内存分配失败");
        delete impl;
        return false;
    }

    result = avcodec_parameters_to_context(
        impl->codec, impl->format->streams[impl->streamIndex]->codecpar);
    if (result >= 0)
        result = avcodec_open2(impl->codec, decoder, nullptr);
    if (result < 0) {
        setError(error, "无法初始化音频解码器: " + ffmpegError(result));
        delete impl;
        return false;
    }

    AVChannelLayout outputLayout{};
    av_channel_layout_default(&outputLayout, static_cast<int>(outputChannels));
    result = swr_alloc_set_opts2(&impl->resampler, &outputLayout, AV_SAMPLE_FMT_S16,
        static_cast<int>(outputRate), &impl->codec->ch_layout,
        impl->codec->sample_fmt, impl->codec->sample_rate, 0, nullptr);
    av_channel_layout_uninit(&outputLayout);
    if (result >= 0)
        result = swr_init(impl->resampler);
    if (result < 0) {
        setError(error, "无法初始化音频重采样器: " + ffmpegError(result));
        delete impl;
        return false;
    }

    impl->outputRate = outputRate;
    impl->outputChannels = outputChannels;
    impl->loop = loop;
    m_impl = impl;
    return true;
}

void AudioFileSource::close()
{
    delete m_impl;
    m_impl = nullptr;
}

bool AudioFileSource::rewind()
{
    return m_impl != nullptr && m_impl->restart();
}

size_t AudioFileSource::read(uint8_t* destination, size_t bytes)
{
    if (m_impl == nullptr || destination == nullptr || bytes == 0)
        return 0;

    size_t written = 0;
    while (written < bytes) {
        if (m_impl->pendingOffset >= m_impl->pending.size()) {
            m_impl->pending.clear();
            m_impl->pendingOffset = 0;
            if (!m_impl->decodeNext())
                break;
        }
        const size_t available = m_impl->pending.size() - m_impl->pendingOffset;
        const size_t count = std::min(available, bytes - written);
        std::memcpy(destination + written,
                    m_impl->pending.data() + m_impl->pendingOffset, count);
        m_impl->pendingOffset += count;
        written += count;
    }
    return written;
}

bool AudioFileSource::isOpen() const
{
    return m_impl != nullptr;
}
