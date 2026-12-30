// HTTP/3 (RFC 9114), QUIC v1 (RFC 9000), and QPACK (RFC 9204) foundation
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "net/quic.h"

#include "abi/endian.h"
#include "core/str.h"
#include "net/http2.h"

#include <cstring>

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
            // Version Negotiation packet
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

    // Short Header (1-RTT, RFC 9000 §17.3)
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
        if (len < 7) return false; // 1 first + 4 version + 1 dcid_len + 1 scid_len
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
            // Version Negotiation: remaining bytes are 32-bit version numbers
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

    // Short Header (1-RTT)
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
    // RFC 9204 §4.5.1: Encoded Field Section Prefix (RIC=0, S=0, Delta Base=0)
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
            // Indexed Field Line (1 T=1, 6-bit prefix): RFC 9204 §4.5.2
            qpack_encode_prefix_int(static_cast<uint64_t>(exact_idx), 6, 0xC0u, out);
        } else if (name_idx >= 0) {
            // Literal Field Line With Name Reference (01 N=0 T=1, 4-bit prefix): RFC 9204 §4.5.4
            qpack_encode_prefix_int(static_cast<uint64_t>(name_idx), 4, 0x50u, out);
            qpack_encode_prefix_int(val.size(), 7, 0x00u, out);
            out.insert(out.end(), val.begin(), val.end());
        } else {
            // Literal Field Line With Literal Name (001 N=0 H=0, 3-bit prefix): RFC 9204 §4.5.6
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

    // RFC 9204 §4.5.1: Encoded Field Section Prefix
    uint64_t ric = 0;
    uint64_t delta_base = 0;
    if (!qpack_decode_prefix_int(data, len, pos, 8, ric)) return false;
    if (!qpack_decode_prefix_int(data, len, pos, 7, delta_base)) return false;
    // Stateless QPACK mode (SETTINGS_QPACK_MAX_TABLE_CAPACITY = 0) requires RIC == 0
    if (ric != 0) return false;

    while (pos < len) {
        const uint8_t b = data[pos];
        if (b & 0x80u) {
            // 1 T ... : Indexed Field Line (RFC 9204 §4.5.2)
            const bool is_static = (b & 0x40u) != 0;
            if (!is_static) return false;
            uint64_t idx = 0;
            if (!qpack_decode_prefix_int(data, len, pos, 6, idx)) return false;
            const QpackEntry* e = qpack_static_entry(static_cast<size_t>(idx));
            if (!e) return false;
            out.emplace_back(e->name, e->value);
        } else if ((b & 0xC0u) == 0x40u) {
            // 01 N T ... : Literal Field Line With Name Reference (RFC 9204 §4.5.4)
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
            // 001 N H ... : Literal Field Line With Literal Name (RFC 9204 §4.5.6)
            std::string name, val;
            if (!qpack_decode_string_prefixed(data, len, pos, 3, 0x08u, name)) return false;
            if (!qpack_decode_string_prefixed(data, len, pos, 7, 0x80u, val)) return false;
            out.emplace_back(std::move(name), std::move(val));
        } else {
            // Post-Base Indexed (0001...) or Literal With Post-Base Name Ref (0000...) require dynamic table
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
        // Split comma-separated alt-values while respecting quoted strings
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

        // First segment before ';' is protocol="authority"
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

} // namespace brwsr
