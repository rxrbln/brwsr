// TLS stream abstraction (krnl crypto TLS 1.3 + optional OpenSSL backend)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace brwsr {

class TlsStream {
public:
    TlsStream();
    ~TlsStream();

    TlsStream(const TlsStream&) = delete;
    TlsStream& operator=(const TlsStream&) = delete;

    bool connect(int sock_fd, const std::string& host, std::string& error, bool offer_h2 = false);
    std::string negotiated_alpn() const;
    size_t pending() const;
    ssize_t read(uint8_t* buf, size_t len);
    ssize_t write(const uint8_t* buf, size_t len);
    void close();

private:
    struct Impl;
    std::unique_ptr<Impl> _impl;
};

} // namespace brwsr
