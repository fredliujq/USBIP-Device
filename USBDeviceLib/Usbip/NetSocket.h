/*
 * NetSocket.h
 *
 * Minimal cross-platform socket abstraction so the USB/IP server core can
 * build on Windows (Winsock2) and POSIX (Linux/macOS/BSD) with a single
 * codebase.
 *
 *   - net::socket_t        : native socket handle type
 *   - net::init()/cleanup(): per-process init (WSAStartup / no-op)
 *   - net::close(s)        : closes a socket
 *   - net::errstr()        : last-error string (thread-local on Windows)
 *   - net::sleep_ms(ms)    : portable sleep
 *
 * Sockets API usage in the server (accept/recv/send/bind/listen/select) is
 * already source-compatible between Winsock and BSD sockets except for the
 * bits isolated here.
 */
#pragma once

#include <cstdint>
#include <string>
#include <thread>
#include <chrono>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  pragma comment(lib, "ws2_32.lib")
#else
#  include <sys/types.h>
#  include <sys/socket.h>
#  include <netinet/in.h>
#  include <netinet/tcp.h>
#  include <arpa/inet.h>
#  include <netdb.h>
#  include <unistd.h>
#  include <cerrno>
#endif

namespace net {

#ifdef _WIN32
using socket_t = SOCKET;
inline constexpr socket_t kInvalidSocket = INVALID_SOCKET;
#else
using socket_t = int;
inline constexpr socket_t kInvalidSocket = -1;
#endif

// One-time init. On Windows calls WSAStartup; on POSIX it's a no-op.
// Returns true on success.
inline bool init()
{
#ifdef _WIN32
    WSADATA wsa;
    return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
#else
    return true;
#endif
}

// Reverse of init(); no-op on POSIX.
inline void cleanup()
{
#ifdef _WIN32
    WSACleanup();
#else
    // nothing to do
#endif
}

inline void close(socket_t s)
{
    if (s == kInvalidSocket)
        return;
#ifdef _WIN32
    closesocket(s);
#else
    ::close(s);
#endif
}

inline int lastError()
{
#ifdef _WIN32
    return (int)WSAGetLastError();
#else
    return errno;
#endif
}

inline void sleep_ms(int ms)
{
    if (ms <= 0)
        return;
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

} // namespace net
