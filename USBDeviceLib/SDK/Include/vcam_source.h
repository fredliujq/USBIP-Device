/* vcam_source.h —— 摄像头源引擎（Camera 静态库的高层入口）
 *
 * VCamCameraAdd() 只负责"挂载一个 UVC 摄像头"；真正把画面送出去的整套逻辑
 * （播放状态机、节拍、视频文件读取、解码/转码、H.264 访问单元组装、背压重试）
 * 由本文件的"源引擎"在库内完成。宿主只需要：
 *      VCamCameraAdd(&desc, &port);
 *      VCamCameraOpenSource(port, &src);     // 装载画面源（可反复开关）
 *      ...
 *      VCamCameraCloseSource(port);
 *      VCamCameraRemove(port);
 *
 * 2026-09-08 对齐测试程序 H264Camera 的已验证修复（实测 ffplay 115s / 3457 帧
 * 零解码错误），这些策略全部固化在库内，宿主无需再各自实现：
 *   1) 每个访问单元前注入 AUD（nal 9）
 *      —— VLC 在 avcodec 前强制插 packetizer，只能靠 AUD 或
 *         first_mb_in_slice==0 切 AU；ffmpeg 的 parser 不需要，所以
 *         "ffplay 正常 / VLC 花屏"的经典差异就出在这里。
 *   2) SPS/PPS 只在 IDR 前内联（不再每帧注入）
 *      —— 每帧注入会让 VLC 的 packetizer 每帧重解析 SPS（实测
 *         "Decoding VUI" 从 1.15 次/秒涨到 30.3 次/秒），周期性触发
 *         解码侧重配置，表现为"画面跳一下"。
 *   3) 开流首帧必须是 IDR，否则丢弃后续非 IDR 帧直到拿到 IDR
 *   4) 开流后重复推首帧 IDR（IdrHoldMs，默认 300ms）
 *      —— 播放器打开后的接入窗口内会丢弃 sample；窗口内任意时刻接入都
 *         必须能拿到完整 IDR。注意 IDR 会重置 DPB，所以只能【连续重复】，
 *         不能插在两个 P 帧之间。
 *   5) 加载时可选预读（PrebufferFrames），避免开流瞬间才开始读文件
 *   6) 背压重试用 sleep(1ms)，不用 sleep(0) 忙等
 */
#ifndef VCAM_SOURCE_H
#define VCAM_SOURCE_H

#include <windows.h>

#include "vcam_camera.h"
#include "vcam_export.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 源描述 ----
 * 未显式设置的整型字段请填 0（= 取默认值）；需要"自动"的字段见各注释。 */
typedef struct _VCAM_SOURCE_DESC {
    const wchar_t* VideoPath;   /* 视频文件（UTF-16）；NULL / 空 = 彩条 */

    int Width;                  /* 挂载宽（偶数） */
    int Height;                 /* 挂载高（偶数） */
    int Fps;

    int Format;                 /* 0=YUY2 1=MJPEG 2=H.264 3=双格式(idx1 MJPEG+idx2 H.264) */

    int KeyInterval;            /* H.264 GOP（帧）；0 = Fps（每秒一个 IDR） */
    int Crf;                    /* H.264 恒定质量 1..51，越小越清晰；
                                 *   <=0 = 默认（长 GOP 28 / 每帧 IDR 19）。
                                 *   0 不表示"无损"，与 H264Encoder::open() 同一契约 */
    int BitrateKbps;            /* 0 = 上面 CRF 模式；>0 走 ABR 平均码率 */
    int VbvKbps;                /* 单帧预算 kbps：<0 = 按分辨率自动；
                                 *   0 = 不限制（帧无上限）；>0 = 固定值 */
    int MjpegQuality;           /* 0 = 95 */

    int IdrHoldMs;              /* 开流后重复推首个 IDR 的时长；
                                 *   <0 = 默认 300ms；0 = 关闭 */

    int IdrBurstMs;             /* 开流后"按墙钟每秒强制一个 IDR"的窗口长度；
                                 *   <0 = 默认 3000ms；0 = 关闭 */

    int PrebufferFrames;        /* 【预留，当前版本未实现】加载时预读帧数。
                                 * 预读要求视频文件句柄随挂载常驻，与 VNewCam
                                 * "文件随播放启停（可删除/改名）"的既有行为冲突，
                                 * 故本版恒按 0 处理；保留字段以便后续在需要
                                 * 零开流延迟的场景补齐。 */

    int PushPeriodPct;          /* 推帧周期百分比；0 = 100（精确帧周期） */

    int DumpH264;               /* 非 0 = 把推给驱动的 H.264 原始字节流落盘到
                                 *        C:\vcam_h264_p{port}.h264（诊断用） */

    /* 源色彩元数据（AVColor* 枚举）；全填 -1 表示从源视频继承。
     * 用来给 x264 写一致的 SPS VUI，避免主机按错误矩阵(601-vs-709)转 RGB
     * 产生黄/黄绿色偏。 */
    int ColourRange;
    int ColourMatrix;
    int ColourPrim;
    int ColourTrc;

    /* ---- 播放列表（多个视频文件按顺序循环播放）----
     * VideoPathCount > 0 且 VideoPaths 非空时以列表为准，VideoPath 被忽略
     * （也允许两者都填：列表优先）。元素为 UTF-16 路径，顺序即播放顺序，
     * 最后一个播完回到第一个。
     *   · 只有 1 个元素 = 等价于只填 VideoPath；
     *   · 打不开/不合直通条件的文件会被自动跳过，不会卡住整条链；
     *   · 列表变化可以用 VCamCameraSetSourcePlaylist 在运行期热替换。
     * 追加在结构体末尾（不改动已有字段偏移）。 */
    const wchar_t* const* VideoPaths;
    int                   VideoPathCount;

    /* 等时数据传输模式（追加在末尾，不改动已有字段偏移）：
     *   0（默认）= PUSH：源引擎按自己的节拍调 VCamCameraPushFrame 主动推；
     *   1        = PULL：源引擎只把"最新一帧"放进槽位，由驱动按 URB 到达
     *              经 VCamSourceFetchFrame 取走（挂载参数也要用同一个值，
     *              见 VCAM_CAMERA_DESC.IsoMode —— 两者必须一致）。 */
    int IsoMode;

    /* ---- 音频（可选，2026-10-01，追加在末尾不改动已有偏移）----
     * AudioEnabled != 0 时，源引擎在打开视频文件的同时也打开【同一文件】的音频流，
     * 重采样成 AudioRate / AudioChannels（S16 交错），供虚拟麦克风经
     * VCamCameraAudioRead 拉取 —— 音视频共用同一播放头，保证同步。
     *   · 音源文件取【播放列表首个文件】；
     *   · 视频未在播放时音频位置不动（麦克风取到静音）。 */
    int AudioEnabled;
    int AudioRate;       /* 0 = 48000 */
    int AudioChannels;   /* 0 = 2（1 单声道 / 2 立体声） */
} VCAM_SOURCE_DESC, *PVCAM_SOURCE_DESC;

/* 装载画面源并启动库内推流线程。
 * 可反复调用（先 CloseSource）：文件句柄只在"播放中"打开，不随挂载常驻。
 * 返回 0 成功；端口不存在 / desc 为 NULL 返回 0xC000000D。 */
VCAM_API LONG VCamCameraOpenSource(ULONG port, const VCAM_SOURCE_DESC* desc);

/* 停止推流并释放源（不影响摄像头挂载）。可安全重复调用。 */
VCAM_API LONG VCamCameraCloseSource(ULONG port);

/* 查询源引擎是否正在推流（= 外部应用正在播放）。
 * 返回 1 = 推流中；0 = 未推流；负值 = 端口不存在或未装载源。
 * 宿主列表的"推流中"直接用它，无需自己再监听状态回调。 */
VCAM_API LONG VCamCameraSourcePlaying(ULONG port);

/* 运行期替换播放列表（改视频文件/调顺序用，不需要重新挂载或重启推流）。
 *   paths : UTF-16 路径数组；count : 元素个数。
 *   count <= 0 或 paths == NULL = 清空列表（此后按"没有视频文件"处理）。
 * 不会打断当前正在播的文件：新列表从"下一个文件边界"开始生效，所以调用本身
 * 很轻，不会造成推流停顿。端口没有装载源时返回 0xC000000D。
 * 注意：只换文件，不换分辨率/格式等描述符参数 —— 那些是挂载时写进 UVC
 * 描述符的，改了必须重新挂载。 */
VCAM_API LONG VCamCameraSetSourcePlaylist(ULONG port, const wchar_t* const* paths, int count);

/* 取音频 PCM（S16 交错），供"同一文件的虚拟麦克风"使用（见 VCAM_SOURCE_DESC.AudioEnabled）。
 * 由麦克风推流线程按 1ms 节拍调用，每次取 bytes 字节（= AudioRate*AudioChannels*2/1000）。
 * 内容与视频播放头对齐：与播放头偏差过大时内部会 seek 校正（覆盖"麦克风比摄像头晚开"
 * 等情形）。返回写入字节数；0 = 无音频（未启用 / 文件无音轨 / 端口不存在）。 */
VCAM_API LONG VCamCameraAudioRead(ULONG port, unsigned char* dst, int bytes);

/* PULL 模式取帧回调（VCAM_CAMERA_DESC.FetchCallback 直接填它即可，宿主不必
 * 自己实现）：驱动索取数据时，库把源引擎里"最新一帧"（未切包的原始编码数据）
 * 交给它，切包与提交仍由 vcam_camera.c 完成。
 * 返回 0 = 有数据；非 0 或 *bytes=0 = 当前没数据（驱动以空包完成本次 URB）。 */
VCAM_API LONG CALLBACK VCamSourceFetchFrame(ULONG port, ULONG capacity,
                                            const void **frame, ULONG *bytes,
                                            void *ctx);

#ifdef __cplusplus
}
#endif
#endif /* VCAM_SOURCE_H */
