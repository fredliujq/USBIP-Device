#include "MediaPipeline.h"
#include "colorbar.h"      // 动态彩条（与本地路径共用一份实现）

extern "C" {
#include <libswscale/swscale.h>
}

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <algorithm>

#ifdef _DEBUG
#include <windows.h>
#endif

namespace {
MediaPipelineLogSink g_defaultSink = nullptr;
void*                g_defaultCtx  = nullptr;
}

void media_pipeline_set_default_log_sink(MediaPipelineLogSink cb, void* ctx)
{
    g_defaultSink = cb;
    g_defaultCtx  = ctx;
}

MediaPipeline::MediaPipeline(Config cfg) : m_cfg(std::move(cfg))
{
    if (m_cfg.width  <= 0) m_cfg.width  = 640;
    if (m_cfg.height <= 0) m_cfg.height = 480;
    if (m_cfg.fps    <= 0) m_cfg.fps    = 30;
    m_cfg.width &= ~1;                 // YUY2 4:2:2 要求偶数宽
    m_outW = m_cfg.width;
    m_outH = m_cfg.height;
    m_mjpeg       = (m_cfg.format == "mjpeg");
    m_passthrough = (m_cfg.format == "h264" || m_cfg.format == "h265");
    m_nv12        = (m_cfg.format == "nv12");

    // 【必须在构造时就建好播放列表】：推送式（网络路径）走 start() 而不经过 open()，
    // 而 rebuildPaths() 原来只在 open() 里调用 —— 于是网络摄像头的 m_paths 一直是
    // 空的（m_hasVideoCfg=false），配了视频文件也只出彩条。构造时建好，两种用法
    // （拉取式 open() / 推送式 start()）就都有一份正确的列表（open() 里再调一次
    // 也无副作用：它只是按 m_cfg 重建，并把下标复位）。
    rebuildPaths();
}

MediaPipeline::~MediaPipeline()
{
    close();
}

bool MediaPipeline::open()
{
    close();
    rebuildPaths();

    const std::string path = currentPath();
    if (!path.empty()) {
        // 打开播放列表的第一个文件：解码器 + 缓冲 / 缩放器 / MJPEG 编码器，
        // 并做 H.264 直通条件校验（不合格就返回 false，由调用方回退）
        if (!openFileSource(path))
            return false;
        if (m_mjpeg && !m_enc) {
            logLine("MJPEG 编码器初始化失败 %dx%d q=%d", m_outW, m_outH, effectiveMjpegQuality());
            return false;
        }
    } else if (m_passthrough) {
        return false;                  // 直通必须有真实视频源
    }

    m_scaleDown = (m_dec && m_decW > 0 && m_decH > 0 &&
                   (m_decW != m_outW || m_decH != m_outH));
    // 原始帧缓冲：YUY2 按 2 字节/像素，NV12 按 1.5 字节/像素
    const size_t rawFrameBytes = m_nv12 ? ((size_t)m_outW * m_outH * 3 / 2)
                                        : ((size_t)m_outW * m_outH * 2);
    if (m_frame.empty()) {
        const size_t decW = (size_t)(m_decW > 0 ? m_decW : m_outW);
        const size_t decH = (size_t)(m_decH > 0 ? m_decH : m_outH);
        m_frame.assign(m_nv12 ? (decW * decH * 3 / 2) : (decW * decH * 2), 0);
    }
    if (m_scaled.empty())
        m_scaled.assign(rawFrameBytes, 0);

    // 无视频文件时（测试图案路径）在这里建 MJPEG 编码器；有文件时 openFileSource 已建
    if (m_mjpeg && !m_enc) {
        m_jpeg.assign(rawFrameBytes + 65536, 0);
        m_enc = std::make_unique<MjpegEncoder>();
        if (!m_enc->open(m_outW, m_outH, effectiveMjpegQuality())) {
            logLine("MJPEG 编码器初始化失败 %dx%d q=%d", m_outW, m_outH, effectiveMjpegQuality());
            m_enc.reset();
            return false;
        }
    }

    m_hasFrame.store(false);
    // 直通走同步读：由 PushFrame 的节奏驱动源读取，不吞帧（吞帧会断 P 帧参考链）
    m_sync = m_passthrough;
    if (!m_sync) {
        m_run.store(true);
        m_thread = std::thread(&MediaPipeline::run, this);
    }
    m_started.store(true);
    return true;
}

void MediaPipeline::close()
{
    if (m_thread.joinable()) {
        m_run.store(false);
        m_thread.join();
    }
    if (m_sws) { sws_freeContext(m_sws); m_sws = nullptr; }
    if (m_swsNv12) { sws_freeContext(m_swsNv12); m_swsNv12 = nullptr; }
    m_enc.reset();
    m_dec.reset();
    m_frame.clear();
    m_scaled.clear();
    m_jpeg.clear();
    m_hasFrame.store(false);
    m_started.store(false);
    m_sync = false;
}

// MJPEG 质量兜底：未配置（<=0）时按分辨率分档，分辨率越大越保守。
//
// 原因：USB 等时传输一个 URB 约 128 pkt × 3072B ≈ 384KB，4K 画面在高画质下
// 单帧可能超出，就必须分片（部分主机处理不好会花屏/丢帧）。而小分辨率远小于
// 该上限，没必要跟着降质 —— 原网络路径不分分辨率一律 50，白白牺牲了小分辨率
// 的画质。分档后可以按需要再在配置里显式覆盖。
int MediaPipeline::effectiveMjpegQuality() const
{
    if (m_cfg.mjpegQuality > 0)
        return m_cfg.mjpegQuality;

    const long long px = (long long)m_outW * (long long)m_outH;
    if (px <= 1280LL * 720)  return 90;   // ≤720p
    if (px <= 1920LL * 1080) return 75;   // 1080p
    if (px <= 2560LL * 1440) return 65;   // 1440p
    return 50;                            // 4K 及以上
}

size_t MediaPipeline::get(uint8_t* out, int cap)
{
    // 直通（同步）模式下转发 readNext：调用方每次拿到"下一帧"而非"最新帧"，同样不吞帧
    if (m_sync)
        return readNext(out, (size_t)cap, nullptr);
    if (!m_hasFrame.load())
        return 0;
    std::lock_guard<std::mutex> lk(m_mutex);
    if (!m_outBuf.empty() && (int)m_outBuf.size() <= cap) {
        memcpy(out, m_outBuf.data(), m_outBuf.size());
        return m_outBuf.size();
    }
    return 0;
}

// 音频：与视频同一个解码循环产出（见 MediaPipeline.h）
size_t MediaPipeline::readAudio(uint8_t* dst, size_t bytes)
{
    if (!m_dec || !dst || bytes == 0)
        return 0;
    const size_t n = m_dec->readAudio(dst, bytes);
    // 音频链路诊断（约每秒一条）：缓冲水位 / 欠载次数 / 喂料 EOF / 起始偏移。
    // 用于定位"声音落后 / 顿挫"——数据说话，不猜。
    if (++m_audioDiagCalls >= 1000) {
        m_audioDiagCalls = 0;
        size_t buffered = 0, starved = 0;
        bool eof = false;
        long long off = 0;
        if (m_dec->audioDiag(&buffered, &starved, &eof, &off)) {
            const size_t bps = (size_t)m_cfg.audioRate * (size_t)m_cfg.audioChannels * 2u;
            logLine("[VDecAudio] 缓冲 %lldms 欠载 %zu 次 feedEof %d 起始偏移 %lldms",
                    bps ? (long long)buffered * 1000 / (long long)bps : -1,
                    starved, eof ? 1 : 0, off / 1000);
        }
    }
    return n;
}

bool MediaPipeline::hasAudio() const
{
    return m_dec != nullptr && m_dec->hasAudio();
}

size_t MediaPipeline::readNext(uint8_t* out, size_t cap, bool* key)
{
    if (!m_sync || !m_dec)
        return 0;
    m_dec->audioFeedIfLow();   // 视频线程顺手补音频缓冲（见 VideoDecoder 注释）
    bool k = false;
    size_t n = m_dec->readCompressedFrame(out, cap, &k);
    if (n == 0 && m_dec->takeEof()) {
        // 播放列表：当前文件播完，切到下一个再取一次。
        // 直通要求新文件同为 H.264 且分辨率一致 —— openFileSource 会校验，
        // 不合格的文件被跳过（宁可短暂无帧，也不推解不了的码流）。
        if (useNextFile() && m_dec) {
            // 换文件后最好从关键帧接上（新文件首帧通常就是 IDR：它自带 SPS/PPS）。
            // 最多往后找 60 帧，还没找到就直接用当前帧 —— 宁可短暂花屏，
            // 也不能长时间不出帧。
            n = m_dec->readCompressedFrame(out, cap, &k);
            for (int i = 0; i < 60 && n != 0 && !k; ++i)
                n = m_dec->readCompressedFrame(out, cap, &k);
        }
    }
    if (key)
        *key = k;
    return n;
}

void MediaPipeline::colorinfo(int* range, int* space, int* primaries, int* trc) const
{
    if (range)     *range     = m_dec ? m_dec->colorRange()     : -1;
    if (space)     *space     = m_dec ? m_dec->colorSpace()     : -1;
    if (primaries) *primaries = m_dec ? m_dec->colorPrimaries() : -1;
    if (trc)       *trc       = m_dec ? m_dec->colorTrc()       : -1;
}

bool MediaPipeline::start(std::function<void(const uint8_t*, size_t)> onFrame)
{
    if (m_started.load())
        return true;
    if (!onFrame)
        return false;
    m_onFrame     = std::move(onFrame);
    m_mjpeg       = (m_cfg.format == "mjpeg");
    m_passthrough = false;             // 推送式不支持直通
    m_sync        = false;
    m_run.store(true);
    m_thread = std::thread(&MediaPipeline::run, this);
    m_started.store(true);
    return true;
}

void MediaPipeline::stop()
{
    close();
}

size_t MediaPipeline::encodeJpeg(const uint8_t* yuy2, uint8_t* out, size_t outCap)
{
    MjpegEncoder enc;
    if (!enc.open(m_outW, m_outH, 95))
        return 0;
    return enc.encode(yuy2, out, outCap);
}

void MediaPipeline::openSource()
{
    if (m_dec)
        return;

    const std::string path = currentPath();
    if (path.empty()) {
        // 无视频文件：测试图案。按目标分辨率备好缓冲与 MJPEG 编码器
        const size_t need = (size_t)m_outW * m_outH * 2;
        if (m_frame.size() < need)
            m_frame.assign(need, 0);
        if (m_mjpeg && !m_enc) {
            m_enc = std::make_unique<MjpegEncoder>();
            if (!m_enc->open(m_outW, m_outH, effectiveMjpegQuality()))
                m_enc.reset();
            if (m_enc)
                m_jpeg.assign(need + 65536, 0);
        }
        return;
    }

    // 有视频文件：打开当前文件（失败就保持无帧，由调用方决定重试/切下一个文件）
    if (!openFileSource(path))
        logLine("无法打开视频文件: %s", path.c_str());
}

// ---------------------------------------------------------------------------
// 播放列表
// ---------------------------------------------------------------------------

void MediaPipeline::rebuildPaths()
{
    std::vector<std::string> v;
    if (!m_cfg.videoPaths.empty()) {
        v.reserve(m_cfg.videoPaths.size());
        for (const auto& p : m_cfg.videoPaths)
            if (!p.empty()) v.push_back(p);
    } else if (!m_cfg.videoPath.empty()) {
        v.push_back(m_cfg.videoPath);
    }

    std::lock_guard<std::mutex> lk(m_pathMx);
    m_paths       = std::move(v);
    m_pathIdx     = 0;
    m_hasVideoCfg = !m_paths.empty();
}

std::string MediaPipeline::currentPath()
{
    std::lock_guard<std::mutex> lk(m_pathMx);
    if (m_paths.empty())
        return {};
    if (m_pathIdx >= m_paths.size())
        m_pathIdx = 0;
    return m_paths[m_pathIdx];
}

void MediaPipeline::setPlaylist(std::vector<std::string> paths)
{
    std::vector<std::string> v;
    v.reserve(paths.size());
    for (auto& p : paths)
        if (!p.empty()) v.push_back(std::move(p));

    std::lock_guard<std::mutex> lk(m_pathMx);
    m_paths       = std::move(v);
    m_pathIdx     = m_paths.empty() ? 0 : (m_pathIdx % m_paths.size());
    m_hasVideoCfg = !m_paths.empty();
    // 注意：不打断当前正在播的文件 —— 解码器仍开着旧文件，播到末尾时才会
    // 去读新的 m_paths（见 useNextFile）。所以这里不会造成推流停顿。
}

bool MediaPipeline::openFileSource(const std::string& path)
{
    auto d = std::make_unique<VideoDecoder>();
    // 音频（可选）：同一个解码循环顺带解音频 —— 必须在 open() 之前设置
    if (m_cfg.audioRate > 0)
        d->enableAudio(m_cfg.audioRate, m_cfg.audioChannels);
    if (!d->open(path)) {
        logLine("无法打开视频文件: %s", path.c_str());
        return false;
    }

    const int dw = d->width();
    const int dh = d->height();

    if (m_passthrough) {
        // h264 直通要求源是 H.264；h265 直通要求源是 HEVC。两者都不经编码器，
        // 编码不匹配就只能跳过该文件（宁可无帧，也不推解不了的码流）。
        const std::string wantCodec = (m_cfg.format == "h265") ? "hevc" : "h264";
        if (d->codecName() != wantCodec) {
            logLine("直通失败: 源编码为 %s (需 %s), 该文件被跳过",
                    d->codecName().c_str(), wantCodec.c_str());
            return false;
        }
        if (dw != m_outW || dh != m_outH) {
            logLine("直通失败: 源分辨率 %dx%d != 目标 %dx%d, 该文件被跳过",
                    dw, dh, m_outW, m_outH);
            return false;
        }
    }

    // 【总是】让解码器在文件末尾返回 0，不要它自己 seek 回 0 —— 包括列表里只有
    // 一个文件时。原因：回绕交给 useNextFile() 统一处理（下标 +1 再取模，单个文件
    // 就是重新打开同一个文件），如果这里按"只有一个文件"就让它自己回绕，那这个
    // 解码器就永远不会上报 EOF；而播放列表是可以在运行期从 1 个变成多个的
    // （界面双击加文件），那时正在播的这个文件读完也不会切换，表现为"新加的文件
    // 一直不播"。回绕改由上层做，两条路径（单文件循环 / 多文件轮播）就统一了。
    d->setFileLoop(false);

    m_dec  = std::move(d);
    m_decW = dw;
    m_decH = dh;
    m_scaleDown = (m_decW > 0 && m_decH > 0 && (m_decW != m_outW || m_decH != m_outH));

    {
        const size_t decW = (size_t)(m_decW > 0 ? m_decW : m_outW);
        const size_t decH = (size_t)(m_decH > 0 ? m_decH : m_outH);
        m_frame.assign(m_nv12 ? (decW * decH * 3 / 2) : (decW * decH * 2), 0);
    }
    m_scaled.assign(m_nv12 ? ((size_t)m_outW * m_outH * 3 / 2)
                           : ((size_t)m_outW * m_outH * 2), 0);
    m_jpeg.assign((size_t)m_outW * m_outH * 2 + 65536, 0);

    if (m_scaleDown) {
        if (m_nv12)
            m_swsNv12 = sws_getContext(m_decW, m_decH, AV_PIX_FMT_NV12,
                                       m_outW, m_outH, AV_PIX_FMT_NV12,
                                       SWS_BILINEAR, nullptr, nullptr, nullptr);
        else
            m_sws = sws_getContext(m_decW, m_decH, AV_PIX_FMT_YUYV422,
                                   m_outW, m_outH, AV_PIX_FMT_YUYV422,
                                   SWS_BILINEAR, nullptr, nullptr, nullptr);
    }
    if (m_mjpeg) {
        m_enc = std::make_unique<MjpegEncoder>();
        if (!m_enc->open(m_outW, m_outH, effectiveMjpegQuality()))
            m_enc.reset();
    }
    return true;
}

bool MediaPipeline::useNextFile()
{
    size_t count = 0;
    {
        std::lock_guard<std::mutex> lk(m_pathMx);
        count = m_paths.size();
    }
    if (count == 0)
        return false;

    // 最多试满一圈：列表里的文件可能被删/改坏，坏文件直接跳过
    for (size_t i = 0; i < count; ++i) {
        std::string path;
        {
            std::lock_guard<std::mutex> lk(m_pathMx);
            if (m_paths.empty())
                return false;
            m_pathIdx = (m_pathIdx + 1) % m_paths.size();
            path = m_paths[m_pathIdx];
        }
        closeSource();
        if (openFileSource(path)) {
            // 单个文件时这里每循环一圈都会走到（= 重新打开同一个文件继续播），
            // 不刷日志，免得被"切换到 xxx"淹没
            if (count > 1)
                logLine("播放列表：切换到 %s", path.c_str());
            return true;
        }
        logLine("播放列表：%s 打不开，跳过", path.c_str());
    }
    return false;   // 一圈都不行 —— 调用方保持无帧（宿主黑屏），不要合成假画面
}

void MediaPipeline::closeSource()
{
    if (m_sws) { sws_freeContext(m_sws); m_sws = nullptr; }
    if (m_swsNv12) { sws_freeContext(m_swsNv12); m_swsNv12 = nullptr; }
    m_enc.reset();
    m_dec.reset();
    m_frame.clear();
    m_scaled.clear();
    m_jpeg.clear();
    m_decW = m_decH = 0;
    m_scaleDown = false;
}

void MediaPipeline::logLine(const char* fmt, ...)
{
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    if (m_cfg.logSink) {               // 实例级优先
        m_cfg.logSink(msg, m_cfg.logSinkCtx);
        return;
    }
    if (g_defaultSink) {               // 其次进程级默认
        g_defaultSink(msg, g_defaultCtx);
        return;
    }
#ifdef _DEBUG
    OutputDebugStringA("[MediaPipeline] ");
    OutputDebugStringA(msg);
    OutputDebugStringA("\n");
#endif
}

void MediaPipeline::run()
{
    using namespace std::chrono;
    const auto framePeriod = microseconds(1000000 / (m_cfg.fps > 0 ? m_cfg.fps : 30));
    auto next = steady_clock::now();

    while (m_run.load()) {
        // 无人观看：释放解码器与文件，避免空转耗 CPU
        if (m_pauseCheck && m_pauseCheck()) {
            closeSource();
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            next = steady_clock::now();
            continue;
        }

        openSource();

        const uint8_t* sendBuf = nullptr;
        size_t         sendLen = 0;

        if (m_dec) {
            // 视频线程顺手补音频缓冲（每帧一次，低于水位才实际读包）
            m_dec->audioFeedIfLow();
            // NV12 走独立通道：解码 + sws 直接输出半平面 4:2:0（W*H*3/2）
            const size_t n = m_nv12 ? m_dec->readFrameNV12(m_frame.data(), m_frame.size())
                                    : m_dec->readFrame(m_frame.data(), m_frame.size());
            if (n == 0) {
                // ① 播放列表：当前文件播完了 -> 切下一个（列表里只有一个文件时
                //    解码器自己回绕，不会走到这里）
                if (m_dec->takeEof()) {
                    useNextFile();
                    continue;
                }
                // ② 解码错误（正常 EOF 已在 readFrame 内自动回绕）：回绕重试，保持出帧
                if (m_decFail++ < 10)
                    logLine("readFrame 返回 0 (解码错误)，回绕重试 (#%ld)", m_decFail);
                if (!m_dec->rewind()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    continue;
                }
                continue;
            }
            const size_t outFrameBytes = m_nv12 ? ((size_t)m_outW * m_outH * 3 / 2)
                                                : ((size_t)m_outW * m_outH * 2);
            if (m_nv12 && m_scaleDown && m_swsNv12 && !m_scaled.empty()) {
                // NV12 两个平面：Y(decW*decH) + 交织 UV(decW*decH/2)
                const uint8_t* srcData[2] = { m_frame.data(),
                                              m_frame.data() + (size_t)m_decW * m_decH };
                const int      srcLines[2] = { m_decW, m_decW };
                uint8_t*       dstData[2] = { m_scaled.data(),
                                              m_scaled.data() + (size_t)m_outW * m_outH };
                const int      dstLines[2] = { m_outW, m_outW };
                sws_scale(m_swsNv12, srcData, srcLines, 0, m_decH, dstData, dstLines);
                sendBuf = m_scaled.data();
                sendLen = outFrameBytes;
            } else if (m_scaleDown && m_sws && !m_scaled.empty()) {
                const uint8_t* srcData[1] = { m_frame.data() };
                const int      srcLines[1] = { m_decW * 2 };
                uint8_t*       dstData[1] = { m_scaled.data() };
                int            dstLines[1] = { m_outW * 2 };
                sws_scale(m_sws, srcData, srcLines, 0, m_decH, dstData, dstLines);
                sendBuf = m_scaled.data();
                sendLen = m_scaled.size();
            } else {
                sendBuf = m_frame.data();
                sendLen = std::min<size_t>(m_frame.size(), outFrameBytes);
            }
        } else if (m_hasVideoCfg.load()) {
            // 配了视频文件但当前没有可用解码器（换文件中 / 文件打不开 / 列表全坏）：
            // 保持无帧，让主机黑屏 —— 绝不拿测试图案顶，否则播放器看到的是假画面
            // （与源引擎 vcam_source 的策略一致）。稍等一下再重试。
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        } else {
            // 没有视频文件：测试图案
            const size_t need = (size_t)m_outW * m_outH * 2;
            if (m_frame.size() < need)
                m_frame.assign(need, 0);
            renderTestPattern(m_frame.data(), m_patternIdx++);
            sendBuf = m_frame.data();
            sendLen = need;
        }

        if (m_mjpeg && m_enc) {
            const size_t jn = m_enc->encode(sendBuf, m_jpeg.data(), m_jpeg.size());
            if (jn > 0) {
                sendBuf = m_jpeg.data();
                sendLen = jn;
            } else {
                if (m_encFail++ < 10)
                    logLine("MJPEG 编码失败 (bufcap=%zu)", m_jpeg.size());
                continue;
            }
        }

        if (m_onFrame) {                       // 推送式
            m_onFrame(sendBuf, sendLen);
        } else {                               // 拉取式：缓存"最新帧"
            std::lock_guard<std::mutex> lk(m_mutex);
            m_outBuf.assign(sendBuf, sendBuf + sendLen);
            m_hasFrame.store(true);
        }

        next += framePeriod;
        const auto now = steady_clock::now();
        if (next > now)
            std::this_thread::sleep_until(next);
        else
            next = now;                        // 落后了，重置对齐点，不空转
    }

    closeSource();
}

// 未配置视频文件时的输出：动态彩条（八条经典彩条 + 横向扫描游标 + 底部帧计数带，
// 见 colorbar.h 的 colorbar_fill_dynamic）。
// 【与本地路径是同一份实现】—— 以前这里是"移植自 Usbip/FrameSource.cpp 的 renderYuy2"
// 的一套彩虹测试图，与本地 vcam_source 用的 SMPTE 彩条两张脸，画面差异大且不好看；
// 现在两边都调 MediaCommon/colorbar.c 的同一个函数，输出完全一致。
void MediaPipeline::renderTestPattern(uint8_t* dst, uint64_t frameIdx)
{
    colorbar_t cb;
    colorbar_init(&cb, (uint16_t)m_outW, (uint16_t)m_outH);
    colorbar_fill_dynamic(&cb, dst, frameIdx);
}
