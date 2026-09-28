


#include <windows.h>
#include <stdio.h>
#include <string>
#include <vector>

// 与驱动 BusDriver/driver.h 中的 DUMP_VIDEO_FILE 保持一致。
// 置 1 时将应用推送给驱动的每帧原始 H.264 写入 app_push_dump.h264，
// 用于和驱动侧 vcam_push_dump.h264 / vcam_iso_dump.h264 交叉比对。
#define DUMP_VIDEO_FILE 0

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

#include "vcam_camera.h"

#pragma comment(lib, "avformat.lib")
#pragma comment(lib, "avcodec.lib")
#pragma comment(lib, "avutil.lib")
#pragma comment(lib, "swscale.lib")

static volatile LONG g_quit = 0;
static volatile LONG g_camOpen = 0;
// 置 1 时，下一帧必须内联 SPS/PPS。
// 主机（重新）开流的瞬间它可能从 P 帧接入，没有参数集会报
// "non-existing PPS 0 referenced" 并花屏到下一个 IDR。
static volatile LONG g_needParam = 1;
// -b 模式下开流后重复推首个 IDR 的时长（毫秒）。见 usage / -w。
// 开流后重复推首帧 IDR 的时长，用来顶住【主机丢弃开头 sample】的窗口。
//
// 为什么必须有：SPS/PPS 只在 IDR 前内联（见 assemble），P 帧不带。
// 主机若没吃到第 0 个 IDR 而从 P 帧开始解，会报
//   "non-existing PPS 0 referenced" / "decode_slice_header error" / "no frame!"
// 并一直错到下一个 IDR —— 实测 ffplay 会错满一个 GOP（30 帧 / 1 秒）。
// 注意：给 P 帧也补 SPS/PPS 没用，缺的是【参考帧】不是参数集。
//
// 300ms ≈ 9 帧静止首帧，肉眼基本无感，实测可覆盖 VLC 与 ffplay 的接入窗口。
// 只在 VLC 上用、且确认干净时可以 -w 0；换播放器/机器请重新用下面的方法测。
static int g_idrHoldMs = 300;

static BOOL WINAPI CtrlHandler(DWORD)
{
    InterlockedExchange(&g_quit, 1);
    return TRUE;
}

static void CALLBACK OnCamState(ULONG, VCAM_CAMERA_STATE state, void *)
{
    if (state == VCAM_CAM_STATE_OPENED) {
        if (!InterlockedExchange(&g_camOpen, 1)) printf("host opened, streaming...\n");
        // 主机接入时机不可控：强制下一帧带上 SPS/PPS，且必须是 IDR。
        InterlockedExchange(&g_needParam, 1);
    } else {
        if (InterlockedExchange(&g_camOpen, 0)) printf("host closed\n");
    }
}


class Pacer {
public:
    void init(int fps)
    {
        QueryPerformanceFrequency(&freq_);
        // 推帧间隔 = 精确帧周期 (1.0x)。
        // 历史上用 1.1x 是为了避免 PendingBuffer 被覆盖导致花屏，
        // 但代价是推帧速率只有 30/1.1 ≈ 27.3 fps，下游捕获帧率不足。
        // 现在驱动在 PendingReady=TRUE 时返回 STATUS_DEVICE_BUSY，
        // 应用层 doPush 收到 ERROR_BUSY 后 Sleep(0) 重试（背压），
        // 保证每帧必达且不覆盖，因此可以恢复精确帧率。
        period_ = freq_.QuadPart / (fps > 0 ? fps : 30);
        timer_ = CreateWaitableTimerExW(NULL, NULL,
                     CREATE_WAITABLE_TIMER_MANUAL_RESET |
                     CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                     TIMER_ALL_ACCESS);
        if (timer_ == NULL) timer_ = CreateWaitableTimerW(NULL, TRUE, NULL);
        QueryPerformanceCounter(&next_);
    }
    void wait()
    {
        next_.QuadPart += period_;
        for (;;) {
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            LONGLONG remain = next_.QuadPart - now.QuadPart;
            if (remain <= 0) {
                if (remain < -period_) next_.QuadPart = now.QuadPart;  
                break;
            }
            if (timer_ != NULL) {
                LARGE_INTEGER due;
                due.QuadPart = -((remain * 10000000LL) / freq_.QuadPart);  
                SetWaitableTimer(timer_, &due, 0, NULL, NULL, FALSE);
                WaitForSingleObject(timer_, INFINITE);
            } else {
                LONGLONG ms = (remain * 1000LL) / freq_.QuadPart;
                if (ms > 2) Sleep((DWORD)(ms - 1));
            }
        }
    }
    ~Pacer() { if (timer_ != NULL) CloseHandle(timer_); }
private:
    HANDLE timer_ = NULL;
    LARGE_INTEGER freq_{}, next_{};
    LONGLONG period_ = 0;
};


static void pushStartCode(std::vector<uint8_t> &v)
{
    v.push_back(0); v.push_back(0); v.push_back(0); v.push_back(1);
}



static void avccToAnnexB(const uint8_t *in, size_t inLen, std::vector<uint8_t> &out,
                         bool avcc)
{
    if (!avcc && inLen >= 4 && in[0] == 0 && in[1] == 0 &&
        (in[2] == 1 || (in[2] == 0 && in[3] == 1))) {
        out.insert(out.end(), in, in + inLen);
        return;
    }
    size_t off = 0;
    while (off + 4 <= inLen) {
        uint32_t n = ((uint32_t)in[off] << 24) | ((uint32_t)in[off + 1] << 16) |
                     ((uint32_t)in[off + 2] << 8) | in[off + 3];
        off += 4;
        if (n == 0 || off + n > inLen) break;
        pushStartCode(out);
        out.insert(out.end(), in + off, in + off + n);
        off += n;
    }
}


static bool paramSetsFromAvcc(const uint8_t *e, int len, std::vector<uint8_t> &out)
{
    out.clear();
    if (e == NULL || len < 7 || e[0] != 1) return false;
    int off = 5;
    int spsN = e[off++] & 0x1F;
    for (int i = 0; i < spsN && off + 2 <= len; ++i) {
        int n = (e[off] << 8) | e[off + 1];
        off += 2;
        if (n <= 0 || off + n > len) return false;
        pushStartCode(out);
        out.insert(out.end(), e + off, e + off + n);
        off += n;
    }
    if (off >= len) return !out.empty();
    int ppsN = e[off++];
    for (int i = 0; i < ppsN && off + 2 <= len; ++i) {
        int n = (e[off] << 8) | e[off + 1];
        off += 2;
        if (n <= 0 || off + n > len) return false;
        pushStartCode(out);
        out.insert(out.end(), e + off, e + off + n);
        off += n;
    }
    return !out.empty();
}


static bool paramSetsFromAnnexB(const uint8_t *d, size_t len, std::vector<uint8_t> &out)
{
    out.clear();
    size_t i = 0;
    while (i + 3 < len) {
        // 支持 3 字节 (00 00 01) 和 4 字节 (00 00 00 01) 起始码
        if (!(d[i] == 0 && d[i + 1] == 0 &&
              (d[i + 2] == 1 || (i + 3 < len && d[i + 2] == 0 && d[i + 3] == 1)))) {
            ++i; continue;
        }
        size_t s = (d[i + 2] == 1) ? i + 3 : i + 4;
        if (s >= len) break;
        size_t e = s;
        while (e + 2 < len && !(d[e] == 0 && d[e + 1] == 0 &&
               (d[e + 2] == 1 || (e + 3 < len && d[e + 2] == 0 && d[e + 3] == 1)))) ++e;
        int type = d[s] & 0x1F;
        if (type == 7 || type == 8) {
            pushStartCode(out);
            out.insert(out.end(), d + s, d + e);
        }
        i = e;
    }
    return !out.empty();
}



struct Transcoder {
    AVCodecContext *dec = NULL;
    AVCodecContext *enc = NULL;
    AVFrame *raw = NULL;
    AVFrame *yuv = NULL;
    SwsContext *sws = NULL;

    int open(const AVCodecParameters *par, int fps, bool forceIDR)
    {
        const AVCodec *dc = avcodec_find_decoder(par->codec_id);
        dec = avcodec_alloc_context3(dc);
        avcodec_parameters_to_context(dec, par);
        if (avcodec_open2(dec, dc, NULL) < 0) return -1;

        
        const AVCodec *ec = avcodec_find_encoder_by_name("libx264");
        if (ec == NULL) ec = avcodec_find_encoder(AV_CODEC_ID_H264);
        enc = avcodec_alloc_context3(ec);
        enc->width = par->width;
        enc->height = par->height;
        enc->pix_fmt = AV_PIX_FMT_YUV420P;
        enc->time_base = AVRational{ 1, fps };
        enc->framerate = AVRational{ fps, 1 };
        enc->profile = FF_PROFILE_H264_MAIN;
        enc->flags |= AV_CODEC_FLAG_LOW_DELAY;   



        const int gop = forceIDR ? 1 : fps;   
        enc->gop_size = gop;
        enc->keyint_min = gop;
        enc->max_b_frames = 0;      
        enc->thread_count = 1;
        enc->bit_rate = 0;          
        av_opt_set(enc->priv_data, "preset", "ultrafast", 0);
        av_opt_set(enc->priv_data, "tune", "zerolatency", 0);
        {


            int perFrame = (int)((double)par->width * (double)par->height * 0.40 / 1000.0);
            if (perFrame < 96)   perFrame = 96;
            if (perFrame > 8192) perFrame = 8192;
            char xp[160];
            snprintf(xp, sizeof(xp), "crf=%d:vbv-maxrate=%d:vbv-bufsize=%d%s",
                     forceIDR ? 19 : 28, perFrame * fps, perFrame,
                     forceIDR ? "" : ":sc_threshold=0");
            av_opt_set(enc->priv_data, "x264-params", xp, 0);
        }
        if (avcodec_open2(enc, ec, NULL) < 0) return -1;

        raw = av_frame_alloc();
        if (dec->pix_fmt != AV_PIX_FMT_YUV420P) {   
            yuv = av_frame_alloc();
            yuv->format = AV_PIX_FMT_YUV420P;
            yuv->width = par->width;
            yuv->height = par->height;
            av_frame_get_buffer(yuv, 32);
            sws = sws_getContext(par->width, par->height, dec->pix_fmt,
                                 par->width, par->height, AV_PIX_FMT_YUV420P,
                                 SWS_BILINEAR, NULL, NULL, NULL);
            if (sws == NULL) return -1;
        }
        return 0;
    }
};

static std::string wideToUtf8(const wchar_t *w)
{
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (n <= 1) return std::string();
    std::string s((size_t)(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, NULL, NULL);
    return s;
}

static void usage(void)
{
    printf(
        "H264Camera - H.264 virtual camera over VCamBus\n"
        "Usage:\n"
        "  H264Camera.exe <video-file> [-c] [-i] [-b] [-w <ms>]\n"
        "\n"
        "  <video-file>  input file; video stream MUST be H.264 (other codecs exit)\n"
        "  -c            transcode: decode + re-encode with libx264 (spec GOP:\n"
        "                one IDR per second, CRF 28, same as VNewCam backend)\n"
        "  -i            every-frame IDR (implies -c): all-I diagnostic mode,\n"
        "                mirrors backend h264KeyInt=1; large bitrate, test only\n"
        "  -b            prebuffer ~2s AT CAMERA LOAD TIME (not at open time),\n"
        "                then on host connect push that buffer immediately and\n"
        "                continue reading the file right after it (seamless).\n"
        "                default  : push immediately, no buffering\n"
        "  -w <ms>       how long to repeat the first IDR after the host opens\n"
        "                (default 300, only meaningful with -b).\n"
        "                0 = no hold: real moving content from frame 0, fastest\n"
        "                picture, but if the player latches on mid-GOP it will\n"
        "                show garbage until the next IDR.\n"
        "                VLC/players drop blocks for ~1-2s after opening; if they\n"
        "                latch on mid-GOP they get a P frame WITHOUT SPS/PPS and\n"
        "                stay broken until the next IDR. Repeating the IDR lets\n"
        "                them latch on at any instant.\n"
        "\n"
        "Ctrl+C to stop (camera is detached on exit).\n");
}

int wmain(int argc, wchar_t **argv)
{
    SetConsoleOutputCP(CP_UTF8);
    setvbuf(stdout, NULL, _IONBF, 0);   /* 重定向到文件时也要逐行可见 */
    setvbuf(stderr, NULL, _IONBF, 0);
    SetConsoleCtrlHandler(CtrlHandler, TRUE);

    const wchar_t *path = NULL;
    int transcode = 0;
    int everyIDR = 0;
    int buffer2s = 0;
    for (int i = 1; i < argc; ++i) {
        if (_wcsicmp(argv[i], L"-c") == 0) { transcode = 1; continue; }
        if (_wcsicmp(argv[i], L"-i") == 0) { everyIDR = 1; transcode = 1; continue; }
        if (_wcsicmp(argv[i], L"-b") == 0) { buffer2s = 1; continue; }
        if (_wcsicmp(argv[i], L"-w") == 0) {
            if (i + 1 < argc) g_idrHoldMs = _wtoi(argv[++i]);
            if (g_idrHoldMs < 0)     g_idrHoldMs = 0;
            if (g_idrHoldMs > 10000) g_idrHoldMs = 10000;
            continue;
        }
        if (argv[i][0] == L'-') { wprintf(L"unknown option: %ls\n", argv[i]); usage(); return 1; }
        if (path == NULL) { path = argv[i]; continue; }
    }
    if (path == NULL) { usage(); return 1; }

    const char *modeName = !transcode      ? "passthrough (直通)"
                           : everyIDR      ? "transcode every-frame-IDR (每帧IDR转码)"
                                           : "transcode spec-GOP (规范转码, 1s IDR)";
    printf("mode   : %s%s\n", modeName,
           buffer2s ? " + buffer2s" : "");
    if (buffer2s) printf("         head IDR hold: %d ms (-w)\n", g_idrHoldMs);

    
    AVFormatContext *fmt = NULL;
    std::string u8 = wideToUtf8(path);
    int rc = avformat_open_input(&fmt, u8.c_str(), NULL, NULL);
    if (rc < 0) {
        char eb[AV_ERROR_MAX_STRING_SIZE] = { 0 };
        av_strerror(rc, eb, sizeof(eb));
        wprintf(L"cannot open file: %ls\n  (%hs)\n", path, eb);
        return 2;
    }
    rc = avformat_find_stream_info(fmt, NULL);
    if (rc < 0) {
        printf("cannot read stream info\n");
        avformat_close_input(&fmt);
        return 2;
    }
    int vs = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    if (vs < 0) {
        printf("no video stream in file\n");
        avformat_close_input(&fmt);
        return 3;
    }
    AVStream *st = fmt->streams[vs];
    if (st->codecpar->codec_id != AV_CODEC_ID_H264) {
        printf("unsupported codec: %s (H.264 only)\n",
               avcodec_get_name(st->codecpar->codec_id));
        wprintf(L"  file: %ls\n", path);
        avformat_close_input(&fmt);
        return 3;
    }

    int W = st->codecpar->width;
    int H = st->codecpar->height;
    double fps = 30.0;
    if (st->avg_frame_rate.num > 0 && st->avg_frame_rate.den > 0)
        fps = av_q2d(st->avg_frame_rate);
    else if (st->r_frame_rate.num > 0 && st->r_frame_rate.den > 0)
        fps = av_q2d(st->r_frame_rate);
    int fpsInt = (int)(fps + 0.5);
    if (fpsInt < 1) fpsInt = 1;

    printf("input : %dx%d @ %.3f fps  (H.264 %s)\n", W, H, fps,
           !transcode ? "passthrough" :
           everyIDR ? "transcode, libx264 every-frame-IDR (crf19, diag)" :
                      "transcode, libx264 spec-GOP(1s IDR) crf28");

    
    std::vector<uint8_t> paramSets;
    bool firstFrame = true;  // 摄像头打开后首帧必须带 SPS/PPS
    bool avcc = false;
    Transcoder tc;
    if (transcode) {
        if (tc.open(st->codecpar, fpsInt, everyIDR != 0) != 0) {
            printf("[ERR] transcoder init failed\n");
            avformat_close_input(&fmt);
            return 5;
        }
        paramSetsFromAvcc(tc.enc->extradata, tc.enc->extradata_size, paramSets);
    } else {
        avcc = paramSetsFromAvcc(st->codecpar->extradata,
                                 st->codecpar->extradata_size, paramSets);
        if (!avcc) paramSets.clear();   
    }

    
    VCAM_CAMERA_DESC desc;
    memset(&desc, 0, sizeof(desc));
    desc.Port = 0;
    desc.Width = W;
    desc.Height = H;
    desc.Fps = fpsInt;
    desc.StateCallback = OnCamState;

    ULONG port = 0;
    LONG r = VCamCameraAdd(&desc, &port);
    if (r != 0) {
        printf("[ERR] attach camera failed: 0x%08lX (driver installed? run as administrator?)\n",
               (ULONG)r);
        avformat_close_input(&fmt);
        return 4;
    }
    printf("[OK]  attached: port=%lu  %dx%d@%d  H.264\n", port, W, H, fpsInt);
    printf("      open it with VLC / ffmpeg -f dshow / Camera app\n");

    
    Pacer pacer;
    pacer.init(fpsInt);

    AVPacket *pkt = av_packet_alloc();
    AVPacket *epkt = av_packet_alloc();
    std::vector<uint8_t> frame, out;
    const size_t maxFrame = (size_t)W * (size_t)H;   
    ULONG pushed = 0;
    unsigned long long bytesPushed = 0;
    DWORD t0 = GetTickCount();
    int lastErr = 0;

#if DUMP_VIDEO_FILE
    // Diagnostic: dump every frame that the app hands to the driver, so we can
    // tell whether corruption originates in the app (this file) or the driver
    // (vcam_iso_dump.h264).  Written only on successful push to avoid dupes
    // from busy-retries.
    FILE *appDump = _wfopen(L"C:\\app_push_dump.h264",
                            L"wb");
    if (appDump == NULL) {
        printf("[WARN] cannot open app_push_dump.h264 for writing\n");
    }
#else
    FILE *appDump = NULL;
#endif



    auto assemble = [&](const uint8_t *data, size_t len, bool key,
                        std::vector<uint8_t> &res) {
        frame.clear();
        avccToAnnexB(data, len, frame, avcc);
        if (frame.empty()) return;
        if (paramSets.empty()) paramSetsFromAnnexB(frame.data(), frame.size(), paramSets);
        if (firstFrame && !paramSets.empty()) {
            printf("  [paramSets] %zu bytes:", paramSets.size());
            for (size_t i = 0; i < paramSets.size() && i < 32; ++i)
                printf(" %02X", paramSets[i]);
            printf("\n");
        }
        res.clear();
        //
        // 【修复】每个 AU 前插入 AUD（nal_unit_type = 9）。
        // 原始码流没有 AUD —— 实测 ff.log 里 "nal_unit_type: 9" 出现 0 次。
        // VLC 在 avcodec 之前【强制】插入了自己的 H.264 packetizer，它只能靠
        // AUD 或 first_mb_in_slice==0 判断 AU 起点；没有 AUD 时一旦 sample
        // 边界与它的判断错位就可能切错/丢弃 AU。ffplay 走的是 ffmpeg 的
        // h264 parser，那个只找起始码、从不丢字节，所以完全不受影响 ——
        // 这正是"ffplay 不花屏 / VLC 花屏"的分水岭之一。
        // primary_pic_type 占该字节高 3 位：0=I(0x10)，1=I/P(0x30)。
        //
        pushStartCode(res);
        res.push_back(0x09);
        res.push_back(key ? 0x10 : 0x30);
        //
        // 【修复】SPS/PPS 改为「只在 IDR 前内联」，不再每帧都带。
        // 每帧带参数集是非标准做法，实测有两个副作用：
        //   (1) 解码器 / VLC 的 packetizer 每帧都要完整重解析一遍 SPS ——
        //       旧日志里 "Decoding VUI" 出现 2833 次 / 93s（每帧一次），
        //       它反复走"收到参数集 -> 比对 -> 决定是否更新格式"的状态机，
        //       偶发触发一次解码侧重配置，表现就是"画面跳一下"；
        //   (2) 每个 AU 平白多几十字节。
        // 三种情况仍然强制内联，保证安全性不下降：
        //   - key (IDR) 帧；
        //   - firstFrame（本进程开流后推送的第一帧）；
        //   - g_needParam（主机刚接入 / 重新接入，从哪一帧开始不可控）。
        // 本片 GOP=1s，所以正常情况下每 1 秒就会随 IDR 内联一次，
        // 最坏情况（主机恰好在 IDR 之后接入）也只缺 1 秒参数集。
        //
        bool needParam = key || firstFrame ||
                         (InterlockedCompareExchange(&g_needParam, 0, 0) != 0);
        if (needParam) {
            if (!paramSets.empty())
                res.insert(res.end(), paramSets.begin(), paramSets.end());
            InterlockedExchange(&g_needParam, 0);
        }
        res.insert(res.end(), frame.begin(), frame.end());
    };

    auto doPush = [&](const uint8_t *data, size_t len) {
        if (len > maxFrame) return;
        for (;;) {
            LONG pr = VCamCameraPushFrame(port, data, (ULONG)len);
            if (pr == 0) {
                ++pushed;
                bytesPushed += len;
#if DUMP_VIDEO_FILE
                if (appDump != NULL) {
                    fwrite(data, 1, len, appDump);
                    fflush(appDump);
                }
#endif
                return;
            }
            // ERROR_BUSY (170) == STATUS_DEVICE_BUSY from the driver: the
            // pending buffer is still full, so yield and retry rather than
            // dropping the frame (which would corrupt the H.264 GOP).
            //
            // 用 Sleep(1) 而不是 Sleep(0)：闸门不再被 PushFrame 归零后，
            // 驱动侧总是略慢于 app 的 Pacer，这里几乎每次都要重试。
            // Sleep(0) 只让给同优先级线程，会退化成 100% 占核的忙等，
            // 反而拖慢驱动的工作线程；Sleep(1) 让出约 1ms，对 33ms 的
            // 帧周期完全无感。
            if (pr != 170) {
                if (pr != lastErr) {
                    printf("[ERR] push frame failed: 0x%08lX\n", (ULONG)pr);
                    lastErr = pr;
                }
                return;
            }
            Sleep(0);
        }
    };




    auto processPkt = [&](AVPacket *pk,
                          std::vector<std::vector<uint8_t>> *sink) {
        if (!transcode) {
            std::vector<uint8_t> tmp;
            bool key = (pk->flags & AV_PKT_FLAG_KEY) != 0;
            // 摄像头打开后首帧必须是 IDR，跳过前面的非 IDR 帧，
            // 否则 ffplay/VLC 收到 P 帧无法解码，报 non-existing PPS
            if (firstFrame && !key) return;

            // SPS/PPS 必须与 slice 打包在同一帧推送（由 assemble 在
            // 首帧/关键帧前注入），不能单独作为独立一帧推给 dshow。
            // 否则该帧只有参数集、没有 slice，dshow 解码器会直接丢弃，
            // 导致后续 slice 报 non-existing PPS 0 referenced。
            assemble(pk->data, (size_t)pk->size, key, tmp);
            if (tmp.empty() || tmp.size() > maxFrame) return;
            if (sink) sink->push_back(std::move(tmp));
            else doPush(tmp.data(), tmp.size());
            firstFrame = false;
            return;
        }
        
        avcodec_send_packet(tc.dec, pk);
        while (avcodec_receive_frame(tc.dec, tc.raw) == 0) {
            AVFrame *f = tc.raw;
            if (tc.sws != NULL) {
                sws_scale(tc.sws, (const uint8_t * const *)tc.raw->data, tc.raw->linesize,
                          0, H, tc.yuv->data, tc.yuv->linesize);
                f = tc.yuv;
            }



            f->pict_type = AV_PICTURE_TYPE_NONE;
            avcodec_send_frame(tc.enc, f);
            while (avcodec_receive_packet(tc.enc, epkt) == 0) {
                std::vector<uint8_t> tmp;
                bool ekey = (epkt->flags & AV_PKT_FLAG_KEY) != 0;
                // 首帧必须是 IDR，跳过非 IDR 帧
                if (firstFrame && !ekey) { av_packet_unref(epkt); continue; }
                assemble(epkt->data, (size_t)epkt->size, ekey, tmp);
                if (tmp.empty() || tmp.size() > maxFrame) { av_packet_unref(epkt); continue; }
                if (sink) sink->push_back(std::move(tmp));
                else doPush(tmp.data(), tmp.size());
                av_packet_unref(epkt);
            }
        }
    };




    auto readOne = [&](std::vector<std::vector<uint8_t>> *sink) -> int {
        for (;;) {
            rc = av_read_frame(fmt, pkt);
            if (rc < 0) {
                av_packet_unref(pkt);
                if (!transcode) return 2;
                if (av_seek_frame(fmt, vs, 0, AVSEEK_FLAG_BACKWARD) < 0) return 0;
                avcodec_flush_buffers(tc.dec);
                continue;
            }
            if (pkt->stream_index != vs) { av_packet_unref(pkt); continue; }
            processPkt(pkt, sink);
            av_packet_unref(pkt);
            return 1;
        }
    };




    const int bufWant = fpsInt * 2;             

    
    auto clearBuf = [&](std::vector<std::vector<uint8_t>> &b) { b.clear(); };

    //
    // 摄像头【加载时】就预读进内存的帧（首帧必为 IDR + SPS/PPS）：
    //   -b  -> 预读 bufWant(约 2s) 帧，主机接入后可立刻推送真实连续内容
    //   非 -b -> 只读到第一个 IDR，保证首帧可解码
    // 读取后文件读指针正好停在它后面，推完即可无缝续读，无需再 seek。
    //
    std::vector<std::vector<uint8_t>> preloaded;
    int preFresh = 1;   // preloaded 尚未被消费过

    auto runBuffered = [&](std::vector<std::vector<uint8_t>> &headBuf) {
        //
        // 【首次接入】直接用加载时预读好的 preloaded，主机接入瞬间零等待。
        // 【重复接入】才需要 seek 回 0 重新预读。
        //
        if (preFresh) {
            headBuf = preloaded;
            preFresh = 0;
        } else {
            if (av_seek_frame(fmt, vs, 0, AVSEEK_FLAG_BACKWARD) < 0) return;
            if (transcode) avcodec_flush_buffers(tc.dec);
            headBuf.clear();
            while ((int)headBuf.size() < bufWant &&
                   InterlockedCompareExchange(&g_quit, 0, 0) == 0 &&
                   g_camOpen) {
                if (readOne(&headBuf) == 0) break;
            }
        }
        printf("  streaming %u frames (~%.1fs), IDR hold %dms\n",
               (unsigned)headBuf.size(),
               (int)headBuf.size() / (double)(fpsInt > 0 ? fpsInt : 30),
               g_idrHoldMs);
        if (headBuf.empty()) return;

        //
        // 【修复】原来这里是 "Sleep 到 tBuf + 2000" 的死等：预缓冲读 60 帧只要
        // 几十毫秒，剩下 2 秒主机一个字节都收不到 —— 表现为打开后黑屏 2 秒。
        // 改成【立刻开推】，改用"重复首帧 IDR"顶住主机的启动窗口：
        //   - VLC 打开后的头 1~2 秒会丢弃收到的 block；等它真正开始解码时
        //     往往已错过开头 1~2 个 IDR，只能从 P 帧接入 —— 而 P 帧不携带
        //     SPS/PPS（见 assemble 的条件注入），于是花屏到下一个 IDR，
        //     实测就是"前 2 秒花"。
        //   - 连推同一个 IDR，主机在启动窗口内【任意时刻】接入都能拿到完整
        //     IDR，立刻出图（首帧静止，但不再是黑屏）。
        //   - 必须是"连续重复"：IDR 会重置 DPB，若把 IDR 插在两个 P 帧之间
        //     会清掉 P 帧的参考帧，反而更糟；连续重复则完全安全。
        //
        const DWORD holdEnd = GetTickCount() + (DWORD)g_idrHoldMs;
        while (InterlockedCompareExchange(&g_quit, 0, 0) == 0 && g_camOpen &&
               GetTickCount() < holdEnd) {
            doPush(headBuf[0].data(), headBuf[0].size());
            pacer.wait();
        }

        size_t headPos = 1;   // 首帧 IDR 已推过，从它之后一帧继续
        while (InterlockedCompareExchange(&g_quit, 0, 0) == 0 && g_camOpen) {
            if (headPos >= headBuf.size()) {
                
                if (av_seek_frame(fmt, vs, 0, AVSEEK_FLAG_BACKWARD) < 0) break;
                if (transcode) avcodec_flush_buffers(tc.dec);
                headBuf.clear(); headPos = 0;
                while ((int)headBuf.size() < bufWant &&
                       InterlockedCompareExchange(&g_quit, 0, 0) == 0 && g_camOpen) {
                    if (readOne(&headBuf) == 0) break;
                }
                continue;
            }
            doPush(headBuf[headPos].data(), headBuf[headPos].size());
            ++headPos;

            
            if (headPos >= 64) {
                headBuf.erase(headBuf.begin(),
                              headBuf.begin() + (ptrdiff_t)headPos);
                headPos = 0;
            }
            
            readOne(&headBuf);

            if (pushed && pushed % 60 == 0) {
                DWORD ms = GetTickCount() - t0;
                printf("  frames=%lu  %.1f fps  avg=%.1f KB  buf=%u\n",
                       (unsigned long)pushed,
                       (ms > 0) ? pushed * 1000.0 / (double)ms : 0.0,
                       bytesPushed / pushed / 1024.0,
                       (unsigned)(headBuf.size() - headPos));
            }
            pacer.wait();
        }
    };

    
    std::vector<std::vector<uint8_t>> headBuf;
    int wasOpen = 0;
    bool fileDone = false;             

    // 填充加载时预读缓冲（preloaded 已在上面声明）。
    {
        const int wantPre = buffer2s ? bufWant : 1;
        while ((int)preloaded.size() < wantPre &&
               InterlockedCompareExchange(&g_quit, 0, 0) == 0) {
            if (readOne(&preloaded) == 0) break;
        }
        if (!preloaded.empty()) {
            printf("  preloaded %u frame(s) at load, first = %zu bytes\n",
                   (unsigned)preloaded.size(), preloaded[0].size());
        }
    }
    bool firstPushed = false;

    while (InterlockedCompareExchange(&g_quit, 0, 0) == 0) {
        const int open = InterlockedCompareExchange(&g_camOpen, 0, 0) != 0;

        // host opened 后立即推送预读的首帧（IDR + SPS/PPS）
        if (open && !firstPushed && !preloaded.empty()) {
            doPush(preloaded[0].data(), preloaded[0].size());
            firstPushed = true;
            printf("  pushed preloaded first frame\n");
        }

        if (buffer2s && open && !wasOpen) {
            printf("  host opened, buffering ~2s...\n");
            runBuffered(headBuf);
            clearBuf(headBuf);
            wasOpen = 0;               
            continue;
        }
        wasOpen = open;

        if (buffer2s && !open) {


            Sleep(20);
            continue;
        }

        if (!transcode) {
            if (fileDone || !open) { Sleep(20); continue; }
            int rr = readOne(NULL);
            if (rr == 2) {
                fileDone = true;
                printf("  file finished, stop streaming.\n");
                continue;
            }
        } else {
            readOne(NULL);
        }

        if (pushed && pushed % 60 == 0) {
            DWORD ms = GetTickCount() - t0;
            printf("  frames=%lu  %.1f fps  avg=%.1f KB\n", (unsigned long)pushed,
                   (ms > 0) ? pushed * 1000.0 / (double)ms : 0.0,
                   bytesPushed / pushed / 1024.0);
        }
        pacer.wait();
    }

    
    av_packet_free(&pkt);
    av_packet_free(&epkt);
#if DUMP_VIDEO_FILE
    if (appDump != NULL) { fclose(appDump); appDump = NULL; }
#endif
    printf("detaching camera (port=%lu)...\n", port);
    r = VCamCameraRemove(port);
    printf("[OK]  detached, r=0x%08lX. total frames pushed=%lu\n",
           (ULONG)r, (unsigned long)pushed);
    avformat_close_input(&fmt);
    return 0;
}
