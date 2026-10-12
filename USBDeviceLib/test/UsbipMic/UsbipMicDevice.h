//
//  UsbipMicDevice.h
//  UsbipMic - 网络麦克风（USB/IP）后端
//
//  与网络摄像头的 Usbip/UsbipCameraDevice 对称：同样实现 ICamTransport，
//  控制器只按接口操作，不感知"USB/IP 服务器 / 服务器池索引 / 音源"这些网络细节。
//
//  一个对象 = USB/IP 服务器池里的一台麦克风槽位。多台麦克风共用同一个
//  UsbipMicServer（由宿主持有并启停），因此这里持有它的 shared_ptr。
//
//  音源（等时 IN 的 PCM 从哪来）：
//    1) setPcmProvider() —— 宿主注入的 PCM 提供者（S16 交错，"要多少给多少"，
//       返回 0 = 没数据 → 补静音）。设置后内置合成音不再参与。
//    2) 内置合成音 —— CamConfig::micToneHz（>0 = 正弦频率，默认 440Hz；
//       0 = 静音）。测试 / 演示用。
//  音量 / 静音统一在库内施加（读设备上主机经 UAC 设置的最新值），
//  与本地麦克风库同语义。
//
//  【开播才开流推送、关播就关流关文件】
//  主机 SET_INTERFACE(AS, alt1) = 开播，alt0 = 关播（服务器经 setStreamCallback
//  通知到本类）：
//    - 未开播 / 已关播：pullPcm 一律返回 0（一条数据都不推），音频文件保持关闭；
//    - 开播后第一次取数才真正打开音频文件（lazy：不拖慢开流那条控制请求）；
//    - 关播立刻关闭文件（释放 ffmpeg 句柄），下次开播重新打开、从头播。
//

#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <functional>
#include <string>

#include "../SDK/Include/ICamTransport.h"
#include "vcam_usbipmic_export.h"
#include "UsbipMicServer.h"
#include "mic_source.h"   // UsbipMicSource（音频文件音源）

namespace vcam {

// 类本身【不】导出（否则 STL 成员触发 C4251、基类触发 C4275），
// 只导出调用方需要的成员函数。
class UsbipMicDevice : public ICamTransport {
public:
    // server: 共享的 USB/IP 服务器（不可为空；启停由宿主负责）
    explicit VCAM_USBIPMIC_API UsbipMicDevice(std::shared_ptr<UsbipMicServer> server);
    VCAM_USBIPMIC_API ~UsbipMicDevice() override;

    // 注册槽位（音源 = 合成音，micToneHz；可用 setPcmProvider 覆盖）
    VCAM_USBIPMIC_API bool start(const CamConfig& cfg) override;
    // 停音源并释放槽位（先停音源：确保不再有回调引用本对象/服务器）
    VCAM_USBIPMIC_API void stop() override;
    // 网络侧移除很快，无需异步，直接走 stop()
    VCAM_USBIPMIC_API void detachAsync() override;

    VCAM_USBIPMIC_API bool running() const override;          // 是否已注册到服务器池
    VCAM_USBIPMIC_API bool streaming() const override;        // 主机是否已开流（alt1）
    VCAM_USBIPMIC_API bool clientConnected() const override;  // 客户端是否已 attach
    VCAM_USBIPMIC_API int  attachInfo() const override;       // 服务器池索引（-1 = 未注册）

    // 运行期调麦克风音量（0..100，100 = 原始）。已挂载时立即生效；
    // 未挂载返回 false。
    VCAM_USBIPMIC_API bool setMicVolume(int percent) override;

    // 主机改动音量 / 静音（Windows 音量滑块 / UAC SET_CUR）时的通知。
    // 【回调在服务器的客户端线程上触发】实现里只做转发。
    VCAM_USBIPMIC_API void setMicVolumeCallback(std::function<void(int)> cb) override;

    // 等时 IN 端点 bmAttributes（【必须在 start 之前调用】；默认 0x05）。
    // 0x05 = 等时+异步（真实麦克风最常见）；0x07 = 本地麦克风库同款；
    // 实测客户端行为差异时用它做对比（见 UacMicDevice::Config::epAttributes）。
    VCAM_USBIPMIC_API void setEpAttributes(uint8_t attr);

    // 撤销音源（停止前的第一步）：之后的等时请求一律补静音。挂载前后都可调。
    // 【为什么单独导出】宿主停止服务的正确顺序是"先撤音源 → 停服务器等客户端
    // 线程退出 → 再摘设备"；setAudioPull 是服务器内部方法（不导出），宿主通过
    // 本方法完成第一步。见 UsbipMicApp 的 StopPool。
    VCAM_USBIPMIC_API void detachAudioSource();

    // ---- 网络麦克风扩展 ----
    // 自定义 PCM 提供者（S16 交错；返回实际写入字节数；0 = 没数据 → 补静音）。
    // 设置后内置合成音不再参与。挂载前后都可调用（线程安全）。
    VCAM_USBIPMIC_API void setPcmProvider(std::function<size_t(uint8_t*, size_t)> fn);

    // 音频文件音源（wav/mp3/aac/flac/mkv…，UTF-8 路径）：库内用 ffmpeg 解码 +
    // 重采样到本设备声明的采样率/声道，读完自动从头循环。与本地麦克风库
    //（MicDevice/mic_source）同一套做法。
    //   非空路径 = 设为音源文件（覆盖内置合成音）；【真正打开发生在开播时】
    //              （lazy：开播后第一次取数才打开，避免拖慢开流控制请求）
    //   空路径   = 清除文件音源（回落合成音），并立刻关闭已打开的文件
    // 【挂载前后都可调】线程安全。
    // 注意：本方法不再检查"能不能打开"（那时并不打开）—— 需要预检请用
    // probeAudioFile；能打开却解码失败时按合成音继续，并在开播日志里报错。
    VCAM_USBIPMIC_API bool setAudioFile(const std::string& utf8Path);

    // 探测音频文件的原始参数（只开容器读流信息，不解码）：成功返回 true 并把文件
    // 的采样率/声道/解码位深写给非空出参。界面用它按文件参数回填设置 —— 设备与
    // 文件一致就不用重采样（静态方法，不需要实例）。
    VCAM_USBIPMIC_API static bool probeAudioFile(const std::string& utf8Path,
                                                 int* rate, int* channels, int* bits);

    // 当前音量（0..100）/ 静音（主机经 UAC 改动后的最新值；未挂载 = 默认 100 / false）
    VCAM_USBIPMIC_API int  volumePercent() const;
    VCAM_USBIPMIC_API bool muted() const;

    // 等时数据统计（诊断）：自挂载以来累计交付的字节数与 URB 数。
    // 宿主界面显示"数据流"用 —— 数字不动 = 主机没在取数据或音源没给数据。
    VCAM_USBIPMIC_API void isoStats(uint64_t* bytes, uint64_t* urbs) const;

private:
    // 服务器在等时 IN URB 到达时调用的拉取入口：宿主提供者优先，否则音频文件 /
    // 合成音；最后统一施加音量 / 静音。【未开播时直接返回 0】—— 见类头说明。
    size_t pullPcm(uint8_t* dst, size_t bytes);
    // 服务器开播 / 关播通知（注册给 UsbipMicServer::setStreamCallback）。
    void onStreamChanged(bool on);
    // 开播后确保音频文件已打开（lazy；失败则记一次并回落合成音）。
    bool ensureFileOpen();

    std::shared_ptr<UsbipMicServer> m_server;
    int  m_idx = -1;
    uint8_t m_epAttr = 0x05;   // 等时 IN 端点 bmAttributes（setEpAttributes 可改）
    // 主机是否已开播（alt1）。只有 true 时才推数据、才打开音源文件。
    std::atomic<bool> m_onAir{false};

    // ---- 音源 ----
    // 合成音（正弦 / 静音）。按采样帧对齐、相位连续。
    class ToneSource;
    std::unique_ptr<ToneSource> m_tone;
    // 宿主 PCM 提供者（setPcmProvider 注入；取副本调用）
    std::mutex m_srcMx;
    std::function<size_t(uint8_t*, size_t)> m_userPull;
    // 音频文件音源：m_audioPath 是宿主设置的路径（开播时才真正打开成 m_file）。
    // m_file 在锁内取副本使用，旧源随引用归零关闭；均为锁内访问。
    std::string m_audioPath;                  // setAudioFile 记录；空 = 无文件音源
    std::shared_ptr<UsbipMicSource> m_file;   // 已打开的解码器（仅开播期间非空）
    bool m_fileFailed = false;                // 打开失败后不再反复重试（换路径才重置）
    // 本设备声明的采样率/声道（start 时记下，文件音源按它重采样）
    int m_rate = 48000;
    int m_channels = 2;
    // 主机音量 / 静音回调（setMicVolumeCallback 注入；转发给服务器 → 设备）
    std::mutex m_cbMx;
    std::function<void(int)> m_volCb;
};

} // namespace vcam
