//
//  frame_source.cpp
//  MediaCommon - frame_source.h 的 C 接口实现（转调统一媒体管线 MediaPipeline）
//
//  原先这里自带一份完整的帧源实现；本地（Camera）与网络（Usbip）现已共用
//  MediaPipeline，本文件只做 C 接口到 C++ 类的薄封装，不再重复实现。
//

#include "frame_source.h"
#include "MediaPipeline.h"

#include <string>
#include <vector>

extern "C" {

frame_source_t* frame_source_open(const char* path, int w, int h, int fps,
                                  const char* format, int mjpegQuality)
{
    if (!path || !path[0])
        return nullptr;                 // 无视频文件则失败，由调用方回退彩条
    const char* one[1] = { path };
    return frame_source_open_playlist(one, 1, w, h, fps, format, mjpegQuality);
}

frame_source_t* frame_source_open_playlist(const char* const* paths, int count,
                                           int w, int h, int fps,
                                           const char* format, int mjpegQuality)
{
    if (paths == nullptr || count <= 0)
        return nullptr;                 // 无视频文件则失败，由调用方回退彩条

    MediaPipeline::Config cfg;
    cfg.width        = w;
    cfg.height       = h;
    cfg.fps          = fps;
    cfg.format       = format ? format : "yuy2";
    cfg.mjpegQuality = mjpegQuality;   // 0 = 库内按分辨率自动分档
    cfg.videoPaths.reserve((size_t)count);
    for (int i = 0; i < count; ++i) {
        if (paths[i] != nullptr && paths[i][0] != '\0')
            cfg.videoPaths.emplace_back(paths[i]);
    }
    if (cfg.videoPaths.empty())
        return nullptr;
    cfg.videoPath = cfg.videoPaths.front();   // 兼容字段：取列表首项

    MediaPipeline* p = new MediaPipeline(cfg);
    if (!p->open()) {
        delete p;
        return nullptr;
    }
    return reinterpret_cast<frame_source_t*>(p);
}

void frame_source_set_playlist(frame_source_t* src, const char* const* paths, int count)
{
    if (!src)
        return;
    std::vector<std::string> v;
    if (paths != nullptr && count > 0) {
        v.reserve((size_t)count);
        for (int i = 0; i < count; ++i) {
            if (paths[i] != nullptr && paths[i][0] != '\0')
                v.emplace_back(paths[i]);
        }
    }
    reinterpret_cast<MediaPipeline*>(src)->setPlaylist(std::move(v));
}

size_t frame_source_get(frame_source_t* src, uint8_t* buf, int cap)
{
    return src ? reinterpret_cast<MediaPipeline*>(src)->get(buf, cap) : 0;
}

size_t frame_source_read_next(frame_source_t* src, uint8_t* buf, int cap, int* outIsKey)
{
    if (!src)
        return 0;
    bool key = false;
    const size_t n = reinterpret_cast<MediaPipeline*>(src)->readNext(buf, (size_t)cap, &key);
    if (outIsKey)
        *outIsKey = key ? 1 : 0;
    return n;
}

void frame_source_close(frame_source_t* src)
{
    delete reinterpret_cast<MediaPipeline*>(src);
}

void frame_source_colorinfo(const frame_source_t* src,
                            int* colorRange, int* colorSpace,
                            int* colorPrimaries, int* colorTrc)
{
    if (colorRange)     *colorRange     = -1;
    if (colorSpace)     *colorSpace     = -1;
    if (colorPrimaries) *colorPrimaries = -1;
    if (colorTrc)       *colorTrc       = -1;
    if (!src)
        return;
    reinterpret_cast<const MediaPipeline*>(src)->colorinfo(
        colorRange, colorSpace, colorPrimaries, colorTrc);
}

// 日志出口转发给统一管线：Camera 侧在 VCamCameraOpenSource 里注入 vcam_log，
// 帧源/解码/编码的失败照旧进宿主日志并推给 UI。
frame_source_t* frame_source_open_playlist_audio(const char* const* paths, int count,
                                                 int w, int h, int fps,
                                                 const char* format, int mjpegQuality,
                                                 int audioRate, int audioChannels)
{
    if (paths == nullptr || count <= 0)
        return nullptr;
    MediaPipeline::Config cfg;
    cfg.width        = w;
    cfg.height       = h;
    cfg.fps          = fps;
    cfg.format       = format ? format : "yuy2";
    cfg.mjpegQuality = mjpegQuality;
    cfg.videoPaths.reserve((size_t)count);
    for (int i = 0; i < count; ++i) {
        if (paths[i] != nullptr && paths[i][0] != '\0')
            cfg.videoPaths.emplace_back(paths[i]);
    }
    if (cfg.videoPaths.empty())
        return nullptr;
    cfg.videoPath     = cfg.videoPaths.front();
    cfg.audioRate     = audioRate > 0 ? audioRate : 0;      // <=0 = 不启用音频
    cfg.audioChannels = audioChannels > 0 ? audioChannels : 2;

    MediaPipeline* p = new MediaPipeline(cfg);
    if (!p->open()) {
        delete p;
        return nullptr;
    }
    return reinterpret_cast<frame_source_t*>(p);
}

size_t frame_source_read_audio(frame_source_t* src, uint8_t* dst, int bytes)
{
    if (!src || !dst || bytes <= 0)
        return 0;
    return reinterpret_cast<MediaPipeline*>(src)->readAudio(dst, (size_t)bytes);
}

void frame_source_set_log_sink(void (*cb)(const char*, void*), void* ctx)
{
    media_pipeline_set_default_log_sink(cb, ctx);
}

} // extern "C"
