// HTTP/3 (RFC 9114), QUIC v1 (RFC 9000/9001), QPACK (RFC 9204) & UDP Transport
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "net/quic.h"

#include "abi/endian.h"
#include "core/str.h"
#include "crypto/aes.h"
#include "crypto/gcm.h"
#include "crypto/hmac.h"
#include "crypto/sha256.h"
#include "crypto/x25519.h"
#include "net/http2.h"
#include "net/socket.h"
#include "net/webcrypto.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>

#ifndef BRWSR_KRNL
#ifndef _WIN32
#include <netdb.h>
#include <poll.h>
#ifndef __APPLE__
#include <sys/random.h>
#else
#include <stdlib.h>
#endif
#include <sys/socket.h>
#endif
#endif

namespace brwsr {

namespace {

// RFC 9204 Appendix A: Complete 99-entry QPACK Static Table (0-indexed: 0..98)
constexpr QpackEntry kQpackStaticTable[99] = {
    {":authority", ""},
    {":path", "/"},
    {"age", "0"},
    {"content-disposition", ""},
    {"content-length", "0"},
    {"cookie", ""},
    {"date", ""},
    {"etag", ""},
    {"if-modified-since", ""},
    {"if-none-match", ""},
    {"last-modified", ""},
    {"link", ""},
    {"location", ""},
    {"referer", ""},
    {"set-cookie", ""},
    {":method", "CONNECT"},
    {":method", "DELETE"},
    {":method", "GET"},
    {":method", "HEAD"},
    {":method", "OPTIONS"},
    {":method", "POST"},
    {":method", "PUT"},
    {":scheme", "http"},
    {":scheme", "https"},
    {":status", "103"},
    {":status", "200"},
    {":status", "304"},
    {":status", "404"},
    {":status", "503"},
    {"accept", "*/*"},
    {"accept", "application/dns-message"},
    {"accept-encoding", "gzip, deflate, br"},
    {"accept-ranges", "bytes"},
    {"access-control-allow-headers", "cache-control"},
    {"access-control-allow-headers", "content-type"},
    {"access-control-allow-origin", "*"},
    {"cache-control", "max-age=0"},
    {"cache-control", "max-age=2592000"},
    {"cache-control", "max-age=604800"},
    {"cache-control", "no-cache"},
    {"cache-control", "no-store"},
    {"cache-control", "public, max-age=31536000"},
    {"content-encoding", "br"},
    {"content-encoding", "gzip"},
    {"content-type", "application/dns-message"},
    {"content-type", "application/javascript"},
    {"content-type", "application/json"},
    {"content-type", "application/x-www-form-urlencoded"},
    {"content-type", "image/gif"},
    {"content-type", "image/jpeg"},
    {"content-type", "image/png"},
    {"content-type", "text/css"},
    {"content-type", "text/html; charset=utf-8"},
    {"content-type", "text/plain"},
    {"content-type", "text/plain;charset=utf-8"},
    {"range", "bytes=0-"},
    {"strict-transport-security", "max-age=31536000"},
    {"strict-transport-security", "max-age=31536000; includesubdomains"},
    {"strict-transport-security", "max-age=31536000; includesubdomains; preload"},
    {"vary", "accept-encoding"},
    {"vary", "origin"},
    {"x-content-type-options", "nosniff"},
    {"x-xss-protection", "1; mode=block"},
    {":status", "100"},
    {":status", "204"},
    {":status", "206"},
    {":status", "302"},
    {":status", "400"},
    {":status", "403"},
    {":status", "421"},
    {":status", "425"},
    {":status", "500"},
    {"accept-language", ""},
    {"access-control-allow-credentials", "FALSE"},
    {"access-control-allow-credentials", "TRUE"},
    {"access-control-allow-headers", "*"},
    {"access-control-allow-methods", "get"},
    {"access-control-allow-methods", "get, post, options"},
    {"access-control-allow-methods", "options"},
    {"access-control-expose-headers", "content-length"},
    {"access-control-request-headers", "content-type"},
    {"access-control-request-method", "get"},
    {"access-control-request-method", "post"},
    {"alt-svc", "clear"},
    {"authorization", ""},
    {"content-security-policy", "script-src 'none'; object-src 'none'; base-uri 'none'"},
    {"early-data", "1"},
    {"expect-ct", ""},
    {"forwarded", ""},
    {"if-range", ""},
    {"origin", ""},
    {"purpose", "prefetch"},
    {"server", ""},
    {"timing-allow-origin", "*"},
    {"upgrade-insecure-requests", "1"},
    {"user-agent", ""},
    {"x-forwarded-for", ""},
    {"x-frame-options", "deny"},
    {"x-frame-options", "sameorigin"},
};

// RFC 9001 §5.2 QUIC v1 Initial Salt
constexpr uint8_t kQuicV1InitialSalt[20] = {
    0x38, 0x76, 0x2c, 0xf7, 0xf5, 0x59, 0x34, 0xb3, 0x4d, 0x17,
    0x9a, 0xe6, 0xa4, 0xc8, 0x0c, 0xad, 0xcc, 0xbb, 0x7f, 0x0a,
};

[[maybe_unused]] int64_t quic_monotonic_ms() {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + static_cast<int64_t>(ts.tv_nsec / 1000000);
}

bool quic_fill_random(uint8_t* out, size_t n) {
#ifdef _WIN32
    return try_webcrypto_random(out, n);
#else
    if (!out || n == 0) return true;
    size_t got = 0;
#if defined(__APPLE__)
    arc4random_buf(out, n); // no getrandom() on macOS; kernel CSPRNG, cannot fail
    return true;
#elif !defined(BRWSR_KRNL)
    while (got < n) {
        ssize_t r = ::getrandom(out + got, n - got, 0);
        if (r > 0) {
            got += static_cast<size_t>(r);
            continue;
        }
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && errno == ENOSYS) break;
        return false;
    }
    if (got == n) return true;
#endif
    int fd = ::open("/dev/urandom", O_RDONLY);
    if (fd < 0) return false;
    while (got < n) {
        ssize_t r = ::read(fd, out + got, n - got);
        if (r > 0) {
            got += static_cast<size_t>(r);
            continue;
        }
        if (r < 0 && errno == EINTR) continue;
        break;
    }
    ::close(fd);
    return got == n;
#endif
}

void quic_hkdf_expand_label(uint8_t* out, size_t out_len, const uint8_t secret[32], const char* label) {
    const size_t l_len = std::strlen(label);
    const size_t full_l = 6 + l_len; // "tls13 " + label
    uint8_t info[64];
    size_t pos = 0;
    info[pos++] = static_cast<uint8_t>(out_len >> 8);
    info[pos++] = static_cast<uint8_t>(out_len & 0xFFu);
    info[pos++] = static_cast<uint8_t>(full_l);
    std::memcpy(info + pos, "tls13 ", 6);
    pos += 6;
    std::memcpy(info + pos, label, l_len);
    pos += l_len;
    info[pos++] = 0; // empty context

    uint8_t t[32]{};
    size_t t_len = 0, out_pos = 0;
    uint8_t ctr = 1;
    while (out_pos < out_len) {
        crypto::Hmac<crypto::Sha256> hm(secret, 32);
        if (t_len) hm.update(t, t_len);
        hm.update(info, pos);
        hm.update(&ctr, 1);
        hm.final(t);
        t_len = 32;
        size_t take = std::min<size_t>(32, out_len - out_pos);
        std::memcpy(out + out_pos, t, take);
        out_pos += take;
        ++ctr;
    }
}

void quic_derive_initial_keys(const std::vector<uint8_t>& dcid, bool is_client,
                              uint8_t out_key[16], uint8_t out_iv[12], uint8_t out_hp[16]) {
    uint8_t initial_secret[32]{};
    crypto::hmac<crypto::Sha256>(initial_secret, kQuicV1InitialSalt, sizeof(kQuicV1InitialSalt),
                                 dcid.data(), dcid.size());
    uint8_t dir_secret[32]{};
    quic_hkdf_expand_label(dir_secret, 32, initial_secret, is_client ? "client in" : "server in");
    quic_hkdf_expand_label(out_key, 16, dir_secret, "quic key");
    quic_hkdf_expand_label(out_iv, 12, dir_secret, "quic iv");
    quic_hkdf_expand_label(out_hp, 16, dir_secret, "quic hp");
}

bool qpack_decode_string_prefixed(const uint8_t* data, size_t len, size_t& pos,
                                  uint8_t prefix_bits, uint8_t huff_mask, std::string& out) {
    if (pos >= len) return false;
    const bool huff = (data[pos] & huff_mask) != 0;
    uint64_t slen = 0;
    if (!qpack_decode_prefix_int(data, len, pos, prefix_bits, slen)) return false;
    if (slen > len - pos) return false;
    if (huff) {
        if (!hpack_huffman_decode(data + pos, static_cast<size_t>(slen), out)) return false;
    } else {
        out.assign(reinterpret_cast<const char*>(data + pos), static_cast<size_t>(slen));
    }
    pos += static_cast<size_t>(slen);
    return true;
}

bool parse_authority_host_port(std::string_view auth, std::string& out_host, uint16_t& out_port) {
    out_host.clear();
    out_port = 0;
    if (auth.empty()) return false;
    std::string_view port_sv;
    if (auth.front() == '[') {
        size_t close = auth.find(']');
        if (close == std::string_view::npos || close + 1 >= auth.size() || auth[close + 1] != ':')
            return false;
        out_host = ascii_lower(auth.substr(1, close - 1));
        port_sv = auth.substr(close + 2);
    } else {
        size_t colon = auth.rfind(':');
        if (colon == std::string_view::npos) return false;
        out_host = ascii_lower(auth.substr(0, colon));
        port_sv = auth.substr(colon + 1);
    }
    int p = 0;
    if (!parse_int(port_sv, p) || p < 1 || p > 65535) return false;
    out_port = static_cast<uint16_t>(p);
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// QUIC v1 Variable-Length Integer Codec (RFC 9000 §16)
// ---------------------------------------------------------------------------

size_t quic_varint_len(uint64_t val) {
    if (val < (1ULL << 6))  return 1;
    if (val < (1ULL << 14)) return 2;
    if (val < (1ULL << 30)) return 4;
    if (val <= kQuicVarIntMax) return 8;
    return 0;
}

bool quic_encode_varint(uint64_t val, std::vector<uint8_t>& out) {
    const size_t n = quic_varint_len(val);
    if (n == 0) return false;
    const size_t base = out.size();
    out.resize(base + n);
    if (n == 1) {
        out[base] = static_cast<uint8_t>(val & 0x3Fu);
    } else if (n == 2) {
        abi::wr_be16(out.data() + base, static_cast<uint16_t>(val | 0x4000u));
    } else if (n == 4) {
        abi::wr_be32(out.data() + base, static_cast<uint32_t>(val | 0x80000000u));
    } else {
        abi::wr_be64(out.data() + base, val | 0xC000000000000000ULL);
    }
    return true;
}

bool quic_decode_varint(const uint8_t* data, size_t len, size_t& pos, uint64_t& out) {
    if (!data || pos >= len) return false;
    const uint8_t prefix = data[pos] >> 6;
    const size_t n = static_cast<size_t>(1u) << prefix;
    if (n > len - pos) return false;
    if (n == 1) {
        out = static_cast<uint64_t>(data[pos] & 0x3Fu);
    } else if (n == 2) {
        out = static_cast<uint64_t>(abi::rd_be16(data + pos) & 0x3FFFu);
    } else if (n == 4) {
        out = static_cast<uint64_t>(abi::rd_be32(data + pos) & 0x3FFFFFFFu);
    } else {
        out = abi::rd_be64(data + pos) & 0x3FFFFFFFFFFFFFFFULL;
    }
    pos += n;
    return true;
}

// ---------------------------------------------------------------------------
// QUIC Long / Short Packet Header Codec (RFC 9000 §17)
// ---------------------------------------------------------------------------

bool quic_encode_header(const QuicPacketHeader& hdr, std::vector<uint8_t>& out) {
    if (hdr.dcid.size() > 255 || hdr.scid.size() > 255) return false;
    if (hdr.packet_number_len < 1 || hdr.packet_number_len > 4) return false;

    if (hdr.is_long) {
        uint8_t first = 0x80u;
        if (hdr.fixed_bit) first |= 0x40u;
        if (hdr.version != 0) {
            first |= static_cast<uint8_t>((static_cast<uint8_t>(hdr.long_type) & 0x03u) << 4);
            if (hdr.long_type != QuicLongPacketType::Retry) {
                first |= static_cast<uint8_t>((hdr.packet_number_len - 1u) & 0x03u);
            }
        }
        out.push_back(first);

        uint8_t vbuf[4];
        abi::wr_be32(vbuf, hdr.version);
        out.insert(out.end(), vbuf, vbuf + 4);

        out.push_back(static_cast<uint8_t>(hdr.dcid.size()));
        out.insert(out.end(), hdr.dcid.begin(), hdr.dcid.end());
        out.push_back(static_cast<uint8_t>(hdr.scid.size()));
        out.insert(out.end(), hdr.scid.begin(), hdr.scid.end());

        if (hdr.version == 0) {
            for (uint32_t sv : hdr.supported_versions) {
                abi::wr_be32(vbuf, sv);
                out.insert(out.end(), vbuf, vbuf + 4);
            }
            return true;
        }
        if (hdr.long_type == QuicLongPacketType::Initial) {
            if (!quic_encode_varint(hdr.token.size(), out)) return false;
            out.insert(out.end(), hdr.token.begin(), hdr.token.end());
            if (!quic_encode_varint(hdr.payload_length, out)) return false;
        } else if (hdr.long_type == QuicLongPacketType::ZeroRtt ||
                   hdr.long_type == QuicLongPacketType::Handshake) {
            if (!quic_encode_varint(hdr.payload_length, out)) return false;
        }
        return true;
    }

    uint8_t first = 0x00u;
    if (hdr.fixed_bit) first |= 0x40u;
    if (hdr.spin_bit)  first |= 0x20u;
    if (hdr.key_phase) first |= 0x04u;
    first |= static_cast<uint8_t>((hdr.packet_number_len - 1u) & 0x03u);
    out.push_back(first);
    out.insert(out.end(), hdr.dcid.begin(), hdr.dcid.end());
    for (int i = static_cast<int>(hdr.packet_number_len) - 1; i >= 0; --i) {
        out.push_back(static_cast<uint8_t>((hdr.packet_number >> (i * 8)) & 0xFFu));
    }
    return true;
}

bool quic_decode_header(const uint8_t* data, size_t len, size_t expected_short_dcid_len,
                        QuicPacketHeader& out, size_t& consumed) {
    consumed = 0;
    out = QuicPacketHeader{};
    if (!data || len == 0) return false;

    const uint8_t first = data[0];
    out.is_long = (first & 0x80u) != 0;
    out.fixed_bit = (first & 0x40u) != 0;

    if (out.is_long) {
        if (len < 7) return false;
        size_t pos = 1;
        out.version = abi::rd_be32(data + pos);
        pos += 4;

        const uint8_t dcid_len = data[pos++];
        if (dcid_len > len - pos) return false;
        out.dcid.assign(data + pos, data + pos + dcid_len);
        pos += dcid_len;

        if (pos >= len) return false;
        const uint8_t scid_len = data[pos++];
        if (scid_len > len - pos) return false;
        out.scid.assign(data + pos, data + pos + scid_len);
        pos += scid_len;

        if (out.version == 0) {
            if ((len - pos) % 4 != 0) return false;
            while (pos + 4 <= len) {
                out.supported_versions.push_back(abi::rd_be32(data + pos));
                pos += 4;
            }
            consumed = pos;
            return true;
        }

        out.long_type = static_cast<QuicLongPacketType>((first >> 4) & 0x03u);
        out.packet_number_len = static_cast<uint8_t>((first & 0x03u) + 1u);

        if (out.long_type == QuicLongPacketType::Initial) {
            uint64_t tok_len = 0;
            if (!quic_decode_varint(data, len, pos, tok_len)) return false;
            if (tok_len > len - pos) return false;
            out.token.assign(data + pos, data + pos + static_cast<size_t>(tok_len));
            pos += static_cast<size_t>(tok_len);
            if (!quic_decode_varint(data, len, pos, out.payload_length)) return false;
        } else if (out.long_type == QuicLongPacketType::ZeroRtt ||
                   out.long_type == QuicLongPacketType::Handshake) {
            if (!quic_decode_varint(data, len, pos, out.payload_length)) return false;
        }
        consumed = pos;
        return true;
    }

    out.spin_bit = (first & 0x20u) != 0;
    out.key_phase = (first & 0x04u) != 0;
    out.packet_number_len = static_cast<uint8_t>((first & 0x03u) + 1u);
    size_t pos = 1;
    if (expected_short_dcid_len > len - pos) return false;
    out.dcid.assign(data + pos, data + pos + expected_short_dcid_len);
    pos += expected_short_dcid_len;

    if (out.packet_number_len > len - pos) return false;
    uint32_t pn = 0;
    for (uint8_t i = 0; i < out.packet_number_len; ++i) {
        pn = (pn << 8) | data[pos++];
    }
    out.packet_number = pn;
    consumed = pos;
    return true;
}

// ---------------------------------------------------------------------------
// HTTP/3 Frame Codec (RFC 9114 §7)
// ---------------------------------------------------------------------------

bool h3_encode_frame(const H3Frame& frame, std::vector<uint8_t>& out) {
    if (!quic_encode_varint(frame.type, out)) return false;
    if (!quic_encode_varint(frame.payload.size(), out)) return false;
    out.insert(out.end(), frame.payload.begin(), frame.payload.end());
    return true;
}

bool h3_decode_frame(const uint8_t* data, size_t len, size_t& pos, H3Frame& out) {
    size_t p = pos;
    uint64_t ftype = 0, flen = 0;
    if (!quic_decode_varint(data, len, p, ftype)) return false;
    if (!quic_decode_varint(data, len, p, flen)) return false;
    if (flen > len - p) return false;
    out.type = ftype;
    out.payload.assign(data + p, data + p + static_cast<size_t>(flen));
    pos = p + static_cast<size_t>(flen);
    return true;
}

bool h3_encode_settings(const H3SettingList& settings, H3Frame& out) {
    out.type = static_cast<uint64_t>(H3FrameType::Settings);
    out.payload.clear();
    for (const auto& kv : settings) {
        if (!quic_encode_varint(kv.first, out.payload)) return false;
        if (!quic_encode_varint(kv.second, out.payload)) return false;
    }
    return true;
}

bool h3_decode_settings(const H3Frame& frame, H3SettingList& out) {
    if (frame.type != static_cast<uint64_t>(H3FrameType::Settings)) return false;
    out.clear();
    size_t pos = 0;
    while (pos < frame.payload.size()) {
        uint64_t id = 0, val = 0;
        if (!quic_decode_varint(frame.payload.data(), frame.payload.size(), pos, id)) return false;
        if (!quic_decode_varint(frame.payload.data(), frame.payload.size(), pos, val)) return false;
        out.emplace_back(id, val);
    }
    return true;
}

bool h3_encode_goaway(uint64_t id, H3Frame& out) {
    out.type = static_cast<uint64_t>(H3FrameType::GoAway);
    out.payload.clear();
    return quic_encode_varint(id, out.payload);
}

bool h3_decode_goaway(const H3Frame& frame, uint64_t& out_id) {
    if (frame.type != static_cast<uint64_t>(H3FrameType::GoAway)) return false;
    size_t pos = 0;
    if (!quic_decode_varint(frame.payload.data(), frame.payload.size(), pos, out_id)) return false;
    return pos == frame.payload.size();
}

bool h3_encode_max_push_id(uint64_t push_id, H3Frame& out) {
    out.type = static_cast<uint64_t>(H3FrameType::MaxPushId);
    out.payload.clear();
    return quic_encode_varint(push_id, out.payload);
}

bool h3_decode_max_push_id(const H3Frame& frame, uint64_t& out_push_id) {
    if (frame.type != static_cast<uint64_t>(H3FrameType::MaxPushId)) return false;
    size_t pos = 0;
    if (!quic_decode_varint(frame.payload.data(), frame.payload.size(), pos, out_push_id)) return false;
    return pos == frame.payload.size();
}

// ---------------------------------------------------------------------------
// QPACK Static Table & Field Section Codec (RFC 9204)
// ---------------------------------------------------------------------------

size_t qpack_static_table_size() {
    return sizeof(kQpackStaticTable) / sizeof(kQpackStaticTable[0]);
}

const QpackEntry* qpack_static_entry(size_t index) {
    if (index >= qpack_static_table_size()) return nullptr;
    return &kQpackStaticTable[index];
}

void qpack_encode_prefix_int(uint64_t val, uint8_t prefix_bits, uint8_t prefix_mask, std::vector<uint8_t>& out) {
    const uint64_t max_pfx = (1ULL << prefix_bits) - 1ULL;
    if (val < max_pfx) {
        out.push_back(static_cast<uint8_t>(prefix_mask | val));
        return;
    }
    out.push_back(static_cast<uint8_t>(prefix_mask | max_pfx));
    val -= max_pfx;
    while (val >= 128ULL) {
        out.push_back(static_cast<uint8_t>((val & 0x7Fu) | 0x80u));
        val >>= 7;
    }
    out.push_back(static_cast<uint8_t>(val));
}

bool qpack_decode_prefix_int(const uint8_t* data, size_t len, size_t& pos, uint8_t prefix_bits, uint64_t& out) {
    if (!data || pos >= len || prefix_bits < 1 || prefix_bits > 8) return false;
    const uint64_t max_pfx = (1ULL << prefix_bits) - 1ULL;
    uint64_t val = static_cast<uint64_t>(data[pos++]) & max_pfx;
    if (val < max_pfx) {
        out = val;
        return true;
    }
    unsigned shift = 0;
    while (pos < len) {
        uint8_t b = data[pos++];
        if (shift > 56) return false;
        uint64_t add = static_cast<uint64_t>(b & 0x7Fu) << shift;
        if (val > UINT64_MAX - add) return false;
        val += add;
        if ((b & 0x80u) == 0) {
            out = val;
            return true;
        }
        shift += 7;
    }
    return false;
}

bool qpack_encode_headers(const H3HeaderList& headers, std::vector<uint8_t>& out) {
    out.push_back(0x00u);
    out.push_back(0x00u);

    const size_t nstatic = qpack_static_table_size();
    for (const auto& kv : headers) {
        const std::string& name = kv.first;
        const std::string& val = kv.second;

        int exact_idx = -1;
        int name_idx = -1;
        for (size_t i = 0; i < nstatic; ++i) {
            if (name == kQpackStaticTable[i].name) {
                if (name_idx < 0) name_idx = static_cast<int>(i);
                if (val == kQpackStaticTable[i].value) {
                    exact_idx = static_cast<int>(i);
                    break;
                }
            }
        }

        if (exact_idx >= 0) {
            qpack_encode_prefix_int(static_cast<uint64_t>(exact_idx), 6, 0xC0u, out);
        } else if (name_idx >= 0) {
            qpack_encode_prefix_int(static_cast<uint64_t>(name_idx), 4, 0x50u, out);
            qpack_encode_prefix_int(val.size(), 7, 0x00u, out);
            out.insert(out.end(), val.begin(), val.end());
        } else {
            qpack_encode_prefix_int(name.size(), 3, 0x20u, out);
            out.insert(out.end(), name.begin(), name.end());
            qpack_encode_prefix_int(val.size(), 7, 0x00u, out);
            out.insert(out.end(), val.begin(), val.end());
        }
    }
    return true;
}

bool qpack_decode_headers(const uint8_t* data, size_t len, H3HeaderList& out) {
    out.clear();
    if (!data || len < 2) return false;
    size_t pos = 0;

    uint64_t ric = 0;
    uint64_t delta_base = 0;
    if (!qpack_decode_prefix_int(data, len, pos, 8, ric)) return false;
    if (!qpack_decode_prefix_int(data, len, pos, 7, delta_base)) return false;
    if (ric != 0) return false;

    while (pos < len) {
        const uint8_t b = data[pos];
        if (b & 0x80u) {
            const bool is_static = (b & 0x40u) != 0;
            if (!is_static) return false;
            uint64_t idx = 0;
            if (!qpack_decode_prefix_int(data, len, pos, 6, idx)) return false;
            const QpackEntry* e = qpack_static_entry(static_cast<size_t>(idx));
            if (!e) return false;
            out.emplace_back(e->name, e->value);
        } else if ((b & 0xC0u) == 0x40u) {
            const bool is_static = (b & 0x10u) != 0;
            if (!is_static) return false;
            uint64_t idx = 0;
            if (!qpack_decode_prefix_int(data, len, pos, 4, idx)) return false;
            const QpackEntry* e = qpack_static_entry(static_cast<size_t>(idx));
            if (!e) return false;
            std::string val;
            if (!qpack_decode_string_prefixed(data, len, pos, 7, 0x80u, val)) return false;
            out.emplace_back(e->name, std::move(val));
        } else if ((b & 0xE0u) == 0x20u) {
            std::string name, val;
            if (!qpack_decode_string_prefixed(data, len, pos, 3, 0x08u, name)) return false;
            if (!qpack_decode_string_prefixed(data, len, pos, 7, 0x80u, val)) return false;
            out.emplace_back(std::move(name), std::move(val));
        } else {
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// Alt-Svc HTTP/3 Discovery Helper (RFC 7838)
// ---------------------------------------------------------------------------

bool parse_alt_svc_h3(std::string_view alt_svc_header, AltSvcEndpoint& out) {
    out = AltSvcEndpoint{};
    std::string_view s = trim_view(alt_svc_header);
    if (s.empty()) return false;
    if (ascii_ieq(s, "clear")) {
        out.clear = true;
        return false;
    }

    bool found = false;
    bool found_exact_h3 = false;

    size_t pos = 0;
    while (pos < s.size()) {
        size_t start = pos;
        bool in_quote = false;
        while (pos < s.size()) {
            char c = s[pos];
            if (c == '"' && (pos == start || s[pos - 1] != '\\')) in_quote = !in_quote;
            else if (c == ',' && !in_quote) break;
            ++pos;
        }
        std::string_view item = trim_view(s.substr(start, pos - start));
        if (pos < s.size() && s[pos] == ',') ++pos;
        if (item.empty()) continue;

        size_t semi = item.find(';');
        std::string_view main_part = trim_view(semi == std::string_view::npos ? item : item.substr(0, semi));
        size_t eq = main_part.find('=');
        if (eq == std::string_view::npos || eq == 0) continue;

        std::string proto = ascii_lower(trim_view(main_part.substr(0, eq)));
        bool is_exact_h3 = (proto == "h3");
        bool is_draft_h3 = ascii_istarts_with(proto, "h3-");
        if (!is_exact_h3 && !is_draft_h3) continue;

        std::string_view auth = trim_view(main_part.substr(eq + 1));
        if (auth.size() >= 2 && auth.front() == '"' && auth.back() == '"') {
            auth = auth.substr(1, auth.size() - 2);
        }

        std::string host;
        uint16_t port = 0;
        if (!parse_authority_host_port(auth, host, port)) continue;

        int64_t ma = 86400;
        if (semi != std::string_view::npos) {
            size_t ppos = semi + 1;
            while (ppos < item.size()) {
                size_t pnext = item.find(';', ppos);
                if (pnext == std::string_view::npos) pnext = item.size();
                std::string_view param = trim_view(item.substr(ppos, pnext - ppos));
                ppos = pnext + 1;
                size_t peq = param.find('=');
                if (peq == std::string_view::npos) continue;
                std::string_view pk = trim_view(param.substr(0, peq));
                std::string_view pv = trim_view(param.substr(peq + 1));
                if (ascii_ieq(pk, "ma") && !pv.empty()) {
                    int64_t acc = 0;
                    bool ok_num = true;
                    for (char ch : pv) {
                        if (!is_ascii_digit(ch)) { ok_num = false; break; }
                        int64_t d = static_cast<int64_t>(ch - '0');
                        if (acc > (INT64_MAX - d) / 10) { acc = INT64_MAX; }
                        else { acc = acc * 10 + d; }
                    }
                    if (ok_num) ma = acc;
                }
            }
        }

        if (!found || (is_exact_h3 && !found_exact_h3)) {
            out.protocol = std::move(proto);
            out.host = std::move(host);
            out.port = port;
            out.max_age = ma;
            out.clear = false;
            found = true;
            if (is_exact_h3) found_exact_h3 = true;
        }
    }
    return found;
}

// ---------------------------------------------------------------------------
// QUIC v1 UDP Transport & HTTP/3 Fetch Attempt
// ---------------------------------------------------------------------------

QuicTransport::QuicTransport() = default;
QuicTransport::~QuicTransport() { close(); }

bool QuicTransport::build_initial_packet(std::string_view sni_host,
                                         const std::vector<uint8_t>& dcid,
                                         const std::vector<uint8_t>& scid,
                                         const std::vector<uint8_t>& token,
                                         uint32_t packet_number,
                                         std::vector<uint8_t>& out_datagram,
                                         uint8_t out_client_priv[32]) {
    out_datagram.clear();
    if (dcid.empty() || dcid.size() > 20 || scid.size() > 20) return false;

    uint8_t priv[32]{}, pub[32]{}, rnd[32]{};
    if (!quic_fill_random(priv, 32) || !quic_fill_random(rnd, 32)) return false;
    if (!crypto::x25519_public(pub, priv)) return false;
    if (out_client_priv) std::memcpy(out_client_priv, priv, 32);

    auto push_u16 = [](std::vector<uint8_t>& v, uint16_t x) {
        v.push_back(static_cast<uint8_t>(x >> 8));
        v.push_back(static_cast<uint8_t>(x & 0xFFu));
    };

    // Build QUIC transport parameters (RFC 9000 §18)
    std::vector<uint8_t> tparams;
    auto push_tp_varint = [&](uint64_t id, uint64_t val) {
        quic_encode_varint(id, tparams);
        std::vector<uint8_t> enc;
        quic_encode_varint(val, enc);
        quic_encode_varint(enc.size(), tparams);
        tparams.insert(tparams.end(), enc.begin(), enc.end());
    };
    push_tp_varint(0x01, 30000);   // max_idle_timeout (30s)
    push_tp_varint(0x03, 1452);    // max_udp_payload_size
    push_tp_varint(0x04, 1048576); // initial_max_data
    push_tp_varint(0x05, 524288);  // initial_max_stream_data_bidi_local
    push_tp_varint(0x06, 524288);  // initial_max_stream_data_bidi_remote
    push_tp_varint(0x07, 131072);  // initial_max_stream_data_uni
    push_tp_varint(0x08, 100);     // initial_max_streams_bidi
    push_tp_varint(0x09, 16);      // initial_max_streams_uni
    // initial_source_connection_id (0x0f)
    quic_encode_varint(0x0f, tparams);
    quic_encode_varint(scid.size(), tparams);
    tparams.insert(tparams.end(), scid.begin(), scid.end());

    // Build TLS 1.3 ClientHello with SNI, ALPN "h3", key_share(x25519), quic_transport_parameters(0x0039)
    std::vector<uint8_t> exts;
    if (!sni_host.empty() && sni_host.size() <= 255) {
        push_u16(exts, 0x0000);
        push_u16(exts, static_cast<uint16_t>(sni_host.size() + 5));
        push_u16(exts, static_cast<uint16_t>(sni_host.size() + 3));
        exts.push_back(0x00);
        push_u16(exts, static_cast<uint16_t>(sni_host.size()));
        exts.insert(exts.end(), sni_host.begin(), sni_host.end());
    }
    // ALPN: "h3"
    push_u16(exts, 0x0010); push_u16(exts, 5); push_u16(exts, 3);
    exts.push_back(2); exts.push_back('h'); exts.push_back('3');
    // supported_groups (x25519)
    push_u16(exts, 0x000a); push_u16(exts, 4); push_u16(exts, 2); push_u16(exts, 0x001d);
    // signature_algorithms
    push_u16(exts, 0x000d); push_u16(exts, 12); push_u16(exts, 10);
    push_u16(exts, 0x0403); push_u16(exts, 0x0804); push_u16(exts, 0x0807); push_u16(exts, 0x0503); push_u16(exts, 0x0401);
    // supported_versions (TLS 1.3)
    push_u16(exts, 0x002b); push_u16(exts, 3); exts.push_back(2); push_u16(exts, 0x0304);
    // key_share (x25519)
    push_u16(exts, 0x0033); push_u16(exts, 38); push_u16(exts, 36); push_u16(exts, 0x001d); push_u16(exts, 32);
    exts.insert(exts.end(), pub, pub + 32);
    // quic_transport_parameters (0x0039)
    push_u16(exts, 0x0039); push_u16(exts, static_cast<uint16_t>(tparams.size()));
    exts.insert(exts.end(), tparams.begin(), tparams.end());

    std::vector<uint8_t> ch;
    ch.push_back(1);
    ch.push_back(0); ch.push_back(0); ch.push_back(0);
    push_u16(ch, 0x0303);
    ch.insert(ch.end(), rnd, rnd + 32);
    ch.push_back(0); // QUIC TLS 1.3 uses empty legacy_session_id
    push_u16(ch, 4);
    push_u16(ch, 0x1301);
    push_u16(ch, 0x1303);
    ch.push_back(1); ch.push_back(0);
    push_u16(ch, static_cast<uint16_t>(exts.size()));
    ch.insert(ch.end(), exts.begin(), exts.end());
    const size_t ch_body = ch.size() - 4;
    ch[1] = static_cast<uint8_t>((ch_body >> 16) & 0xFFu);
    ch[2] = static_cast<uint8_t>((ch_body >> 8) & 0xFFu);
    ch[3] = static_cast<uint8_t>(ch_body & 0xFFu);

    // QUIC CRYPTO frame (type 0x06, offset 0, len, data)
    std::vector<uint8_t> payload;
    payload.push_back(0x06u);
    quic_encode_varint(0, payload);
    quic_encode_varint(ch.size(), payload);
    payload.insert(payload.end(), ch.begin(), ch.end());

    // Pad Initial datagram to >= 1200 bytes (RFC 9000 §14.1)
    const uint8_t pn_len = 2;
    const size_t approx_hdr = 1 + 4 + 1 + dcid.size() + 1 + scid.size() +
                              quic_varint_len(token.size()) + token.size() + 2 + pn_len;
    const size_t target_plain = (approx_hdr + payload.size() + crypto::kGcmTag < 1200u)
                                    ? (1200u - approx_hdr - crypto::kGcmTag)
                                    : payload.size();
    if (payload.size() < target_plain) {
        payload.resize(target_plain, 0x00u); // PADDING frames
    }

    QuicPacketHeader hdr;
    hdr.is_long = true;
    hdr.fixed_bit = true;
    hdr.long_type = QuicLongPacketType::Initial;
    hdr.version = kQuicVersion1;
    hdr.dcid = dcid;
    hdr.scid = scid;
    hdr.token = token;
    hdr.packet_number_len = pn_len;
    hdr.packet_number = packet_number;
    hdr.payload_length = pn_len + payload.size() + crypto::kGcmTag;

    std::vector<uint8_t> header_bytes;
    if (!quic_encode_header(hdr, header_bytes)) return false;
    const size_t pn_offset = header_bytes.size();
    header_bytes.push_back(static_cast<uint8_t>((packet_number >> 8) & 0xFFu));
    header_bytes.push_back(static_cast<uint8_t>(packet_number & 0xFFu));

    // Derive RFC 9001 Initial client keys & seal payload with AES-128-GCM
    uint8_t c_key[16]{}, c_iv[12]{}, c_hp[16]{};
    quic_derive_initial_keys(dcid, true, c_key, c_iv, c_hp);
    uint8_t nonce[12];
    std::memcpy(nonce, c_iv, 12);
    nonce[10] ^= static_cast<uint8_t>((packet_number >> 8) & 0xFFu);
    nonce[11] ^= static_cast<uint8_t>(packet_number & 0xFFu);

    out_datagram = header_bytes;
    const size_t ct_off = out_datagram.size();
    out_datagram.resize(ct_off + payload.size() + crypto::kGcmTag);
    crypto::AesGcm gcm(c_key, 16);
    gcm.seal(out_datagram.data() + ct_off, out_datagram.data() + ct_off + payload.size(),
             nonce, header_bytes.data(), header_bytes.size(), payload.data(), payload.size());

    // Apply RFC 9001 §5.4.1 AES-ECB Header Protection using sample at pn_offset + 4
    const size_t sample_off = pn_offset + 4;
    if (sample_off + 16 <= out_datagram.size()) {
        uint8_t mask[16]{};
        crypto::Aes hp_aes(c_hp, 16);
        hp_aes.encrypt(out_datagram.data() + sample_off, mask);
        out_datagram[0] ^= (mask[0] & 0x0Fu); // Long header protects low 4 bits
        for (uint8_t i = 0; i < pn_len; ++i) {
            out_datagram[pn_offset + i] ^= mask[1 + i];
        }
    }
    return true;
}

bool QuicTransport::connect_udp(const std::string& host, uint16_t port, std::string& error,
                                const CancelToken& cancel, int handshake_timeout_ms) {
    close();
    if (cancel.is_cancelled()) {
        error = "QUIC handshake cancelled";
        return false;
    }
#ifdef BRWSR_KRNL
    (void)host;
    (void)port;
    (void)handshake_timeout_ms;
    error = "QUIC UDP transport unavailable on krnl";
    return false;
#else
    struct addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    std::string port_s = std::to_string(port);
    if (::getaddrinfo(host.c_str(), port_s.c_str(), &hints, &res) != 0 || !res) {
        error = "QUIC DNS resolution failed";
        return false;
    }
    int s = -1;
    for (struct addrinfo* p = res; p; p = p->ai_next) {
        s = sockets::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (s < 0) continue;
        int fl = sockets::get_flags(s);
        if (fl >= 0) sockets::set_flags(s, fl | sockets::kNonblocking);
        if (::connect(s, p->ai_addr, p->ai_addrlen) == 0) {
            break;
        }
        sockets::close(s);
        s = -1;
    }
    ::freeaddrinfo(res);
    if (s < 0) {
        error = "QUIC UDP socket connect failed";
        return false;
    }
    _fd = s;
    _dcid.resize(8);
    _scid.resize(8);
    if (!quic_fill_random(_dcid.data(), _dcid.size()) || !quic_fill_random(_scid.data(), _scid.size())) {
        error = "QUIC CSPRNG unavailable";
        close();
        return false;
    }
    _next_pn = 0;

    std::vector<uint8_t> init_dgram;
    if (!build_initial_packet(host, _dcid, _scid, {}, _next_pn++, init_dgram)) {
        error = "QUIC Initial packet build failed";
        close();
        return false;
    }
    if (send_datagram(init_dgram.data(), init_dgram.size()) <= 0) {
        error = "QUIC UDP Initial send failed";
        close();
        return false;
    }

    uint8_t rx[2048];
    ssize_t n = recv_datagram(rx, sizeof(rx), cancel, handshake_timeout_ms > 0 ? handshake_timeout_ms : 350);
    if (n <= 0) {
        error = cancel.is_cancelled() ? "QUIC handshake cancelled" : "QUIC UDP handshake timed out";
        close();
        return false;
    }

    QuicPacketHeader shdr;
    size_t consumed = 0;
    if (!quic_decode_header(rx, static_cast<size_t>(n), _scid.size(), shdr, consumed) || !shdr.is_long) {
        error = "QUIC invalid server response";
        close();
        return false;
    }
    if (shdr.version == 0) {
        error = "QUIC version negotiation unsupported";
        close();
        return false;
    }
    // Server responded over UDP QUIC! Full 1-RTT TLS-in-QUIC + QPACK stream exchange is
    // negotiated in subsequent rounds; for now return handshake status cleanly.
    return true;
#endif
}

ssize_t QuicTransport::send_datagram(const uint8_t* data, size_t len) {
#ifdef BRWSR_KRNL
    (void)data;
    (void)len;
    return -1;
#else
    if (_fd < 0 || !data || len == 0) return -1;
    for (;;) {
        ssize_t w = sockets::send(_fd, data, len, 0);
        if (w < 0 && errno == EINTR) continue;
        return w;
    }
#endif
}

ssize_t QuicTransport::recv_datagram(uint8_t* buf, size_t cap, const CancelToken& cancel, int timeout_ms) {
#ifdef BRWSR_KRNL
    (void)buf;
    (void)cap;
    (void)cancel;
    (void)timeout_ms;
    return -1;
#else
    if (_fd < 0 || !buf || cap == 0) return -1;
    const int64_t deadline_ms = quic_monotonic_ms() + (timeout_ms > 0 ? timeout_ms : 350);
    for (;;) {
        if (cancel.is_cancelled()) return -1;
        int64_t rem = deadline_ms - quic_monotonic_ms();
        if (rem <= 0) return -1;
        int slice = static_cast<int>(std::min<int64_t>(rem, 50));
        auto pfd = sockets::poll_fd(_fd, POLLIN);
        int pr = sockets::poll(&pfd, 1, slice);
        if (pr > 0 && (pfd.revents & POLLIN)) {
            ssize_t r = sockets::recv(_fd, buf, cap, 0);
            if (r < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
            return r;
        }
        if (pr > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) return -1;
        if (pr < 0 && errno != EINTR) return -1;
    }
#endif
}

void QuicTransport::close() {
    if (_fd >= 0) {
        sockets::close(_fd);
        _fd = -1;
    }
    _dcid.clear();
    _scid.clear();
    _next_pn = 0;
}

H3FetchResult h3_fetch(const std::string& host, uint16_t port,
                       const H3HeaderList& req_headers,
                       const uint8_t* req_body, size_t req_body_len,
                       const CancelToken& cancel,
                       int handshake_timeout_ms) {
    H3FetchResult res;
    if (cancel.is_cancelled()) {
        res.error = "HTTP/3 request cancelled";
        res.handshake_failed = true;
        return res;
    }

    // Encode HTTP/3 request frames ahead of time to validate QPACK/H3 framing cleanly
    std::vector<uint8_t> h3_req_stream;
    H3Frame h_frame;
    h_frame.type = static_cast<uint64_t>(H3FrameType::Headers);
    if (!qpack_encode_headers(req_headers, h_frame.payload) || !h3_encode_frame(h_frame, h3_req_stream)) {
        res.error = "HTTP/3 header encoding failed";
        res.handshake_failed = true;
        return res;
    }
    if (req_body && req_body_len > 0) {
        H3Frame d_frame;
        d_frame.type = static_cast<uint64_t>(H3FrameType::Data);
        d_frame.payload.assign(req_body, req_body + req_body_len);
        h3_encode_frame(d_frame, h3_req_stream);
    }

    QuicTransport qt;
    std::string err;
    if (!qt.connect_udp(host, port, err, cancel, handshake_timeout_ms)) {
        res.error = err.empty() ? "QUIC handshake failed" : std::move(err);
        res.handshake_failed = true;
        return res;
    }

    // UDP QUIC Initial probe succeeded; 1-RTT QUIC loss-recovery/stream-mux state machine
    // falls back cleanly to HTTP/2 over TLS until full 1-RTT QUIC stream state is established.
    qt.close();
    res.error = "HTTP/3 1-RTT stream transport fallback to HTTP/2";
    res.handshake_failed = true;
    return res;
}

} // namespace brwsr
