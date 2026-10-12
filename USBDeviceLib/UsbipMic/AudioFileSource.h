#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct AudioFileInfo {
    uint32_t sampleRate = 0;
    uint32_t channels = 0;
    uint32_t bitsPerSample = 0;
    uint64_t durationMs = 0;
    std::string codec;
};

class AudioFileSource {
public:
    AudioFileSource();
    ~AudioFileSource();
    AudioFileSource(const AudioFileSource&) = delete;
    AudioFileSource& operator=(const AudioFileSource&) = delete;

    static bool probe(const std::wstring& path, AudioFileInfo& info,
                      std::string* error = nullptr);
    bool open(const std::wstring& path, uint32_t outputRate,
              uint32_t outputChannels, bool loop, std::string* error = nullptr);
    void close();
    bool rewind();
    size_t read(uint8_t* destination, size_t bytes);
    bool isOpen() const;

private:
    struct Impl;
    Impl* m_impl = nullptr;
};
