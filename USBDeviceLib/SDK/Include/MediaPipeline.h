#pragma once
// MediaPipeline.h - 本地(Camera)与网络(Usbip)共用的统一媒体管线
// 与 frame_source.cpp 的关系：本类是网络侧(Usbip)需要的 C++ 推送式接口，
// 同时保留本地侧(拉取式)能力。两者最终会合并为一份实现；当前为过渡期，
// 新增本文件不改动 frame_source.cpp 与任何已有调用方。
//
// 两种用法：
//   拉取式：open() -> get() / readNext() -> close()   （本地 camera 路径）
//   推送式：start(onFrame) / setPauseCheck() -> stop() （网络 usbip 路径）
// videoPath 非空走 VideoDecoder，为空输出测试图案
// 格式 yuy2 / mjpeg / h264（直通仅拉取式，同步读不吞帧）
//
// 日志由宿主注入（实例级 Config::logSink 优先，其次进程级默认），
// 不依赖 vcam_log，也不依赖宿主的 Log.h。

#include <cstdint>
#include <cstddef>
#include <string>
#include <functional>
#include <atomic>
#include <thread>
#include <mutex>
#include <vector>
#include <memory>

#include "VideoDecoder.h"
#include "MjpegEncoder.h"

typedef void (*MediaPipelineLogSink)(const char* msgUtf8, void* ctx);

// 进程级默认日志出口（实例级 Config::logSink 未设置时用它）
void media_pipeline_set_default_log_sink(MediaPipelineLogSink cb, void* ctx);

class MediaPipeline {
public:
    struct Config {
        int         width  = 640;
        int         height = 480;
        int         fps    = 30;
        std::string format = "yuy2";
        std::string videoPath;
        // 播放列表：按数组顺序播放，最后一个播完回到第一个（循环）。
        // 非空时以它为准（videoPath 被忽略）；单个元素等价于 videoPath。
        // 两者都空 = 没有视频源（输出测试图案）。
        std::vector<std::string> videoPaths;
        int         mjpegQuality = 95;
        // ---- 音频（可选，2026-10-01）----
        // >0 时，VideoDecoder 会在【同一个容器/同一个读取循环】里顺带解出音频流，
        // 经 readAudio() 供虚拟麦克风取用 —— 音视频同源，天然同步。
        int         audioRate     = 0;   // 0 = 不启用音频
        int         audioChannels = 0;   // 1 单声道 / 2 立体声
        MediaPipelineLogSink logSink    = nullptr;
        void*                logSinkCtx = nullptr;
    };

    explicit MediaPipeline(Config cfg = {});
    ~MediaPipeline();
    MediaPipeline(const MediaPipeline&) = delete;
    MediaPipeline& operator=(const MediaPipeline&) = delete;

    const Config& config() const { return m_cfg; }
    bool started() const { return m_started.load(); }

    // ---- 拉取式 ----
    bool open();
    void close();
    size_t get(uint8_t* out, int cap);
    size_t readNext(uint8_t* out, size_t cap, bool* key);
    void colorinfo(int* range, int* space, int* primaries, int* trc) const;

    // ---- 音频（与视频同一个解码循环产出）----
    // 取音频 PCM（S16 交错）。返回写入字节数；0 = 未启用音频 / 文件无音轨。
    size_t readAudio(uint8_t* dst, size_t bytes);
    bool   hasAudio() const;

    // ---- 推送式 ----
    bool start(std::function<void(const uint8_t*, size_t)> onFrame);
    void stop();
    void setPauseCheck(std::function<bool()> pauseCheck) { m_pauseCheck = std::move(pauseCheck); }

    // ---- 播放列表（运行期热替换）----
    // 线程安全。不打断当前正在播的文件：从"下一个文件"开始按新列表走
    // （播完当前文件时才会去读新列表），所以这个调用是很轻的、不会停顿推流。
    // 传空列表 = 取消视频源（按调用方的彩条/黑屏策略处理）。
    void setPlaylist(std::vector<std::string> paths);

    // 单帧 MJPEG 编码（供测试/外部使用，非流式路径）
    size_t encodeJpeg(const uint8_t* yuy2, uint8_t* out, size_t outCap);

private:
    void run();
    void renderTestPattern(uint8_t* dst, uint64_t frameIdx);
    void openSource();
    void closeSource();

    // ---- 播放列表内部实现 ----
    // 由 Config 初始化播放列表（open() 里调用一次）
    void rebuildPaths();
    // 当前应播的文件；没有视频源时返回空串
    std::string currentPath();
    // 用 path 打开解码器并备好缓冲 / 缩放器 / MJPEG 编码器（含直通条件校验）。
    // 只管"有视频文件"这一路，失败返回 false（不改动已有状态）。
    bool openFileSource(const std::string& path);
    // 切到播放列表的下一个文件（会重新打开解码器）。返回 false = 列表为空或
    // 所有候选都打不开。调用方在返回 false 时应保持无帧，不要合成假画面。
    bool useNextFile();
    // 实际使用的 MJPEG 质量：配置 >0 时用配置值，否则按分辨率自动分档
    int effectiveMjpegQuality() const;
    void logLine(const char* fmt, ...);

    Config m_cfg;
    std::atomic<bool> m_started{false};
    std::atomic<bool> m_run{false};
    std::atomic<bool> m_hasFrame{false};

    // 播放列表（m_pathMx 保护：推流线程读，setPlaylist 从 IPC 线程写）
    std::vector<std::string> m_paths;
    size_t                   m_pathIdx = 0;
    std::mutex               m_pathMx;
    // 是否配置了视频文件。配了文件但暂时没有可用解码器（正在换文件 / 文件坏了）
    // 时【不】输出测试图案 —— 与源引擎"配了文件就不合成假画面"的策略一致。
    std::atomic<bool> m_hasVideoCfg{false};
    std::thread m_thread;
    std::function<void(const uint8_t*, size_t)> m_onFrame;
    std::function<bool()> m_pauseCheck;
    std::mutex m_mutex;
    std::vector<uint8_t> m_outBuf;
    std::unique_ptr<VideoDecoder> m_dec;
    std::unique_ptr<MjpegEncoder> m_enc;
    struct SwsContext* m_sws = nullptr;
    struct SwsContext* m_swsNv12 = nullptr;   // NV12 缩放（源分辨率 != 目标分辨率时）
    std::vector<uint8_t> m_frame;
    std::vector<uint8_t> m_scaled;
    std::vector<uint8_t> m_jpeg;
    int  m_decW = 0, m_decH = 0;
    int  m_outW = 0, m_outH = 0;
    bool m_scaleDown = false;
    bool m_mjpeg = false;
    bool m_passthrough = false;
    bool m_nv12 = false;          // 输出 NV12（半平面 4:2:0），Config::format="nv12"
    bool m_sync = false;
    uint64_t m_patternIdx = 0;
    long m_decFail = 0;
    long m_encFail = 0;
    size_t m_audioDiagCalls = 0;   // 音频诊断节流计数（约 1000 次 ≈ 1 秒）
};
