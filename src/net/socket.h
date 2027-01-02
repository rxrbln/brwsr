// TCP socket operations shared by HTTP, WebSocket, TLS and RTMP.
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <cerrno>
#include <climits>
#include <mutex>
#include <unordered_set>
#else
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace brwsr::sockets {

#ifdef _WIN32

// Immortal initialization avoids static-destructor order hazards (calling WSACleanup()
// while detached worker threads still hold sockets) and is race-free under
// -fno-threadsafe-statics because dynamic initialization runs before main().
struct Winsock {
    std::mutex mode_mutex;
    std::unordered_set<int> nonblocking;
    WSADATA data{};
    bool ready = WSAStartup(MAKEWORD(2, 2), &data) == 0;
};
inline Winsock* const g_winsock = new Winsock();
inline Winsock& winsock() { return *g_winsock; }

inline int checked_fd(SOCKET s) {
    // Existing callers and OpenSSL's SSL_set_fd take a signed int.
    if (s == INVALID_SOCKET) return -1;
    if (s > INT_MAX) {
        ::closesocket(s);
        return -1;
    }
    return static_cast<int>(s);
}

inline int socket(int family, int type, int protocol) {
    return winsock().ready ? checked_fd(::socket(family, type, protocol)) : -1;
}

inline int accept(int listener) {
    return checked_fd(::accept(listener, nullptr, nullptr));
}

inline void close(int fd) {
    auto& ws = winsock();
    std::lock_guard<std::mutex> lock(ws.mode_mutex);
    ws.nonblocking.erase(fd);
    ::closesocket(fd);
}

inline constexpr int kNonblocking = 1;

inline int get_flags(int fd) {
    auto& ws = winsock();
    std::lock_guard<std::mutex> lock(ws.mode_mutex);
    return ws.nonblocking.count(fd) ? kNonblocking : 0;
}

inline bool set_flags(int fd, int flags) {
    auto& ws = winsock();
    std::lock_guard<std::mutex> lock(ws.mode_mutex);
    u_long mode = (flags & kNonblocking) != 0;
    if (::ioctlsocket(fd, FIONBIO, &mode) != 0) return false;
    if (mode) ws.nonblocking.insert(fd);
    else ws.nonblocking.erase(fd);
    return true;
}

inline bool connect_pending() {
    int error = WSAGetLastError();
    return error == WSAEWOULDBLOCK || error == WSAEINPROGRESS;
}

inline int last_error() { return WSAGetLastError(); }

inline int set_option(int fd, int level, int option, const void* value, socklen_t size) {
    return ::setsockopt(fd, level, option, static_cast<const char*>(value), size);
}

inline int get_option(int fd, int level, int option, void* value, socklen_t* size) {
    return ::getsockopt(fd, level, option, static_cast<char*>(value), size);
}

inline int send(int fd, const void* data, size_t size, int flags) {
    int result = ::send(fd, static_cast<const char*>(data),
                        size > INT_MAX ? INT_MAX : static_cast<int>(size), flags);
    if (result == SOCKET_ERROR) {
        int error = WSAGetLastError();
        errno = error == WSAEWOULDBLOCK ? EAGAIN : error == WSAEINTR ? EINTR : EIO;
    }
    return result;
}

inline int recv(int fd, void* data, size_t size, int flags) {
    int result = ::recv(fd, static_cast<char*>(data),
                        size > INT_MAX ? INT_MAX : static_cast<int>(size), flags);
    if (result == SOCKET_ERROR) {
        int error = WSAGetLastError();
        errno = error == WSAEWOULDBLOCK ? EAGAIN : error == WSAEINTR ? EINTR : EIO;
    }
    return result;
}

inline int poll(pollfd* fds, ULONG count, int timeout_ms) {
    int result = ::WSAPoll(fds, count, timeout_ms);
    if (result == SOCKET_ERROR) errno = WSAGetLastError() == WSAEINTR ? EINTR : EIO;
    return result;
}

inline bool connect_timeout(int fd, const addrinfo& addr, int timeout_ms) {
    const bool restore_blocking = (get_flags(fd) & kNonblocking) == 0;
    if (restore_blocking && !set_flags(fd, kNonblocking)) return false;
    bool connected = ::connect(fd, addr.ai_addr, static_cast<int>(addr.ai_addrlen)) == 0;
    if (!connected && connect_pending()) {
        fd_set writable, failed;
        FD_ZERO(&writable);
        FD_ZERO(&failed);
        FD_SET(static_cast<SOCKET>(fd), &writable);
        FD_SET(static_cast<SOCKET>(fd), &failed);
        timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
        connected = ::select(0, nullptr, &writable, &failed, timeout_ms > 0 ? &tv : nullptr) > 0 &&
                    FD_ISSET(static_cast<SOCKET>(fd), &writable) && !FD_ISSET(static_cast<SOCKET>(fd), &failed);
    }
    return (!restore_blocking || set_flags(fd, 0)) && connected;
}

#else

// A peer that closed is an error of the call, no signal that ends the process
inline int socket(int domain, int type, int protocol) {
    const int fd = ::socket(domain, type, protocol);
#ifdef SO_NOSIGPIPE
    const int on = 1;
    if (fd >= 0) ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#endif
    return fd;
}
inline ssize_t send(int fd, const void* data, size_t size, int flags) { return ::send(fd, data, size, flags | MSG_NOSIGNAL); }
inline int accept(int listener) { return ::accept(listener, nullptr, nullptr); }
using ::close;
using ::recv;
using ::poll;
inline constexpr int kNonblocking = O_NONBLOCK;
inline int get_flags(int fd) { return ::fcntl(fd, F_GETFL, 0); }
inline bool set_flags(int fd, int flags) { return ::fcntl(fd, F_SETFL, flags) == 0; }
inline bool connect_pending() { return errno == EINPROGRESS; }
inline int last_error() { return errno; }
inline int set_option(int fd, int level, int option, const void* value, socklen_t size) {
    return ::setsockopt(fd, level, option, value, size);
}
inline int get_option(int fd, int level, int option, void* value, socklen_t* size) {
    return ::getsockopt(fd, level, option, value, size);
}

#endif

inline pollfd poll_fd(int fd, short events) {
    pollfd pfd{};
    pfd.fd = fd;
    pfd.events = events;
    return pfd;
}

inline ssize_t recv_nowait(int fd, void* data, size_t size, int flags) {
#ifdef _WIN32
    // Winsock has no per-call MSG_DONTWAIT. Keep the temporary mode change
    // in one critical section so it cannot overwrite a tracked change.
    auto& ws = winsock();
    std::lock_guard<std::mutex> lock(ws.mode_mutex);
    if (ws.nonblocking.count(fd)) return sockets::recv(fd, data, size, flags);
    u_long nonblocking = 1;
    if (::ioctlsocket(fd, FIONBIO, &nonblocking) != 0) {
        errno = EIO;
        return -1;
    }
    int n = sockets::recv(fd, data, size, flags);
    nonblocking = 0;
    if (::ioctlsocket(fd, FIONBIO, &nonblocking) != 0) {
        ws.nonblocking.insert(fd);
        errno = EIO;
        return -1;
    }
    return n;
#else
    return ::recv(fd, data, size, flags | MSG_DONTWAIT);
#endif
}

inline void set_timeout(int fd, int ms) {
#if defined(SO_RCVTIMEO) && defined(SO_SNDTIMEO)
#ifdef _WIN32
    DWORD timeout = static_cast<DWORD>(ms);
    auto value = reinterpret_cast<const char*>(&timeout);
#else
    timeval timeout{ms / 1000, (ms % 1000) * 1000};
    auto value = &timeout;
#endif
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, value, sizeof(timeout));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, value, sizeof(timeout));
#else
    (void)fd;
    (void)ms;
#endif
}

} // namespace brwsr::sockets
