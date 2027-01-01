// RFC 9113 HTTP/2 framing + RFC 7541 HPACK header compression + multiplexed H2Session
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "net/tls.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace brwsr {

inline constexpr std::string_view kHttp2ClientPreface = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";

enum class H2FrameType : uint8_t {
    Data         = 0x0,
    Headers      = 0x1,
    Priority     = 0x2,
    RstStream    = 0x3,
    Settings     = 0x4,
    PushPromise  = 0x5,
    Ping         = 0x6,
    GoAway       = 0x7,
    WindowUpdate = 0x8,
    Continuation = 0x9,
};

namespace h2_flags {
inline constexpr uint8_t kAck        = 0x01;
inline constexpr uint8_t kEndStream  = 0x01;
inline constexpr uint8_t kEndHeaders = 0x04;
inline constexpr uint8_t kPadded     = 0x08;
inline constexpr uint8_t kPriority   = 0x20;
} // namespace h2_flags

struct H2Frame {
    H2FrameType type = H2FrameType::Data;
    uint8_t flags = 0;
    uint32_t stream_id = 0;
    std::vector<uint8_t> payload;
};

using H2HeaderList = std::vector<std::pair<std::string, std::string>>;

// RFC 9113 9-byte big-endian frame header serialization & parsing
std::vector<uint8_t> h2_encode_frame(const H2Frame& frame);
bool h2_decode_frame(const uint8_t* data, size_t len, H2Frame& out, size_t& consumed);

// RFC 7541 Appendix B Huffman encoding & decoding
void hpack_huffman_encode(std::string_view src, std::vector<uint8_t>& out);
bool hpack_huffman_decode(const uint8_t* src, size_t len, std::string& out);

// RFC 7541 HPACK encoder & decoder (static 61-entry table + dynamic table + Huffman)
class HpackCodec {
public:
    explicit HpackCodec(size_t max_table_size = 4096)
        : _max_table_size(max_table_size), _protocol_max_table_size(max_table_size) {}

    void set_max_table_size(size_t sz);
    void encode(const H2HeaderList& headers, std::vector<uint8_t>& out);
    bool decode(const uint8_t* data, size_t len, H2HeaderList& out);

private:
    struct Entry {
        std::string name;
        std::string value;
        size_t size() const { return name.size() + value.size() + 32; }
    };

    void resize_dynamic(size_t sz);
    void insert_dynamic(std::string name, std::string value);
    bool lookup_index(size_t idx, std::string& name, std::string& value) const;

    std::deque<Entry> _dyn;
    size_t _dyn_size = 0;
    size_t _max_table_size = 4096;
    size_t _protocol_max_table_size = 4096;
    bool _pending_size_update = false;
};

// Result of an HTTP/2 request/response exchange
struct H2ExchangeResult {
    int status = 0;
    H2HeaderList headers;
    std::vector<uint8_t> body;
    std::string error;
    bool retryable = false;
    bool unprocessed = false; // the server did nothing with the request (RFC 9113 8.7)
    bool aborted = false;
    double sent_ms = 0, head_ms = 0, end_ms = 0; // steady_ms()
};

using H2ReadFn  = std::function<ssize_t(uint8_t*, size_t)>;
using H2WriteFn = std::function<bool(const uint8_t*, size_t)>;

// Optional streaming callbacks for H2Session::request (return false to abort stream with RST_STREAM).
using H2StreamHeadersCb = std::function<bool(int status, const H2HeaderList& headers)>;
using H2StreamDataCb    = std::function<bool(const uint8_t* data, size_t len)>;

// Perform a single HTTP/2 request/response exchange over any blocking read/write stream
H2ExchangeResult h2_perform_request(const H2HeaderList& req_headers,
                                    const uint8_t* req_body, size_t req_body_len,
                                    const H2ReadFn& read_fn, const H2WriteFn& write_fn);

#ifndef BRWSR_KRNL
class H2Session;

// Async handle for a multiplexed HTTP/2 stream submitted via H2Session::submit().
class H2StreamHandle {
public:
    ~H2StreamHandle();

    H2StreamHandle(const H2StreamHandle&) = delete;
    H2StreamHandle& operator=(const H2StreamHandle&) = delete;

    bool ready() const;
    H2ExchangeResult wait(const CancelToken& cancel = {},
                          int idle_timeout_ms = 10000,
                          int64_t total_deadline_ms = 0);
    void cancel();

private:
    friend class H2Session;
    struct State;
    std::unique_ptr<State> _state;
    explicit H2StreamHandle(std::unique_ptr<State> state);
};

// True RFC 9113 multiplexed HTTP/2 client session sharing ONE TLS socket and ONE I/O event-loop
// thread across many concurrent caller threads / streams.
class H2Session : public std::enable_shared_from_this<H2Session> {
public:
    static std::shared_ptr<H2Session> create(int sock_fd, std::unique_ptr<TlsStream> tls);
    ~H2Session();

    H2Session(const H2Session&) = delete;
    H2Session& operator=(const H2Session&) = delete;

    // Non-blocking async submission returning a handle (allows submitting up to peer_max_concurrent
    // streams simultaneously in 1 RTT wave without tying up a worker thread per stream).
    std::shared_ptr<H2StreamHandle> submit(const H2HeaderList& req_headers,
                                           const uint8_t* req_body = nullptr,
                                           size_t req_body_len = 0,
                                           const CancelToken& cancel = {});

    // Submit a request on a new odd stream ID (multiplexed concurrently with sibling streams).
    H2ExchangeResult request(const H2HeaderList& req_headers,
                             const uint8_t* req_body, size_t req_body_len,
                             const CancelToken& cancel = {},
                             int idle_timeout_ms = 10000,
                             int64_t total_deadline_ms = 0,
                             const H2StreamHeadersCb& on_headers = nullptr,
                             const H2StreamDataCb& on_data = nullptr,
                             const std::function<void()>& on_idle = nullptr); // before it waits for more

    bool is_usable() const;
    bool has_capacity() const;
    bool has_pending_work() const;
    uint32_t max_concurrent_streams() const;
    size_t active_streams() const;
    int64_t last_active_ms() const;
    void shutdown();

private:
    friend class H2StreamHandle;
    struct Impl;
    std::unique_ptr<Impl> _impl;
    explicit H2Session(std::unique_ptr<Impl> impl);
};
#endif

} // namespace brwsr
