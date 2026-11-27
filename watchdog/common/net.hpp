#pragma once
// Tiny cross-platform TCP socket layer (POSIX / Winsock2). No external deps.
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace wd {
namespace net {

#ifdef _WIN32
using Socket = SOCKET;
const Socket kInvalidSocket = INVALID_SOCKET;
#else
using Socket = int;
const Socket kInvalidSocket = -1;
#endif

enum class RecvStatus { Ok, Timeout, Closed, Error };

inline std::string errorText(int code = 0) {
#ifdef _WIN32
    const int e = code ? code : WSAGetLastError();
    return "winsock error " + std::to_string(e);
#else
    const int e = code ? code : errno;
    return std::string(std::strerror(e)) + " (errno " + std::to_string(e) + ")";
#endif
}

inline bool init(std::string* err) {
#ifdef _WIN32
    WSADATA data{};
    const int rc = WSAStartup(MAKEWORD(2, 2), &data);
    if (rc != 0) {
        if (err) *err = "WSAStartup failed: " + std::to_string(rc);
        return false;
    }
#else
    // A peer closing a socket must not kill the watchdog process.
    std::signal(SIGPIPE, SIG_IGN);
#endif
    (void)err;
    return true;
}

inline void cleanup() {
#ifdef _WIN32
    WSACleanup();
#endif
}

inline void closeSocket(Socket fd) {
    if (fd == kInvalidSocket) return;
#ifdef _WIN32
    ::closesocket(fd);
#else
    ::close(fd);
#endif
}

inline bool setRecvTimeout(Socket fd, int ms) {
#ifdef _WIN32
    DWORD v = static_cast<DWORD>(ms);
    return ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO,
                        reinterpret_cast<const char*>(&v), sizeof(v)) == 0;
#else
    timeval tv{};
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    return ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0;
#endif
}

inline bool setSendTimeout(Socket fd, int ms) {
#ifdef _WIN32
    DWORD v = static_cast<DWORD>(ms);
    return ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO,
                        reinterpret_cast<const char*>(&v), sizeof(v)) == 0;
#else
    timeval tv{};
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    return ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) == 0;
#endif
}

inline bool setBlocking(Socket fd, bool blocking) {
#ifdef _WIN32
    u_long mode = blocking ? 0 : 1;
    return ::ioctlsocket(fd, FIONBIO, &mode) == 0;
#else
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0) return false;
    if (blocking) flags &= ~O_NONBLOCK;
    else flags |= O_NONBLOCK;
    return ::fcntl(fd, F_SETFL, flags) == 0;
#endif
}

inline bool isWouldBlock() {
#ifdef _WIN32
    const int e = WSAGetLastError();
    return e == WSAEWOULDBLOCK || e == WSAETIMEDOUT || e == WSAEINTR;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
#endif
}

inline bool isConnectInProgress() {
#ifdef _WIN32
    return WSAGetLastError() == WSAEWOULDBLOCK || WSAGetLastError() == WSAEINPROGRESS;
#else
    return errno == EINPROGRESS;
#endif
}

inline bool waitWritable(Socket fd, int timeoutMs) {
    fd_set wset, eset;
    FD_ZERO(&wset); FD_ZERO(&eset);
    FD_SET(fd, &wset); FD_SET(fd, &eset);
    timeval tv{};
    tv.tv_sec = timeoutMs / 1000;
    tv.tv_usec = (timeoutMs % 1000) * 1000;
    const int rc = ::select(static_cast<int>(fd) + 1, nullptr, &wset, &eset, &tv);
    if (rc <= 0) return false;
    if (FD_ISSET(fd, &eset)) return false;
    return FD_ISSET(fd, &wset) != 0;
}

inline bool socketError(Socket fd, int* out) {
    int e = 0;
#ifdef _WIN32
    int len = sizeof(e);
    const int rc = ::getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&e), &len);
#else
    socklen_t len = sizeof(e);
    const int rc = ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &len);
#endif
    if (out) *out = e;
    return rc == 0 && e == 0;
}

inline bool connectTo(const std::string& host, int port, int timeoutMs,
                      Socket* out, std::string* err) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    const std::string portText = std::to_string(port);
    addrinfo* list = nullptr;
    const int grc = ::getaddrinfo(host.c_str(), portText.c_str(), &hints, &list);
    if (grc != 0 || !list) {
#ifdef _WIN32
        const std::string reason = std::to_string(grc);
#else
        const std::string reason = gai_strerror(grc);
#endif
        if (err) *err = "cannot resolve " + host + ": " + reason;
        return false;
    }
    bool ok = false;
    std::string last;
    for (addrinfo* ai = list; ai; ai = ai->ai_next) {
        const Socket fd = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd == kInvalidSocket) continue;
        setBlocking(fd, false);
        int rc = ::connect(fd, ai->ai_addr, static_cast<int>(ai->ai_addrlen));
        if (rc == 0) {
            ok = true;
        } else if (isConnectInProgress()) {
            if (waitWritable(fd, timeoutMs)) {
                int soerr = 0;
                if (socketError(fd, &soerr)) ok = true;
                else last = "connect SO_ERROR " + std::to_string(soerr);
            } else {
                last = "connect timeout";
            }
        } else {
            last = errorText();
        }
        if (ok) {
            setBlocking(fd, true);
            setRecvTimeout(fd, 1000);
            setSendTimeout(fd, 5000);
            *out = fd;
            ::freeaddrinfo(list);
            return true;
        }
        closeSocket(fd);
    }
    ::freeaddrinfo(list);
    if (err) *err = "cannot connect to " + host + ":" + portText +
                    (last.empty() ? std::string() : " - " + last);
    return false;
}

inline bool listenOn(int port, Socket* out, std::string* err) {
    const Socket fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd == kInvalidSocket) {
        if (err) *err = "socket() failed: " + errorText();
        return false;
    }
    int reuse = 1;
#ifdef _WIN32
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
#else
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(static_cast<uint16_t>(port));
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        if (err) *err = "bind() failed: " + errorText();
        closeSocket(fd);
        return false;
    }
    if (::listen(fd, 64) != 0) {
        if (err) *err = "listen() failed: " + errorText();
        closeSocket(fd);
        return false;
    }
    *out = fd;
    return true;
}

inline Socket acceptClient(Socket server, std::string* peer) {
    sockaddr_in addr{};
#ifdef _WIN32
    int len = sizeof(addr);
#else
    socklen_t len = sizeof(addr);
#endif
    const Socket fd = ::accept(server, reinterpret_cast<sockaddr*>(&addr), &len);
    if (fd == kInvalidSocket) return kInvalidSocket;
    char buf[64] = {0};
    const char* p = ::inet_ntop(AF_INET, &addr.sin_addr, buf, sizeof(buf));
    if (peer) *peer = p ? std::string(p) : std::string("unknown");
    setRecvTimeout(fd, 1000);
    setSendTimeout(fd, 5000);
    return fd;
}

inline RecvStatus recvSome(Socket fd, char* buf, int len, int* received, std::string* err) {
    *received = 0;
    const int n = static_cast<int>(::recv(fd, buf, len, 0));
    if (n > 0) { *received = n; return RecvStatus::Ok; }
    if (n == 0) return RecvStatus::Closed;
    if (isWouldBlock()) return RecvStatus::Timeout;
    if (err) *err = "recv failed: " + errorText();
    return RecvStatus::Error;
}

inline bool sendAll(Socket fd, const char* data, size_t len, std::string* err) {
    size_t sent = 0;
    while (sent < len) {
#if defined(MSG_NOSIGNAL)
        const int flags = MSG_NOSIGNAL;
#else
        const int flags = 0;
#endif
        const int n = static_cast<int>(::send(fd, data + sent,
                                              static_cast<int>(len - sent), flags));
        if (n > 0) { sent += static_cast<size_t>(n); continue; }
        if (n < 0 && isWouldBlock()) continue;
        if (err) *err = "send failed: " + errorText();
        return false;
    }
    return true;
}

inline bool sendAll(Socket fd, const std::string& text, std::string* err) {
    return sendAll(fd, text.data(), text.size(), err);
}

} // namespace net
} // namespace wd
