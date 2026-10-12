/*
 * UsbipMicServer.cpp
 *
 * USB/IP TCP server for a pool of virtual UAC1 microphones.
 * OP phase lists N microphones; IMPORT binds the connection to one of them.
 * ISO streaming: each ISO IN URB is answered synchronously by pulling PCM
 * from that microphone's audio source.
 *
 * 与网络摄像头的 Usbip/UsbipServer.cpp 平行（骨架一致、按麦克风裁剪）：
 * 池元素换成 UacMicDevice、等时 IN 改为"按包拉取 PCM"、DEVLIST 的接口表
 * 填 AudioControl/AudioStreaming，其余（连接管理、tombstone 池、协议细节）
 * 与摄像头服务器同一套语义。
 */
#include "UsbipMicServer.h"

#include "UsbipProtocol.h"

#include <cstdio>
#include <cstring>
#include <algorithm>
#include <chrono>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mmsystem.h>   // timeBeginPeriod（高精度定时器不可用时的回退）
#include <mstcpip.h>    // tcp_keepalive / SIO_KEEPALIVE_VALS
#pragma comment(lib, "winmm.lib")
/* Win10 1803 (10.0.17134) 才有；老 SDK 头里没有，自己补一个。 */
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
#endif

using namespace usbip;

static int64_t nowMs()
{
    return (int64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

// 单调时钟（微秒）。steady_clock 在 Windows 上就是 QPC，够做音频节拍。
static int64_t nowUs()
{
    return (int64_t)std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

/* ---- 高精度等待（音频节拍的关键）----
 * 【为什么必须有】usbip-win 的 vhci 驱动不提供总线时间：GET_CURRENT_FRAME_NUMBER
 * 恒返回 0（driver/vhci/vhci_internal_ioctl.c）、QueryBusTime 直接失败
 * （driver/vhci/vhci_pnp_intf.c），并且 URB 的"完成时刻"就是 RET_SUBMIT 到达时刻
 * （vhci_urbr_fetch_iso.c + complete_urbr），传输还是"一个 URB 在飞"的 ping-pong
 * —— 于是 usbaudio.sys 只能把【服务器回复的时刻】当作设备时钟。
 * 换句话说：这边的交付节拍 = 主机的采样时钟。
 * Windows 默认定时器分辨率约 15.6ms，sleep_for(10ms) 实际会睡成 15.6ms 或抖动
 * 好几毫秒 → 10ms 周期抖 30%+，听感即"音质差、发飘、金属感"。
 * 这里优先用 Win10 1803+ 的【高分辨率可等待定时器】（不全局改系统定时器分辨率），
 * 最后 300µs 自旋收尾，实测可压到亚毫秒；老系统回落 timeBeginPeriod(1)。
 * 环境变量 VCAM_USBIPMIC_NO_HRWAIT=1 可强制走普通 sleep（A/B 对比诊断用）。 */
namespace {
class PreciseWaiter {
public:
    PreciseWaiter()
    {
#ifdef _WIN32
        if (!envSet("VCAM_USBIPMIC_NO_HRWAIT")) {
            m_timer = ::CreateWaitableTimerExW(nullptr, nullptr,
                          CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
            if (m_timer == nullptr)                     /* 老系统：回落 */
                m_beginPeriod = (::timeBeginPeriod(1) == TIMERR_NOERROR);
        }
#endif
    }
    ~PreciseWaiter()
    {
#ifdef _WIN32
        if (m_timer)
            ::CloseHandle(m_timer);
        if (m_beginPeriod)
            ::timeEndPeriod(1);
#endif
    }
    // 睡到绝对时刻 targetUs（nowUs() 基准）。宁可稍晚，绝不早退。
    void waitUntil(int64_t targetUs)
    {
        for (;;) {
            const int64_t left = targetUs - nowUs();
            if (left <= 0)
                return;
            if (left > kSpinUs) {
                /* 单次睡眠【封顶】kMaxSleepUs，剩余留给下一轮重新对齐。
                 * 为什么不全睡到底：Windows 的可等待定时器 / Sleep 都会睡过头
                 * （实测高分辨率定时器也能晚 ~1ms），一次睡太久的误差无法补救；
                 * 短睡 + 轮询每轮重新计算 left，最终误差只剩"最后一次睡眠的过量"，
                 * 实测 avg 偏差 ≈0、max <1ms。
                 * 相对时间单位是【100ns】：1µs = 10 个 100ns（别写成 /10）。 */
                long long sleepUs = left - kSpinUs;
                if (sleepUs > kMaxSleepUs)
                    sleepUs = kMaxSleepUs;
#ifdef _WIN32
                if (m_timer) {
                    LARGE_INTEGER due;
                    due.QuadPart = -(LONGLONG)(sleepUs * 10);
                    if (::SetWaitableTimer(m_timer, &due, 0, nullptr, nullptr, FALSE)) {
                        ::WaitForSingleObject(m_timer, INFINITE);
                        continue;
                    }
                }
#endif
                std::this_thread::sleep_for(std::chrono::microseconds(sleepUs));
            } else {
#ifdef _WIN32
                ::SwitchToThread();    /* 亚毫秒自旋（约 300µs/10ms = 3% 单核） */
#else
                std::this_thread::yield();
#endif
            }
        }
    }
private:
    static const int64_t kSpinUs = 300;
    // 单次睡眠时长上限（µs）：定时器睡过头的量随单次时长增长（实测睡 1ms 能晚
    // 到 4ms 级），所以宁可多轮几次，每次只sleep一小段（见 waitUntil）。
    static const int64_t kMaxSleepUs = 200;
    static bool envSet(const char* name)
    {
#ifdef _WIN32
        return ::GetEnvironmentVariableA(name, nullptr, 0) > 0;
#else
        (void)name;
        return false;
#endif
    }
#ifdef _WIN32
    HANDLE m_timer = nullptr;
    bool   m_beginPeriod = false;
#endif
};

PreciseWaiter& waiter()
{
    static PreciseWaiter w;
    return w;
}
} // namespace

namespace {

uint32_t r32(const uint8_t* p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return ntohl(v);
}

void w32(uint8_t* p, uint32_t v)
{
    uint32_t x = htonl(v);
    memcpy(p, &x, 4);
}

} // namespace

UsbipMicServer::UsbipMicServer(uint16_t port) : m_port(port)
{
}

UsbipMicServer::~UsbipMicServer()
{
    stop();
}

// ------------------------------------------------------------------
// 池管理
// ------------------------------------------------------------------
int UsbipMicServer::addMic(const UacMicDevice::Config& cfg)
{
    auto dev = std::make_unique<UacMicDevice>(cfg);
    auto st  = std::make_unique<MicStream>();
    TrimPool();   // 先把尾部空槽收掉，新麦克风尽量复用低位索引
    std::lock_guard<std::mutex> lk(m_poolMutex);
    int idx = (int)m_devs.size();
    m_devs.push_back(std::move(dev));
    m_streams.push_back(std::move(st));
    return idx;
}

bool UsbipMicServer::removeMic(int idx)
{
    if (idx < 0 || idx >= (int)m_devs.size())
        return false;
    {
        std::lock_guard<std::mutex> lk(m_poolMutex);
        // 置空槽（tombstone）而非 erase：其它麦克风的索引保持不变，已建立
        // 连接的客户端 socket 不受影响；目标麦克风的后续 URB 收到 EPIPE。
        // DEVLIST/IMPORT 按"非空紧凑编号"跳过空槽。
        m_devs[idx].reset();
        m_streams[idx].reset();
    }
    TrimPool();
    return true;
}

void UsbipMicServer::TrimPool()
{
    // 回收【尾部】空槽。
    //
    // tombstone 本身必须保留（中间槽一动，其它麦克风的索引和已建立的 socket
    // 全错位），但尾部空槽没有任何设备占用，不回收的话每次挂卸都让两个 vector
    // 永久 +1。只在【当前没有 usbip 客户端连接】时才收：槽位被回收后若新麦克风
    // 复用了同一个索引，残留客户端（Conn.mic 仍指向该索引）的下一次请求会打到
    // 新设备上。没有客户端时这个风险不存在。
    bool anyClient;
    {
        std::lock_guard<std::mutex> lk(m_clientMtx);
        anyClient = m_activeClients > 0;
    }
    if (anyClient)
        return;

    std::lock_guard<std::mutex> lk(m_poolMutex);
    while (!m_devs.empty() && !m_devs.back())
    {
        m_devs.pop_back();
        m_streams.pop_back();
    }
}

void UsbipMicServer::setAudioPull(int idx, std::function<size_t(uint8_t*, size_t)> pull)
{
    std::lock_guard<std::mutex> lk(m_poolMutex);
    if (idx < 0 || idx >= (int)m_streams.size() || !m_streams[idx])
        return;
    std::lock_guard<std::mutex> slk(m_streams[idx]->lock);
    m_streams[idx]->pull = std::move(pull);
}

void UsbipMicServer::setStreamCallback(int idx, std::function<void(bool)> cb)
{
    std::lock_guard<std::mutex> lk(m_poolMutex);
    if (idx < 0 || idx >= (int)m_streams.size() || !m_streams[idx])
        return;
    std::lock_guard<std::mutex> slk(m_streams[idx]->lock);
    m_streams[idx]->streamCb = std::move(cb);
}

int UsbipMicServer::deviceVolumePercent(int idx) const
{
    std::lock_guard<std::mutex> lk(m_poolMutex);
    if (idx < 0 || idx >= (int)m_devs.size() || !m_devs[idx])
        return 100;
    return m_devs[idx]->volumePercent();
}

bool UsbipMicServer::deviceMuted(int idx) const
{
    std::lock_guard<std::mutex> lk(m_poolMutex);
    if (idx < 0 || idx >= (int)m_devs.size() || !m_devs[idx])
        return false;
    return m_devs[idx]->muted();
}

void UsbipMicServer::setDeviceVolumePercent(int idx, int percent)
{
    std::lock_guard<std::mutex> lk(m_poolMutex);
    if (idx < 0 || idx >= (int)m_devs.size() || !m_devs[idx])
        return;
    m_devs[idx]->setVolumePercent(percent);
}

void UsbipMicServer::setDeviceVolumeCallback(int idx, std::function<void(int)> cb)
{
    std::lock_guard<std::mutex> lk(m_poolMutex);
    if (idx < 0 || idx >= (int)m_devs.size() || !m_devs[idx])
        return;
    m_devs[idx]->setVolumeCallback(std::move(cb));
}

void UsbipMicServer::deviceIsoStats(int idx, uint64_t* bytes, uint64_t* urbs) const
{
    std::lock_guard<std::mutex> lk(m_poolMutex);
    if (bytes) *bytes = 0;
    if (urbs)  *urbs = 0;
    if (idx < 0 || idx >= (int)m_streams.size() || !m_streams[idx])
        return;
    if (bytes) *bytes = m_streams[idx]->isoBytes.load();
    if (urbs)  *urbs = m_streams[idx]->isoUrbs.load();
}

void UsbipMicServer::log(const std::string& msg)
{
    if (m_log)
        m_log(msg);
}

// ------------------------------------------------------------------
// socket 基础
// ------------------------------------------------------------------
bool UsbipMicServer::recvFull(net::socket_t s, void* buf, int len)
{
    char* p = (char*)buf;
    while (len > 0) {
        int r = recv(s, p, len, 0);
        if (r <= 0)
            return false;
        p += r;
        len -= r;
    }
    return true;
}

bool UsbipMicServer::sendAll(net::socket_t s, const void* buf, int len)
{
    const char* p = (const char*)buf;
    while (len > 0) {
        int r = send(s, p, len, 0);
        if (r <= 0)
            return false;
        p += r;
        len -= r;
    }
    return true;
}

bool UsbipMicServer::sendOpReply(net::socket_t s, uint16_t code,
                                 const uint8_t* payload, int payloadLen)
{
    std::vector<uint8_t> buf(8 + payloadLen);
    buf[0] = (uint8_t)(VERSION >> 8);
    buf[1] = (uint8_t)(VERSION & 0xFF);
    buf[2] = (uint8_t)(code >> 8);
    buf[3] = (uint8_t)(code & 0xFF);
    w32(buf.data() + 4, 0); /* status */
    if (payloadLen > 0)
        memcpy(buf.data() + 8, payload, payloadLen);
    return sendAll(s, buf.data(), (int)buf.size());
}

void UsbipMicServer::fillUdev(uint8_t* p, const UacMicDevice& dev,
                              uint32_t busnum, uint32_t devnum)
{
    memset(p, 0, sizeof(usb_device));
    char busid[32];
    snprintf(busid, sizeof(busid), "1-%u", devnum);
    snprintf((char*)p, 256, "/sys/devices/platform/vcambus/usb1/%s", busid);
    snprintf((char*)p + 256, 32, "%s", busid);
    w32(p + 288, busnum);
    w32(p + 292, devnum);
    w32(p + 296, dev.speed());
    {
        uint16_t v;
        v = htons(dev.idVendor());  memcpy(p + 300, &v, 2);
        v = htons(dev.idProduct()); memcpy(p + 302, &v, 2);
        v = htons(dev.bcdDevice()); memcpy(p + 304, &v, 2);
    }
    p[306] = dev.devClass();      /* 0xEF: Misc（IAD 设备要求） */
    p[307] = dev.devSubClass();   /* 0x02: Common */
    p[308] = dev.devProtocol();   /* 0x01: IAD */
    p[309] = 1;     /* bConfigurationValue */
    p[310] = 1;     /* bNumConfigurations */
    p[311] = (uint8_t)dev.numInterfaces();  /* AC + AS */
}

/* sendRetSubmit: 48-byte header + data (+ iso descriptors) */
bool UsbipMicServer::sendRetSubmit(Conn* c, const uint8_t* cmd, int status,
                                   const uint8_t* data, int actual,
                                   const std::vector<iso_packet_descriptor>* iso)
{
    std::vector<uint8_t> out(48 + actual);
    memset(out.data(), 0, 48);
    w32(out.data() + 0, RET_SUBMIT);
    memcpy(out.data() + 4,  cmd + 4,  4); /* seqnum (net) */
    memcpy(out.data() + 8,  cmd + 8,  4); /* devid  (net) */
    memcpy(out.data() + 16, cmd + 16, 4); /* ep     (net) */
    w32(out.data() + 20, (uint32_t)status);
    w32(out.data() + 24, (uint32_t)actual);

    if (iso) {
        w32(out.data() + 32, (uint32_t)iso->size());
        size_t base = 48 + actual;
        out.resize(base + iso->size() * 16);
        for (size_t i = 0; i < iso->size(); i++) {
            uint8_t* d = out.data() + base + i * 16;
            w32(d + 0,  (*iso)[i].offset);
            w32(d + 4,  (*iso)[i].length);
            w32(d + 8,  (*iso)[i].actual_length);
            w32(d + 12, (*iso)[i].status);
        }
    } else {
        w32(out.data() + 32, 0); /* non-iso */
    }

    if (actual > 0 && data)
        memcpy(out.data() + 48, data, actual);
    return sendAll(c->sock, out.data(), (int)out.size());
}

// ------------------------------------------------------------------
// ep0 控制传输
// ------------------------------------------------------------------
void UsbipMicServer::handleControl(Conn* c, const uint8_t* h,
                                   const uint8_t* ctrlOut, size_t ctrlOutLen)
{
    if (c->mic < 0 || c->mic >= (int)m_devs.size() ||
        !m_devs[c->mic] || !m_streams[c->mic]) {
        sendRetSubmit(c, h, -EPIPE_LNX, nullptr, 0);
        return;
    }
    const uint8_t* setup = h + 40;
    uint8_t data[512];
    size_t outLen = 0;
    // ctrlOut = OUT 方向控制传输的载荷（音量 / 静音 SET_CUR 就在这里 ——
    // 拿不到它就只能"吞掉"主机的设置，音量滑块永远同步不回来）。
    int st = m_devs[c->mic]->handleSetup(setup, ctrlOut, ctrlOutLen,
                                         data, sizeof(data), &outLen);

    /* 诊断：控制请求明细（前 64 条 —— usbaudio 的开流序列只有几十条），
     * 这是排查"主机开了流却不取数据"的第一手材料（能看清它问了什么、
     * 我们答了什么，例如采样率 SET_CUR 是否被 STALL 掉了）。 */
    if (c->ctrlLogged < 64) {
        ++c->ctrlLogged;
        char tmp[220];
        snprintf(tmp, sizeof(tmp),
                 "[usbipmic] mic%d ctrl: bmReq=%02X bReq=%02X wValue=%04X wIndex=%04X "
                 "wLen=%u in=%zu -> st=%d out=%zu",
                 c->mic, setup[0], setup[1],
                 (unsigned)(setup[2] | (setup[3] << 8)),
                 (unsigned)(setup[4] | (setup[5] << 8)),
                 (unsigned)(setup[6] | (setup[7] << 8)),
                 ctrlOutLen, st, outLen);
        log(tmp);
    }

    // "主机是否在播放"：UAC 的判定是 SET_INTERFACE(AS, alt1) 开流 / alt0 停流
    //（由 UacMicDevice::isStreamStart / isStreamStop 给出）。
    MicStream& s = *m_streams[c->mic];
    // 配量状态随开流/停流重置（每次 alt1 都是新的一段流）。
    auto resetBudget = [&s]() {
        std::lock_guard<std::mutex> lk(s.lock);
        s.nextDueUs     = 0;
        s.lastDeliverUs = 0;
        s.jitMinUs = s.jitMaxUs = s.jitSumUs = 0;
        s.jitCnt   = 0;
    };
    // 开播 / 关播：置状态、重置节流、通知宿主（打开 / 关闭音源文件）。
    // 回调【取副本后在锁外】调用 —— 回调里可能做耗时操作（打开解码器），
    // 也可能回到本对象的 API（持锁调用会自锁）。
    auto notifyStream = [&](bool on) {
        std::function<void(bool)> cb;
        {
            std::lock_guard<std::mutex> lk(s.lock);
            cb = s.streamCb;
        }
        if (cb)
            cb(on);
    };
    if (m_devs[c->mic]->isStreamStart(setup)) {
        if (!s.streaming.exchange(true)) {
            resetBudget();
            char tmp[80];
            snprintf(tmp, sizeof(tmp), "[usbipmic] mic%d STREAM START", c->mic);
            log(tmp);
            notifyStream(true);
        }
    } else if (m_devs[c->mic]->isStreamStop(setup)) {
        if (s.streaming.exchange(false)) {
            resetBudget();
            char tmp[80];
            snprintf(tmp, sizeof(tmp), "[usbipmic] mic%d STREAM STOP", c->mic);
            log(tmp);
            notifyStream(false);
        }
    }

    sendRetSubmit(c, h, st, outLen ? data : nullptr, (int)outLen);
}

// ------------------------------------------------------------------
// 音频等时 IN
// ------------------------------------------------------------------
void UsbipMicServer::handleAudioIsoIn(Conn* c, const uint8_t* h,
                                      const uint8_t* isoDesc, int numPackets)
{
    if (c->mic < 0 || c->mic >= (int)m_devs.size() ||
        !m_devs[c->mic] || !m_streams[c->mic]) {
        sendRetSubmit(c, h, -EPIPE_LNX, nullptr, 0);
        return;
    }
    MicStream& s = *m_streams[c->mic];
    // 每包负载 = 设备的"每毫秒字节数"（与描述符 wMaxPacketSize 一致）
    const uint32_t pktSize = m_devs[c->mic]->isoPacketSize();
    if (numPackets <= 0)
        numPackets = 1;

    /* 【bInterval>1 的关键差异 —— 摄像头端点没有这个问题】
     * Windows 的 ISO URB 包描述符按【microframe】排（HS 下 125µs 一个槽）；
     * 本端点 bInterval=4（1ms 服务间隔），主机每 8 个 microframe 才调度一个
     * 真实事务 —— 其余槽在客户端发来的 isoDesc 里 length 是 0。
     * 【只对 length>0 的包给数据】：否则数据率会错 8 倍（例如 64 槽全填满 =
     * 把 8ms 的量按 64 包交付），usbaudio.sys 那侧直接废掉这条流 —— 表现就是
     * "设备在、流在、就是没声音"。
     * （摄像头端点 bInterval=1，每 microframe 一包、槽 == 事务，所以
     * Usbip/UsbipServer 的 handleIsoIn 可以每包都给，没有这个坑。） */
    size_t want = 0;
    int activePk = 0;
    for (int i = 0; i < numPackets; i++) {
        uint32_t len = pktSize;
        if (isoDesc)
            len = r32(isoDesc + (size_t)i * 16 + 4);
        if (len == 0)
            continue;                       // 空槽（未被调度的 microframe）
        if (len > pktSize)
            len = pktSize;
        want += (size_t)len;
        activePk++;
    }
    const int32_t tlen = (int32_t)r32(h + 24);
    if (want == 0 && tlen > 0) {
        /* 客户端的包描述不带 length 语义（全 0 但 buffer 非空）→ 按传输长度给 */
        want = (size_t)tlen;
    }
    if (tlen > 0 && (size_t)tlen < want)
        want = (size_t)tlen;

    /* ---- 交付节流（关键，不要退回"URB 一到就给足、立即回复"）----
     * 端点 bmAttributes = 0x05（等时 + 异步 + bSynchAddress=0 无反馈端点）→
     * usbaudio.sys 只能把【数据到达】当作设备时钟：我们回多快，它就播多快。
     * 【实测】无节流时 2 秒录音写出 25.9 秒数据（快放 8~13 倍、音调明显偏高）；
     * 反过来"少给"更糟：URB 拿到近似空包 → ~15µs 后又来要 → 全是空包 =
     * 基本静音（实测 wav 只剩 0.5 秒）。
     * 正确做法：照旧【给满】每次请求（不欠载），但让"已交付内容的时长"跟随
     * 真实时间 —— 跑在实时之前就 sleep 到它该到的时刻。稳态下每个 URB 都是
     * 满包、平均交付速率 = 每毫秒字节数（= 真实物理麦克风上 ADC 的行为）。
     * 异步端点下主机不给自己节奏，节奏只能由我们提供。 */
    int64_t waitUs = 0;      /* 诊断：本次实际等待时长 */
    {
        const int64_t t0 = nowUs();
        /* 本次交付内容对应的时长（微秒）：pktSize 是【每毫秒】字节数
         * （192 @48k/2ch/16bit），所以 want 字节 = want/pktSize 毫秒
         * = want × 1000 / pktSize 微秒（1920B → 10ms → 10000µs）。
         * 【别再写成 ×1000000】那等于把 10ms 当成 10 秒，目标时刻全部被
         * 20ms 上限封顶，交付速率直接掉到实时的一半以下（踩过）。 */
        const int64_t contentUs = (int64_t)((uint64_t)want * 1000ull
                                            / (uint64_t)pktSize);
        int64_t targetUs = 0;
        {
            std::lock_guard<std::mutex> lk(s.lock);
            /* 【按墙上时间对齐的内容进度】目标 = nextDueUs（绝对时刻）。
             * 每交付一次就 += 本次内容时长 ⇒ 长期速率恒等于实时、不漂移；
             * 落后太多（主机长时间停顿）就拉回当前，避免"追赶风暴"。 */
            if (s.nextDueUs == 0)
                s.nextDueUs = t0 + 2000;               /* 2ms 起步预缓冲 */
            if (s.nextDueUs < t0 - 50000)
                s.nextDueUs = t0;
            targetUs = s.nextDueUs;
            if (targetUs < t0)
                targetUs = t0;                         /* 已经落后：不等待 */
            else if (targetUs - t0 > 20000)
                targetUs = t0 + 20000;                 /* 上限 20ms：防积压、防卡 stop */
        }
        waitUs = targetUs - t0;
        /* 【高精度等待】普通 sleep 受 ~15.6ms 定时器分辨率限制，抖动会直接
         * 变成主机侧的采样时钟晃动 —— 见文件头 PreciseWaiter 的说明。 */
        if (waitUs > 0)
            waiter().waitUntil(targetUs);
        {
            std::lock_guard<std::mutex> lk(s.lock);
            s.nextDueUs += contentUs;                  /* 内容进度按绝对时刻推进 */
            const int64_t nowU = nowUs();
            /* 节拍诊断：实际交付间隔 - 应有间隔（这个偏差就是主机的时钟误差） */
            if (s.lastDeliverUs != 0 && contentUs > 0) {
                const int64_t d = (nowU - s.lastDeliverUs) - contentUs;
                if (s.jitCnt == 0 || d < s.jitMinUs) s.jitMinUs = d;
                if (s.jitCnt == 0 || d > s.jitMaxUs) s.jitMaxUs = d;
                s.jitSumUs += d;
                s.jitCnt++;
            }
            s.lastDeliverUs = nowU;
        }
    }

    std::function<size_t(uint8_t*, size_t)> pull;
    {
        std::lock_guard<std::mutex> lk(s.lock);
        pull = s.pull;   // 取副本：调用期间不持锁（提供者可能自己加锁/阻塞）
    }

    /* 取 PCM。语义与本地麦克风库一致：
     *  - 提供者按自己的分片粒度给数，一次可能只给几毫秒 —— 所以【循环取】到填满，
     *    只取一次的话差额会被补成静音，听感断续（"一卡一卡的"）。
     *  - 返回 0 = 当前确实没内容 → 剩余部分补静音。等时包必须满载：主机是按
     *    包推进播放头的，短包会被当成"设备欠载"，声音会停等。 */
    std::vector<uint8_t> payload(want, 0);
    size_t got = 0;
    while (got < want && pull) {
        const size_t n = pull(payload.data() + got, want - got);
        if (n == 0)
            break;
        got += (n > (want - got)) ? (want - got) : n;
    }
    c->statBytes += got;
    s.isoUrbs.fetch_add(1);
    s.isoBytes.fetch_add((uint64_t)got);   // 诊断：界面"数据流"用它
    /* 诊断：首次 + 每 256 个 URB 打一条。远端"没声音"时先看这里：
     *   active=0        → 客户端的包描述没有 length 语义（看 want 兜底值）
     *   got=0           → 音源没给数据（合成音/provider 问题）
     *   got 远小于 want → 音源欠载（读文件卡顿 / 解码跟不上） */
    if ((++c->statIsoReq & 0x3F) == 1) {   /* 每 64 个 URB 一条（抖动诊断需要样本） */
        char tmp[200];
        snprintf(tmp, sizeof(tmp),
                 "[usbipmic] mic%d ISO IN: numpkt=%d active=%d tlen=%d want=%zu got=%zu wait=%lldus",
                 c->mic, numPackets, activePk, (int)tlen, want, got, (long long)waitUs);
        log(tmp);
        /* 节拍诊断（256 个 URB 汇总一次）：实际交付间隔与应有间隔的偏差。
         * 主机把我们的交付节奏当设备时钟 → 这些数字直接对应听感抖动。 */
        int64_t jmin = 0, jmax = 0, jsum = 0;
        uint64_t jn = 0;
        {
            std::lock_guard<std::mutex> lk(s.lock);
            jmin = s.jitMinUs; jmax = s.jitMaxUs; jsum = s.jitSumUs; jn = s.jitCnt;
            s.jitMinUs = s.jitMaxUs = s.jitSumUs = 0;
            s.jitCnt = 0;
        }
        if (jn >= 32) {
            char t2[192];
            snprintf(t2, sizeof(t2),
                     "[usbipmic] mic%d 节拍偏差us: min=%lld max=%lld avg=%lld (n=%llu)",
                     c->mic, (long long)jmin, (long long)jmax,
                     (long long)(jsum / (int64_t)jn), (unsigned long long)jn);
            log(t2);
        }
    }

    std::vector<iso_packet_descriptor> iso;
    iso.reserve((size_t)numPackets);
    size_t off = 0;
    for (int i = 0; i < numPackets; i++) {
        iso_packet_descriptor d;
        // usbip-win2's validate() requires the reply's isochronous packet
        // offset to EQUAL the URB's IsoPacket Offset (what it sent us in the
        // CMD_SUBMIT isoDesc) —— 必须回显客户端给的 offset。
        // 空槽（length==0）回 actual_length=0，与"未被调度的 microframe"一致。
        uint32_t len = pktSize;
        if (isoDesc) {
            const uint8_t* src = isoDesc + (size_t)i * 16;
            d.offset = (uint32_t)r32(src + 0);
            len      = (uint32_t)r32(src + 4);
        } else {
            d.offset = (uint32_t)off;
        }
        if (len > pktSize)
            len = pktSize;
        d.length = len;
        size_t chunk = 0;
        if (len > 0 && off < payload.size())
            chunk = std::min<size_t>((size_t)len, payload.size() - off);
        d.actual_length = (uint32_t)chunk;
        d.status = 0;
        iso.push_back(d);
        off += chunk;
    }

    sendRetSubmit(c, h, 0, payload.data(), (int)payload.size(), &iso);
}

void UsbipMicServer::handleCmd(Conn* c, const uint8_t* h,
                               const uint8_t* isoDesc, int numpk,
                               const uint8_t* ctrlOut, size_t ctrlOutLen)
{
    uint32_t dir = r32(h + 12);
    uint32_t ep  = r32(h + 16);

    /* 诊断：每个 URB 的最基本信息（前 32 条 + 之后每 256 条一条）。
     * "主机开了流却不取数据"时这里【一条都没有】—— 那问题在主机/驱动侧，
     * 不在数据路径。 */
    if (c->urbLogged < 32 || (c->statIsoReq != 0 && (c->statIsoReq % 256) == 0)) {
        ++c->urbLogged;
        char tmp[200];
        snprintf(tmp, sizeof(tmp),
                 "[usbipmic] mic%d URB: ep=%u dir=%s tlen=%d numpkt=%d",
                 c->mic, ep, dir == EP_DIR_IN ? "IN" : "OUT",
                 (int)r32(h + 24), (int)r32(h + 32));
        log(tmp);
    }

    if (ep == 0) {
        handleControl(c, h, ctrlOut, ctrlOutLen);
        return;
    }
    // 【用"端点号"比较，不带 0x80 方向位】见 UacMicDevice::kEpIsoInNum 说明
    if (ep == UacMicDevice::kEpIsoInNum && dir == EP_DIR_IN) {
        handleAudioIsoIn(c, h, isoDesc, numpk);
        return;
    }
    {
        char tmp[160];
        snprintf(tmp, sizeof(tmp),
                 "[usbipmic] mic%d SUBMIT ep=%u dir=%s tlen=%d numpkt=%d fl=%08X -> EPIPE",
                 c->mic, ep, dir == EP_DIR_IN ? "IN" : "OUT",
                 (int)r32(h + 24), (int)r32(h + 32), (unsigned)r32(h + 20));
        log(tmp);
    }
    sendRetSubmit(c, h, -EPIPE_LNX, nullptr, 0);
}

// ------------------------------------------------------------------
// 客户端连接主循环
// ------------------------------------------------------------------
void UsbipMicServer::clientLoop(Conn* c)
{
    uint8_t h[48];

    log("[usbipmic] client connected");

    /* ---- OP phase ---- */
    for (;;) {
        uint8_t oc[8];
        // 【正常路径】usbip list 只看设备列表，读完 DEVLIST 就断开连接；
        // 只有 attach 才会继续发 OP_REQ_IMPORT。这里不打"失败"，免得误会。
        if (!recvFull(c->sock, oc, 8)) {
            log("[usbipmic] client disconnected (list done / no import)");
            goto done;
        }
        uint16_t version = (uint16_t)((oc[0] << 8) | oc[1]);
        uint16_t code    = (uint16_t)((oc[2] << 8) | oc[3]);
        if (version != VERSION) {
            log("[usbipmic] bad version, closing");
            goto done;
        }
        if (code == OP_REQ_DEVLIST) {
            log("[usbipmic] OP_REQ_DEVLIST");
            // Build: ndev(4) + N * (usb_device(312) + 2*usb_interface(4))
            // 跳过空槽（已移除的麦克风），busid 按"第 k 个非空"紧凑编号，
            // 与 OP_REQ_IMPORT 的匹配规则一致。
            size_t ndev = 0;
            std::vector<uint8_t> buf;
            {
                std::lock_guard<std::mutex> lk(m_poolMutex);
                for (auto& d : m_devs)
                    if (d) ndev++;
                buf.resize(4 + ndev * (sizeof(usb_device) + 2 * sizeof(usb_interface)), 0);
                w32(buf.data(), (uint32_t)ndev);
                size_t o = 4;
                uint32_t devnum = 1;
                for (size_t i = 0; i < m_devs.size(); i++) {
                    if (!m_devs[i])
                        continue;
                    fillUdev(buf.data() + o, *m_devs[i], 1, devnum);
                    // 接口表：接口 0 = AudioControl(0x01/01)，接口 1 = AudioStreaming(0x01/02)
                    uint8_t* ifs = buf.data() + o + sizeof(usb_device);
                    m_devs[i]->ifaceInfo(0, ifs);
                    m_devs[i]->ifaceInfo(1, ifs + 4);
                    o += sizeof(usb_device) + 2 * sizeof(usb_interface);
                    devnum++;
                }
            }
            if (!sendOpReply(c->sock, OP_REP_DEVLIST, buf.data(), (int)buf.size()))
                goto done;
        } else if (code == OP_REQ_IMPORT) {
            char busid[BUS_ID_SIZE];
            memset(busid, 0, sizeof(busid));
            if (!recvFull(c->sock, busid, sizeof(busid)))
                goto done;
            {
                char tmp[64];
                snprintf(tmp, sizeof(tmp), "[usbipmic] OP_REQ_IMPORT busid='%s'", busid);
                log(tmp);
            }
            // Match busid "1-N" -> N-th non-empty slot (tombstone pool)
            int mic = -1;
            uint8_t udev[312];
            {
                std::lock_guard<std::mutex> lk(m_poolMutex);
                unsigned want = 0;
                if (sscanf(busid, "1-%u", &want) != 1 || want == 0)
                    want = 1; // tolerate single-device busid variant "1-0"
                unsigned n = 0;
                for (size_t i = 0; i < m_devs.size(); i++) {
                    if (!m_devs[i])
                        continue;
                    if (++n == want) { mic = (int)i; break; }
                }
                if (mic >= 0 && mic < (int)m_streams.size() && m_streams[mic]) {
                    m_streams[mic]->activeClients++;
                    m_streams[mic]->lastActivityMs.store(nowMs());
                    fillUdev(udev, *m_devs[mic], 1, want);
                } else {
                    mic = -1;
                }
            }
            if (mic < 0) {
                log("[usbipmic] unknown busid, refusing import");
                goto done;
            }
            c->mic = mic;
            if (!sendOpReply(c->sock, OP_REP_IMPORT, udev, sizeof(udev)))
                goto done;
            log("[usbipmic] imported mic" + std::to_string(mic));
            break; /* -> URB phase */
        } else {
            log("[usbipmic] unknown OP code, closing");
            goto done;
        }
    }

    log("[usbipmic] URB phase started (mic" + std::to_string(c->mic) + ")");

    /* ---- URB phase ---- */
    for (;;) {
        uint32_t code;
        if (!recvFull(c->sock, h, 4))
            break;
        code = r32(h);
        // 收到客户端 URB 数据即刷新活动时间（用于 detach / 停止播放检测）
        if (c->mic >= 0) {
            std::lock_guard<std::mutex> lk(m_poolMutex);
            if (c->mic < (int)m_streams.size() && m_streams[c->mic])
                m_streams[c->mic]->lastActivityMs.store(nowMs());
        }

        if (code == CMD_SUBMIT) {
            if (!recvFull(c->sock, h + 4, 44))
                break;
            int32_t tlen = (int32_t)r32(h + 24);
            uint32_t dir = r32(h + 12);
            int32_t numpk = (int32_t)r32(h + 32);
            // 控制传输（ep0）OUT 方向的载荷要留给 handleSetup —— UAC 的音量 /
            // 静音 SET_CUR 数据就在里面。其它端点照旧读掉丢弃（4096 上限防异常长度）。
            std::vector<uint8_t> ctrlOut;
            if (!dir && tlen > 0) {
                const uint32_t ep = r32(h + 16);
                if (ep == 0 && tlen <= 4096) {
                    ctrlOut.assign((size_t)tlen, 0);
                    if (!recvFull(c->sock, ctrlOut.data(), (int)ctrlOut.size()))
                        goto done;
                } else {
                    uint8_t tmp[512];
                    int rem = tlen;
                    while (rem > 0) {
                        int n = rem > (int)sizeof(tmp) ? (int)sizeof(tmp) : rem;
                        if (!recvFull(c->sock, tmp, n))
                            goto done;
                        rem -= n;
                    }
                }
            }
            std::vector<uint8_t> isoDesc;
            if (numpk > 0 && numpk <= 1024) {
                isoDesc.resize((size_t)numpk * 16);
                if (!recvFull(c->sock, isoDesc.data(), (int)isoDesc.size()))
                    goto done;
            }
            handleCmd(c, h, isoDesc.empty() ? nullptr : isoDesc.data(), numpk,
                      ctrlOut.empty() ? nullptr : ctrlOut.data(), ctrlOut.size());
        } else if (code == CMD_UNLINK) {
            /* 【CMD_UNLINK 与 CMD_SUBMIT 同为 48 字节】usbip 的包头是
             *   base(20 字节) + union(cmd_submit 28 / ret_submit 20 /
             *   cmd_unlink 4 / ret_unlink 4)，union 取最大成员 → 整个头固定
             * 48 字节，客户端按 sizeof(usbip_header) 收发（见 usbip-win2 的
             * include/usbip_proto.h）。
             * 原实现只读 4+20=24 字节 —— 少读 24 → 字节流错位：下一次会把
             * SUBMIT 头里的 tlen 当命令读（日志 "unknown command 0x00000780"
             * 就是 tlen=1920 的大端），随后连接被关、播放中断。
             * 摄像头那条路几乎不发 UNLINK 所以没暴露；音频客户端（PotPlayer）
             * 在取消/重提交 URB 时会发。 */
            if (!recvFull(c->sock, h + 4, 44))   // 48 = 4 + 44
                break;
            // RET_UNLINK 同样 48 字节：base(20) + status(4) + 24 字节占位
            uint8_t rep[48];
            memset(rep, 0, sizeof(rep));
            w32(rep + 0, RET_UNLINK);
            memcpy(rep + 4, h + 4, 4);   // seqnum
            memcpy(rep + 8, h + 8, 4);   // devid
            w32(rep + 20, 0);            // status（base 之后第一个字段）
            if (!sendAll(c->sock, rep, sizeof(rep)))
                break;
        } else if (code == 0xFFFF) {         // USBIP_RESET_DEV（客户端重置设备）
            /* 同样是 48 字节头；回一个 status=0 的 RET_SUBMIT 即可 */
            if (!recvFull(c->sock, h + 4, 44))
                break;
            uint8_t rep[48];
            memset(rep, 0, sizeof(rep));
            w32(rep + 0, RET_SUBMIT);
            memcpy(rep + 4, h + 4, 4);
            memcpy(rep + 8, h + 8, 4);
            w32(rep + 20, 0);
            if (!sendAll(c->sock, rep, sizeof(rep)))
                break;
        } else {
            char tmp[96];
            snprintf(tmp, sizeof(tmp), "[usbipmic] unknown command 0x%08X, closing", code);
            log(tmp);
            break;
        }
    }

done:
    if (c->mic >= 0) {
        std::lock_guard<std::mutex> lk(m_poolMutex);
        if (c->mic < (int)m_streams.size() && m_streams[c->mic]) {
            m_streams[c->mic]->activeClients--;
            m_streams[c->mic]->streaming.store(false); // connection gone -> not streaming
        }
    }
    log("[usbipmic] connection closed");
    net::close(c->sock);
}

void UsbipMicServer::acceptLoop()
{
    while (!m_stop.load()) {
        net::socket_t cl = accept(m_listen, nullptr, nullptr);
        if (cl == net::kInvalidSocket) {
            if (m_stop.load())
                break;
            net::sleep_ms(10);
            continue;
        }
        {
            int on = 1;
            setsockopt(cl, IPPROTO_TCP, TCP_NODELAY, (const char*)&on, sizeof(on));
            // TCP keepalive：客户端进程退出/系统断开时几秒内检测到连接失效，
            // recv 报错让 activeClients 及时归零。
            setsockopt(cl, SOL_SOCKET, SO_KEEPALIVE, (const char*)&on, sizeof(on));
            tcp_keepalive ka;
            memset(&ka, 0, sizeof(ka));
            ka.onoff = 1;
            ka.keepalivetime = 2000;      // 空闲 2 秒后开始探测
            ka.keepaliveinterval = 1000;  // 探测间隔 1 秒
            DWORD nbytes = 0;
            WSAIoctl(cl, SIO_KEEPALIVE_VALS, &ka, sizeof(ka), nullptr, 0, &nbytes, nullptr, nullptr);
        }
        {
            std::lock_guard<std::mutex> lk(m_clientMtx);
            m_clients.push_back(cl);
            ++m_activeClients;
        }
        std::thread t([this, cl]() {
            Conn c;
            c.sock = cl;
            c.mic  = -1;
            clientLoop(&c);
            {
                std::lock_guard<std::mutex> lk(m_clientMtx);
                m_clients.erase(std::remove(m_clients.begin(), m_clients.end(), cl),
                                m_clients.end());
                if (--m_activeClients == 0)
                    m_clientCv.notify_all();
            }
        });
        t.detach();
    }
}

// ------------------------------------------------------------------
// 启停
// ------------------------------------------------------------------
bool UsbipMicServer::start(LogFn logFn)
{
    if (m_running.load())
        return true;
    m_log = std::move(logFn);

    if (!net::init()) {
        log("[usbipmic] socket init failed");
        return false;
    }

    m_listen = socket(AF_INET, SOCK_STREAM, 0);
    if (m_listen == net::kInvalidSocket) {
        log("[usbipmic] socket failed");
        net::cleanup();
        return false;
    }
    {
        int on = 1;
        setsockopt(m_listen, SOL_SOCKET, SO_REUSEADDR, (const char*)&on, sizeof(on));
    }
    sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(m_port);
    if (bind(m_listen, (sockaddr*)&addr, sizeof(addr)) < 0) {
        char tmp[128];
        snprintf(tmp, sizeof(tmp), "[usbipmic] bind port %u failed %d",
                 (unsigned)m_port, net::lastError());
        log(tmp);
        net::close(m_listen);
        m_listen = net::kInvalidSocket;
        net::cleanup();
        return false;
    }
    if (listen(m_listen, 8) < 0) {
        log("[usbipmic] listen failed");
        net::close(m_listen);
        m_listen = net::kInvalidSocket;
        net::cleanup();
        return false;
    }

    m_stop.store(false);
    m_running.store(true);
    m_acceptThread = std::thread(&UsbipMicServer::acceptLoop, this);
    log("[usbipmic] listening on 0.0.0.0:"
        + std::to_string(m_port) + " with "
        + std::to_string(m_devs.size()) + " microphone(s)");
    return true;
}

void UsbipMicServer::stop()
{
    if (!m_running.load())
        return;
    m_stop.store(true);
    if (m_listen != net::kInvalidSocket) {
        net::close(m_listen);
        m_listen = net::kInvalidSocket;
    }
    {
        std::lock_guard<std::mutex> lk(m_clientMtx);
        for (net::socket_t s : m_clients)
            net::close(s);
        m_clients.clear();
    }
    if (m_acceptThread.joinable())
        m_acceptThread.join();
    {
        std::unique_lock<std::mutex> lk(m_clientMtx);
        m_clientCv.wait(lk, [this] { return m_activeClients == 0; });
    }
    m_running.store(false);
    net::cleanup();
}

// ------------------------------------------------------------------
// 查询
// ------------------------------------------------------------------
size_t UsbipMicServer::activeMicCount() const
{
    std::lock_guard<std::mutex> lk(m_poolMutex);
    size_t n = 0;
    for (auto& d : m_devs)
        if (d) n++;
    return n;
}

bool UsbipMicServer::hasActiveClient(int idx) const
{
    std::lock_guard<std::mutex> lk(m_poolMutex);
    if (idx < 0 || idx >= (int)m_streams.size() || !m_streams[idx])
        return false;
    // A microphone is "in use" only while the host is actually streaming it
    // (AS interface at alt=1). Attaching without playing leaves it idle.
    return m_streams[idx]->streaming.load();
}

bool UsbipMicServer::isAttached(int idx) const
{
    std::lock_guard<std::mutex> lk(m_poolMutex);
    if (idx < 0 || idx >= (int)m_streams.size() || !m_streams[idx])
        return false;
    if (m_streams[idx]->activeClients.load() <= 0)
        return false;
    // usbip-win 客户端 detach 后 TCP 连接可能残留（attacher 进程不退出），
    // 仅靠连接计数无法感知卸载，用活动检测兜底（窗口 kAttachIdleMs）。
    return (nowMs() - m_streams[idx]->lastActivityMs.load()) < kAttachIdleMs;
}
