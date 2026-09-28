/*
 * UsbipServer.cpp
 *
 * USB/IP TCP server for a pool of virtual UVC cameras. Single active client.
 * OP phase lists N cameras; IMPORT binds the connection to one camera.
 * ISO streaming (P0): the rx thread answers each ISO IN URB synchronously
 * from that camera's frame queue.
 */
#include "UsbipServer.h"

#include "UsbipProtocol.h"

#include <cstdio>
#include <cstring>
#include <algorithm>
#include <chrono>

#ifdef _WIN32
#include <mstcpip.h> // tcp_keepalive / SIO_KEEPALIVE_VALS
#endif

using namespace usbip;

static int64_t nowMs()
{
    return (int64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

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

UsbipServer::UsbipServer(uint16_t port) : m_port(port)
{
}

UsbipServer::~UsbipServer()
{
    stop();
}

int UsbipServer::addCamera(const UvcDevice::Config& cfg)
{
    auto dev = std::make_unique<UvcDevice>(cfg);
    auto st  = std::make_unique<CamStream>();
    TrimPool();   // 先把尾部空槽收掉，新摄像头尽量复用低位索引
    std::lock_guard<std::mutex> lk(m_poolMutex);
    int idx = (int)m_devs.size();
    m_devs.push_back(std::move(dev));
    m_streams.push_back(std::move(st));
    return idx;
}

bool UsbipServer::removeCamera(int idx)
{
    if (idx < 0 || idx >= (int)m_devs.size())
        return false;
    {
        std::lock_guard<std::mutex> lk(m_poolMutex);
        // 置空槽（tombstone）而非 erase：其它摄像头的索引保持不变，已建立
        // 连接的客户端 socket 不受影响；目标摄像头的后续 URB 收到 EPIPE（客户端
        // 断开）。DEVLIST/IMPORT 按"非空紧凑编号"跳过空槽。
        m_devs[idx].reset();
        m_streams[idx].reset();
    }
    TrimPool();
    return true;
}

void UsbipServer::TrimPool()
{
    // 回收【尾部】空槽。
    //
    // tombstone 本身必须保留（中间槽一动，其它摄像头的索引和已建立的 socket
    // 全错位），但尾部空槽没有任何设备占用，不回收的话每次挂卸都让两个 vector
    // 永久 +1 —— attachInfo() 返回值单调增大、DEVLIST 遍历越来越长，常驻后端
    // 长期运行就缓慢泄漏槽位。
    //
    // 只在【当前没有 usbip 客户端连接】时才收：槽位被回收后若新摄像头复用了
    // 同一个索引，残留客户端（Conn.cam 仍指向该索引）的下一次请求会打到新
    // 设备上。没有客户端时这个风险不存在。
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

void UsbipServer::log(const std::string& msg)
{
    if (m_log)
        m_log(msg);
}

bool UsbipServer::recvFull(net::socket_t s, void* buf, int len)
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

bool UsbipServer::sendAll(net::socket_t s, const void* buf, int len)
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

bool UsbipServer::sendOpReply(net::socket_t s, uint16_t code,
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

void UsbipServer::fillUdev(uint8_t* p, const UvcDevice& dev,
                           uint32_t busnum, uint32_t devnum)
{
    memset(p, 0, sizeof(usb_device));
    char busid[32];
    snprintf(busid, sizeof(busid), "1-%u", devnum);
    snprintf((char*)p, 256, "/sys/devices/platform/vcambus/usb1/%s", busid);
    snprintf((char*)p + 256, 32, "%s", busid);
    w32(p + 288, busnum);
    w32(p + 292, devnum);
    w32(p + 296, dev.config().speed);
    {
        uint16_t v;
        v = htons(dev.config().idVendor);  memcpy(p + 300, &v, 2);
        v = htons(dev.config().idProduct); memcpy(p + 302, &v, 2);
        v = htons(dev.config().bcdDevice); memcpy(p + 304, &v, 2);
    }
    p[306] = 0xEF;  /* bDeviceClass: Misc */
    p[307] = 0x02;  /* bDeviceSubClass: Common */
    p[308] = 0x01;  /* bDeviceProtocol: IAD */
    p[309] = 1;     /* bConfigurationValue */
    p[310] = 1;     /* bNumConfigurations */
    p[311] = 2;     /* bNumInterfaces (VC + VS) */
}

/* sendRetSubmit: 48-byte header + data (+ iso descriptors) */
bool UsbipServer::sendRetSubmit(Conn* c, const uint8_t* cmd, int status,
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

void UsbipServer::handleControl(Conn* c, const uint8_t* h)
{
    if (c->cam < 0 || c->cam >= (int)m_devs.size() ||
        !m_devs[c->cam] || !m_streams[c->cam]) {
        sendRetSubmit(c, h, -EPIPE_LNX, nullptr, 0);
        return;
    }
    const uint8_t* setup = h + 40;
    uint8_t data[512];
    size_t outLen = 0;
    int st = m_devs[c->cam]->handleSetup(setup, data, sizeof(data), &outLen);

    // Detect stream start/stop from usbvideo.sys so we know when a host is
    // actually *playing* this camera (not just attached):
    //   start: class request SET_CUR(VS_COMMIT_CONTROL) on VS interface
    //          bmReq&0x60==0x20, bReq==0x01, wValue>>8==0x02, wIndex&0xFF==1
    //   stop : standard SET_INTERFACE(iface 1, alt 0)
    CamStream& s = *m_streams[c->cam];
    const uint8_t bmReq = setup[0];
    const uint8_t bReq  = setup[1];
    const uint16_t wValue = (uint16_t)(setup[2] | (setup[3] << 8));
    const uint16_t wIndex = (uint16_t)(setup[4] | (setup[5] << 8));
    if ((bmReq & 0x60) == 0x20 && bReq == 0x01 &&
        (wValue >> 8) == 0x02 && (wIndex & 0xFF) == 1) {
        if (!s.streaming.exchange(true)) {
            char tmp[80];
            snprintf(tmp, sizeof(tmp), "[usbip] cam%d STREAM START (VS_COMMIT)", c->cam);
            log(tmp);
        }
    } else if ((bmReq & 0x60) == 0x00 && bReq == 0x0B &&
               (wIndex & 0xFF) == 1 && wValue == 0) {
        if (s.streaming.exchange(false)) {
            char tmp[80];
            snprintf(tmp, sizeof(tmp), "[usbip] cam%d STREAM STOP (SET_INTERFACE alt0)", c->cam);
            log(tmp);
        }
    }

    sendRetSubmit(c, h, st, outLen ? data : nullptr, (int)outLen);
}

void UsbipServer::handleIsoIn(Conn* c, const uint8_t* h,
                              const uint8_t* isoDesc, int numPackets)
{
    if (c->cam < 0 || c->cam >= (int)m_devs.size() ||
        !m_devs[c->cam] || !m_streams[c->cam]) {
        sendRetSubmit(c, h, -EPIPE_LNX, nullptr, 0);
        return;
    }
    CamStream& s = *m_streams[c->cam];
    int32_t tlen = (int32_t)r32(h + 24);
    if (numPackets <= 0)
        numPackets = 1;

    size_t want = (size_t)numPackets * kIsoPacketSize;
    if (tlen > 0 && (size_t)tlen < want)
        want = (size_t)tlen;

    /* 逐包组装 UVC payload（UVC 1.5 布局：EOH=0x80 | FID，帧末 |= EOF=0x02） */
    std::vector<uint8_t> payload;
    payload.reserve(want);
    for (int i = 0; i < numPackets && payload.size() < want; i++) {
        const size_t hdrLen = 2;
        const size_t maxData = kIsoPacketSize - hdrLen;

        if (!s.active) {
            // Start the next queued frame and deliver it across as many ISO
            // URBs as it takes. A UVC frame is allowed to span consecutive ISO
            // requests: usbvideo.sys assembles packets that share the same FID
            // into one frame and treats the packet with EOF=0x02 as the end.
            // 4K MJPEG frames routinely exceed a single URB (128 pkts * ~3KB
            // ~= 393KB), so requiring the whole frame to fit one URB would
            // silently freeze the stream for big frames. FID only toggles on
            // the frame's last packet, so this is well-formed UVC.
            std::lock_guard<std::mutex> lk(s.lock);
            if (s.queue.empty())
                break;
            s.cur = std::move(s.queue.front());
            s.queue.pop_front();
            s.pos = 0;
            s.active = true;
        }

        const uint8_t  info  = (uint8_t)(0x80 | (s.fid ? 0x01 : 0x00)); /* EOH|FID */

        size_t avail = s.cur.size() - s.pos;
        size_t dataN = std::min(avail, maxData);
        bool frameLast = (dataN == avail);

        uint8_t hdr[2];
        hdr[0] = (uint8_t)hdrLen;
        hdr[1] = (uint8_t)(info | (frameLast ? 0x02 : 0x00)); /* EOF=0x02 */
        payload.insert(payload.end(), hdr, hdr + hdrLen);
        payload.insert(payload.end(),
                       s.cur.begin() + (ptrdiff_t)s.pos,
                       s.cur.begin() + (ptrdiff_t)(s.pos + dataN));
        s.pos += dataN;
        if (frameLast) {
            s.active = false;
            s.fid = !s.fid;
            s.framesSent++;
            c->statFrames++;
        }
    }

    const uint32_t kIsoSlot = 3072;
    std::vector<iso_packet_descriptor> iso;
    iso.reserve((size_t)numPackets);
    size_t off = 0;
    for (int i = 0; i < numPackets; i++) {
        iso_packet_descriptor d;
        // usbip-win2's validate() requires the reply's isochronous packet
        // offset to EQUAL the URB's IsoPacket Offset (what it sent us in the
        // CMD_SUBMIT isoDesc). It ignores our offset for data placement (it
        // reads the packed data stream sequentially via rb.read), it only
        // checks offset == dd.Offset. So we must ECHO the offset usbip-win
        // provided. If no isoDesc was given, fall back to the running packed
        // offset `off`.
        if (isoDesc) {
            const uint8_t* src = isoDesc + (size_t)i * 16;
            d.offset = (uint32_t)r32(src + 0);
            d.length = (uint32_t)r32(src + 4);
            if (d.length == 0)
                d.length = kIsoSlot;
        } else {
            d.offset = (uint32_t)off;
            d.length = (uint32_t)kIsoSlot;
        }
        size_t chunk = 0;
        if (off < payload.size())
            chunk = std::min<size_t>(kIsoPacketSize, payload.size() - off);
        if (chunk > d.length)
            chunk = d.length;
        d.actual_length = (uint32_t)chunk;
        d.status = 0;
        iso.push_back(d);
        off += chunk;
    }

    sendRetSubmit(c, h, 0, payload.data(), (int)payload.size(), &iso);
}

void UsbipServer::handleCmd(Conn* c, const uint8_t* h,
                            const uint8_t* isoDesc, int numpk)
{
    uint32_t dir = r32(h + 12);
    uint32_t ep  = r32(h + 16);

    if (ep != 0) {
        bool isoIn = (ep == 2 && dir == EP_DIR_IN);
        if (!isoIn) {
            char tmp[160];
            snprintf(tmp, sizeof(tmp),
                     "[usbip] cam%d SUBMIT ep=%u dir=%s tlen=%d numpkt=%d fl=%08X",
                     c->cam, ep, dir == EP_DIR_IN ? "IN" : "OUT",
                     (int)r32(h + 24), (int)r32(h + 32), (unsigned)r32(h + 20));
            log(tmp);
        }
    }

    if (ep == 0) {
        handleControl(c, h);
        return;
    }
    if (ep == 2 && dir == EP_DIR_IN) {
        handleIsoIn(c, h, isoDesc, numpk);
        return;
    }
    if (ep == 3 && dir == EP_DIR_IN) {
        sendRetSubmit(c, h, 0, nullptr, 0);
        return;
    }
    sendRetSubmit(c, h, -EPIPE_LNX, nullptr, 0);
}

void UsbipServer::clientLoop(Conn* c)
{
    uint8_t h[48];

    log("[usbip] client connected");

    /* ---- OP phase ---- */
    for (;;) {
        uint8_t oc[8];
        if (!recvFull(c->sock, oc, 8)) { log("[usbip] OP recv failed"); goto done; }
        uint16_t version = (uint16_t)((oc[0] << 8) | oc[1]);
        uint16_t code    = (uint16_t)((oc[2] << 8) | oc[3]);
        if (version != VERSION) {
            log("[usbip] bad version, closing");
            goto done;
        }
        if (code == OP_REQ_DEVLIST) {
            log("[usbip] OP_REQ_DEVLIST");
            // Build: ndev(4) + N * (usb_device(312) + 2*usb_interface(4))
            // 跳过空槽（已移除的摄像头），busid 按"第 k 个非空"紧凑编号，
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
                    uint8_t* ifs = buf.data() + o + sizeof(usb_device);
                    ifs[0] = 0x0E; ifs[1] = 0x01; ifs[2] = 0x00; ifs[3] = 0x00; /* VC */
                    ifs[4] = 0x0E; ifs[5] = 0x02; ifs[6] = 0x00; ifs[7] = 0x00; /* VS */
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
                snprintf(tmp, sizeof(tmp), "[usbip] OP_REQ_IMPORT busid='%s'", busid);
                log(tmp);
            }
            // Match busid "1-N" -> N-th non-empty slot (tombstone pool: removed
            // cameras leave an empty slot, the other indices stay stable).
            int cam = -1;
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
                    if (++n == want) { cam = (int)i; break; }
                }
                if (cam >= 0 && cam < (int)m_streams.size() && m_streams[cam]) {
                    m_streams[cam]->activeClients++;
                    m_streams[cam]->lastActivityMs.store(nowMs());
                    fillUdev(udev, *m_devs[cam], 1, want);
                } else {
                    cam = -1;
                }
            }
            if (cam < 0) {
                log("[usbip] unknown busid, refusing import");
                goto done;
            }
            c->cam = cam;
            if (!sendOpReply(c->sock, OP_REP_IMPORT, udev, sizeof(udev)))
                goto done;
            log("[usbip] imported cam" + std::to_string(cam));
            break; /* -> URB phase */
        } else {
            log("[usbip] unknown OP code, closing");
            goto done;
        }
    }

    log("[usbip] URB phase started (cam" + std::to_string(c->cam) + ")");

    /* ---- URB phase ---- */
    for (;;) {
        uint32_t code;
        if (!recvFull(c->sock, h, 4))
            break;
        code = r32(h);
        // 收到客户端 URB 数据即刷新活动时间（用于 detach/停止播放检测）
        if (c->cam >= 0) {
            std::lock_guard<std::mutex> lk(m_poolMutex);
            if (c->cam < (int)m_streams.size())
                m_streams[c->cam]->lastActivityMs.store(nowMs());
        }

        if (code == CMD_SUBMIT) {
            if (!recvFull(c->sock, h + 4, 44))
                break;
            int32_t tlen = (int32_t)r32(h + 24);
            uint32_t dir = r32(h + 12);
            int32_t numpk = (int32_t)r32(h + 32);
            if (!dir && tlen > 0) {
                uint8_t tmp[512];
                int rem = tlen;
                while (rem > 0) {
                    int n = rem > (int)sizeof(tmp) ? (int)sizeof(tmp) : rem;
                    if (!recvFull(c->sock, tmp, n))
                        goto done;
                    rem -= n;
                }
            }
            std::vector<uint8_t> isoDesc;
            if (numpk > 0 && numpk <= 1024) {
                isoDesc.resize((size_t)numpk * 16);
                if (!recvFull(c->sock, isoDesc.data(), (int)isoDesc.size()))
                    goto done;
            }
            handleCmd(c, h, isoDesc.empty() ? nullptr : isoDesc.data(), numpk);
        } else if (code == CMD_UNLINK) {
            if (!recvFull(c->sock, h + 4, 20))
                break;
            uint8_t rep[24];
            memset(rep, 0, sizeof(rep));
            w32(rep + 0, RET_UNLINK);
            memcpy(rep + 4, h + 4, 4);
            memcpy(rep + 8, h + 8, 4);
            w32(rep + 20, 0);
            if (!sendAll(c->sock, rep, sizeof(rep)))
                break;
        } else {
            char tmp[96];
            snprintf(tmp, sizeof(tmp), "[usbip] unknown command 0x%08X, closing", code);
            log(tmp);
            {
                uint8_t peek[64];
                int n = recv(c->sock, (char*)peek, (int)sizeof(peek), MSG_PEEK);
                if (n > 0) {
                    char hx[64 * 3 + 1];
                    int p = 0;
                    for (int i = 0; i < n && i < 64; i++)
                        p += snprintf(hx + p, sizeof(hx) - (size_t)p, "%02X ", peek[i]);
                    snprintf(tmp, sizeof(tmp), "[usbip]   peek[%d]: %s", n, hx);
                    log(tmp);
                }
            }
            break;
        }
    }

done:
    if (c->cam >= 0) {
        std::lock_guard<std::mutex> lk(m_poolMutex);
        if (c->cam < (int)m_streams.size() && m_streams[c->cam]) {
            m_streams[c->cam]->activeClients--;
            m_streams[c->cam]->streaming.store(false); // connection gone -> not streaming
        }
    }
    log("[usbip] connection closed");
    net::close(c->sock);
}

void UsbipServer::acceptLoop()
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
            // recv 报错让 activeClients 及时归零（否则阻塞 recv 一直等不到 FIN）。
            // 注意：attacher 进程残留但 TCP 栈正常时 keepalive 无感知，
            // 该场景由 isAttached() 的活动检测兜底。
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
            c.cam  = -1;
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

bool UsbipServer::start(LogFn logFn, bool addDefaultWhenEmpty)
{
    if (m_running.load())
        return true;
    if (addDefaultWhenEmpty && m_devs.empty()) {
        // Default single camera so the server is always usable.
        addCamera(UvcDevice::Config{});
    }
    m_log = std::move(logFn);

    if (!net::init()) {
        log("[usbip] socket init failed");
        return false;
    }

    m_listen = socket(AF_INET, SOCK_STREAM, 0);
    if (m_listen == net::kInvalidSocket) {
        log("[usbip] socket failed");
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
        snprintf(tmp, sizeof(tmp), "[usbip] bind port %u failed %d",
                 (unsigned)m_port, net::lastError());
        log(tmp);
        net::close(m_listen);
        m_listen = net::kInvalidSocket;
        net::cleanup();
        return false;
    }
    if (listen(m_listen, 8) < 0) {
        log("[usbip] listen failed");
        net::close(m_listen);
        m_listen = net::kInvalidSocket;
        net::cleanup();
        return false;
    }

    m_stop.store(false);
    m_running.store(true);
    m_acceptThread = std::thread(&UsbipServer::acceptLoop, this);
    log("[usbip] listening on 0.0.0.0:"
        + std::to_string(m_port) + " with "
        + std::to_string(m_devs.size()) + " camera(s)");
    return true;
}

void UsbipServer::stop()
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

size_t UsbipServer::activeCameraCount() const
{
    std::lock_guard<std::mutex> lk(m_poolMutex);
    size_t n = 0;
    for (auto& d : m_devs)
        if (d) n++;
    return n;
}

bool UsbipServer::hasActiveClient(int idx) const
{
    std::lock_guard<std::mutex> lk(m_poolMutex);
    if (idx < 0 || idx >= (int)m_streams.size())
        return false;
    // A camera is "in use" only while the host is actually streaming it
    // (SET_CUR VS_COMMIT received). Attaching without playing leaves the file
    // closed.
    return m_streams[idx]->streaming.load();
}

bool UsbipServer::isAttached(int idx) const
{
    std::lock_guard<std::mutex> lk(m_poolMutex);
    if (idx < 0 || idx >= (int)m_streams.size())
        return false;
    if (m_streams[idx]->activeClients.load() <= 0)
        return false;
    // usbip-win 客户端 detach 后 TCP 连接可能残留（attacher 进程不退出，
    // 只标记 vpdo unplugged，socket 一直开着），仅靠连接计数无法感知卸载，
    // 用活动检测兜底。注意窗口必须足够长（kAttachIdleMs=5 分钟）：客户端
    // attach 后若未在播放，可能长期无 URB 数据，若按 5 秒判"未连接"，UI
    // 会在挂载成功后几秒就变回"就绪"（2026-08-28 用户反馈）。
    return (nowMs() - m_streams[idx]->lastActivityMs.load()) < kAttachIdleMs;
}

void UsbipServer::onVideoFrame(int idx, const uint8_t* data, size_t len)
{
    // Guard m_streams against a concurrent addCamera() (vector realloc).
    CamStream* s = nullptr;
    {
        std::lock_guard<std::mutex> lk(m_poolMutex);
        if (idx < 0 || idx >= (int)m_streams.size())
            return;
        s = m_streams[idx].get();
        if (!s)
            return; // 摄像头已被移除（空槽）
    }
    std::lock_guard<std::mutex> lk(s->lock);
    if (s->queue.size() >= 3)
        s->queue.pop_front();
    s->queue.emplace_back(data, data + len);
}
