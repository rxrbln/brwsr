// TLS stream abstraction (krnl crypto TLS 1.3 + optional OpenSSL backend)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace brwsr {

// Lock-free generation-based cancellation token for aborting in-flight network I/O promptly.
struct CancelToken {
    const std::atomic<uint64_t>* gen = nullptr;
    uint64_t expected = 0;

    bool is_cancelled() const {
        return gen != nullptr && gen->load(std::memory_order_acquire) != expected;
    }

    static CancelToken from(const std::atomic<uint64_t>& g) {
        return CancelToken{&g, g.load(std::memory_order_acquire)};
    }
};

enum class TlsIdleState : uint8_t {
    Alive = 0,      // Idle, healthy, no unread application data
    HasAppData = 1, // Healthy, unread application data is waiting
    Dead = 2,       // Peer closed (close_notify / EOF) or transport error
};

enum class TlsIoResult : uint8_t {
    Ok = 0,
    WantRead = 1,
    WantWrite = 2,
    Eof = 3,
    Error = 4,
};

class TlsStream {
public:
    TlsStream();
    ~TlsStream();

    TlsStream(const TlsStream&) = delete;
    TlsStream& operator=(const TlsStream&) = delete;

    bool connect(int sock_fd, const std::string& host, std::string& error, bool offer_h2 = false);
    bool connect(int sock_fd, const std::string& host, std::string& error, bool offer_h2,
                 uint16_t port, const CancelToken& cancel = {}, int timeout_ms = 5000);
    bool first_byte_timed_out() const;
    std::string negotiated_alpn() const;
    size_t pending() const;
    ssize_t read(uint8_t* buf, size_t len);
    ssize_t write(const uint8_t* buf, size_t len);

    // Cancel-aware I/O with <=50 ms poll slices (returns >0 bytes, 0 on EOF, -1 on error/timeout/cancel).
    ssize_t read_cancelable(uint8_t* buf, size_t len, const CancelToken& cancel, int timeout_ms,
                            bool* out_cancelled = nullptr, bool* out_timed_out = nullptr);
    ssize_t write_cancelable(const uint8_t* buf, size_t len, const CancelToken& cancel, int timeout_ms,
                             bool* out_cancelled = nullptr, bool* out_timed_out = nullptr);

    // Non-blocking single-step I/O for multiplexed event loops (requires non-blocking socket fd).
    TlsIoResult try_read_nonblock(uint8_t* buf, size_t len, size_t& out_bytes);
    TlsIoResult try_write_nonblock(const uint8_t* buf, size_t len, size_t& out_bytes);

    // Drain TLS 1.3 post-handshake records (e.g. NewSessionTicket) on an idle pooled socket
    // so keep-alive connections remain reusable.
    TlsIdleState check_idle_alive();

    void close();

private:
    struct Impl;
    std::unique_ptr<Impl> _impl;
};

} // namespace brwsr
