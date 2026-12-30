// HTTP/3 (RFC 9114), QUIC v1 (RFC 9000/9001), QPACK (RFC 9204) & UDP Transport
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "net/tls.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace brwsr {

// ---------------------------------------------------------------------------
// QUIC v1 Variable-Length Integer Codec (RFC 9000 §16)
// ---------------------------------------------------------------------------

inline constexpr uint64_t kQuicVarIntMax = (1ULL << 62) - 1ULL;
inline constexpr uint32_t kQuicVersion1  = 0x00000001u;
inline constexpr uint32_t kQuicVersion2  = 0x6b3343cfu;

size_t quic_varint_len(uint64_t val);
bool quic_encode_varint(uint64_t val, std::vector<uint8_t>& out);
bool quic_decode_varint(const uint8_t* data, size_t len, size_t& pos, uint64_t& out);

// ---------------------------------------------------------------------------
// QUIC Long / Short Packet Header Codec (RFC 9000 §17)
// ---------------------------------------------------------------------------

enum class QuicLongPacketType : uint8_t {
    Initial   = 0x00,
    ZeroRtt   = 0x01,
    Handshake = 0x02,
    Retry     = 0x03,
};

struct QuicPacketHeader {
    bool is_long = true;
    bool fixed_bit = true;
    bool spin_bit = false;
    bool key_phase = false;
    QuicLongPacketType long_type = QuicLongPacketType::Initial;
    uint32_t version = kQuicVersion1;
    std::vector<uint8_t> dcid;
    std::vector<uint8_t> scid;
    std::vector<uint8_t> token; // Initial packet token
    uint64_t payload_length = 0; // Long header Length field (Initial/0-RTT/Handshake)
    uint8_t packet_number_len = 1; // 1..4 bytes (Short header or unprotected Long header)
    uint32_t packet_number = 0;
    std::vector<uint32_t> supported_versions; // When is_long && version == 0 (Version Negotiation)
};

bool quic_encode_header(const QuicPacketHeader& hdr, std::vector<uint8_t>& out);
bool quic_decode_header(const uint8_t* data, size_t len, size_t expected_short_dcid_len,
                        QuicPacketHeader& out, size_t& consumed);

// ---------------------------------------------------------------------------
// HTTP/3 Frame Codec (RFC 9114 §7)
// ---------------------------------------------------------------------------

enum class H3FrameType : uint64_t {
    Data        = 0x00,
    Headers     = 0x01,
    CancelPush  = 0x03,
    Settings    = 0x04,
    PushPromise = 0x05,
    GoAway      = 0x07,
    MaxPushId   = 0x0d,
};

namespace h3_setting {
inline constexpr uint64_t kQpackMaxTableCapacity = 0x01;
inline constexpr uint64_t kMaxFieldSectionSize   = 0x06;
inline constexpr uint64_t kQpackBlockedStreams   = 0x07;
} // namespace h3_setting

struct H3Frame {
    uint64_t type = 0;
    std::vector<uint8_t> payload;
};

using H3SettingList = std::vector<std::pair<uint64_t, uint64_t>>;
using H3HeaderList  = std::vector<std::pair<std::string, std::string>>;

bool h3_encode_frame(const H3Frame& frame, std::vector<uint8_t>& out);
bool h3_decode_frame(const uint8_t* data, size_t len, size_t& pos, H3Frame& out);

bool h3_encode_settings(const H3SettingList& settings, H3Frame& out);
bool h3_decode_settings(const H3Frame& frame, H3SettingList& out);

bool h3_encode_goaway(uint64_t id, H3Frame& out);
bool h3_decode_goaway(const H3Frame& frame, uint64_t& out_id);

bool h3_encode_max_push_id(uint64_t push_id, H3Frame& out);
bool h3_decode_max_push_id(const H3Frame& frame, uint64_t& out_push_id);

// ---------------------------------------------------------------------------
// QPACK Static Table (RFC 9204 Appendix A, 99 entries) & Field Section Codec
// ---------------------------------------------------------------------------

struct QpackEntry {
    const char* name;
    const char* value;
};

size_t qpack_static_table_size();
const QpackEntry* qpack_static_entry(size_t index);

void qpack_encode_prefix_int(uint64_t val, uint8_t prefix_bits, uint8_t prefix_mask, std::vector<uint8_t>& out);
bool qpack_decode_prefix_int(const uint8_t* data, size_t len, size_t& pos, uint8_t prefix_bits, uint64_t& out);

bool qpack_encode_headers(const H3HeaderList& headers, std::vector<uint8_t>& out);
bool qpack_decode_headers(const uint8_t* data, size_t len, H3HeaderList& out);

// ---------------------------------------------------------------------------
// Alt-Svc HTTP/3 Discovery Helper (RFC 7838)
// ---------------------------------------------------------------------------

struct AltSvcEndpoint {
    std::string protocol;  // e.g. "h3" or "h3-29"
    std::string host;      // empty => same host as origin
    uint16_t port = 0;
    int64_t max_age = 86400;
    int64_t expires_at = 0; // Unix epoch seconds when this Alt-Svc entry expires (0 = unset)
    bool clear = false;    // true when "Alt-Svc: clear" is received
};

// Parse RFC 7838 Alt-Svc header for an HTTP/3 ("h3" / "h3-*") UDP endpoint.
// Returns true if an HTTP/3 endpoint was discovered, false otherwise (check out.clear for "clear").
bool parse_alt_svc_h3(std::string_view alt_svc_header, AltSvcEndpoint& out);

// ---------------------------------------------------------------------------
// QUIC v1 UDP Transport & HTTP/3 Fetch Attempt (with fast fallback)
// ---------------------------------------------------------------------------

struct H3FetchResult {
    int status = 0;
    H3HeaderList headers;
    std::vector<uint8_t> body;
    std::string error;
    bool handshake_failed = false;
};

class QuicTransport {
public:
    QuicTransport();
    ~QuicTransport();

    QuicTransport(const QuicTransport&) = delete;
    QuicTransport& operator=(const QuicTransport&) = delete;

    // Build an RFC 9000/9001 AES-128-GCM + header-protected QUIC v1 Initial packet (>=1200 bytes)
    // carrying a TLS 1.3 ClientHello with SNI, ALPN "h3", and quic_transport_parameters.
    static bool build_initial_packet(std::string_view sni_host,
                                     const std::vector<uint8_t>& dcid,
                                     const std::vector<uint8_t>& scid,
                                     const std::vector<uint8_t>& token,
                                     uint32_t packet_number,
                                     std::vector<uint8_t>& out_datagram,
                                     uint8_t out_client_priv[32] = nullptr);

    // Connect a non-blocking UDP socket and perform a fast QUIC v1 Initial probe/handshake.
    bool connect_udp(const std::string& host, uint16_t port, std::string& error,
                     const CancelToken& cancel = {}, int handshake_timeout_ms = 350);

    ssize_t send_datagram(const uint8_t* data, size_t len);
    ssize_t recv_datagram(uint8_t* buf, size_t cap, const CancelToken& cancel, int timeout_ms);
    void close();
    int fd() const { return _fd; }

private:
    int _fd = -1;
    std::vector<uint8_t> _dcid;
    std::vector<uint8_t> _scid;
    uint32_t _next_pn = 0;
};

// Attempt an HTTP/3 request over UDP QUIC v1 with fast timeout (~350 ms) so HttpClient can
// seamlessly fall back to HTTP/2 or HTTP/1.1 if UDP/QUIC is blocked or unsupported.
H3FetchResult h3_fetch(const std::string& host, uint16_t port,
                       const H3HeaderList& req_headers,
                       const uint8_t* req_body, size_t req_body_len,
                       const CancelToken& cancel = {},
                       int handshake_timeout_ms = 350);

} // namespace brwsr
