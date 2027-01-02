// RFC 9113 HTTP/2 framing + RFC 7541 HPACK header compression + multiplexed H2Session
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "net/http2.h"
#include "core/bytes.h"
#include "net/resource_log.h"

#include "abi/endian.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <time.h>

#ifndef BRWSR_KRNL
#include "net/socket.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#endif

namespace brwsr {

namespace {

// RFC 7541 Appendix A: Static Table (1-indexed, 61 entries)
struct StaticHdr {
    const char* name;
    const char* value;
};

constexpr StaticHdr kStaticTable[61] = {
    {":authority", ""},
    {":method", "GET"},
    {":method", "POST"},
    {":path", "/"},
    {":path", "/index.html"},
    {":scheme", "http"},
    {":scheme", "https"},
    {":status", "200"},
    {":status", "204"},
    {":status", "206"},
    {":status", "304"},
    {":status", "400"},
    {":status", "404"},
    {":status", "500"},
    {"accept-charset", ""},
    {"accept-encoding", "gzip, deflate"},
    {"accept-language", ""},
    {"accept-ranges", ""},
    {"accept", ""},
    {"access-control-allow-origin", ""},
    {"age", ""},
    {"allow", ""},
    {"authorization", ""},
    {"cache-control", ""},
    {"content-disposition", ""},
    {"content-encoding", ""},
    {"content-language", ""},
    {"content-length", ""},
    {"content-location", ""},
    {"content-range", ""},
    {"content-type", ""},
    {"cookie", ""},
    {"date", ""},
    {"etag", ""},
    {"expect", ""},
    {"expires", ""},
    {"from", ""},
    {"host", ""},
    {"if-match", ""},
    {"if-modified-since", ""},
    {"if-none-match", ""},
    {"if-range", ""},
    {"if-unmodified-since", ""},
    {"last-modified", ""},
    {"link", ""},
    {"location", ""},
    {"max-forwards", ""},
    {"proxy-authenticate", ""},
    {"proxy-authorization", ""},
    {"range", ""},
    {"referer", ""},
    {"refresh", ""},
    {"retry-after", ""},
    {"server", ""},
    {"set-cookie", ""},
    {"strict-transport-security", ""},
    {"transfer-encoding", ""},
    {"user-agent", ""},
    {"vary", ""},
    {"via", ""},
    {"www-authenticate", ""},
};

// RFC 7541 Appendix B: Canonical Huffman Code Table (code, bit_len) for symbols 0..255 + EOS(256)
struct HuffSym {
    uint32_t code;
    uint8_t bits;
};

constexpr HuffSym kHuffTable[257] = {
    {0x1ff8,13},{0x7fffd8,23},{0xfffffe2,28},{0xfffffe3,28},{0xfffffe4,28},{0xfffffe5,28},{0xfffffe6,28},{0xfffffe7,28},
    {0xfffffe8,28},{0xffffea,24},{0x3ffffffc,30},{0xfffffe9,28},{0xfffffea,28},{0x3ffffffd,30},{0xfffffeb,28},{0xfffffec,28},
    {0xfffffed,28},{0xfffffee,28},{0xfffffef,28},{0xffffff0,28},{0xffffff1,28},{0xffffff2,28},{0x3ffffffe,30},{0xffffff3,28},
    {0xffffff4,28},{0xffffff5,28},{0xffffff6,28},{0xffffff7,28},{0xffffff8,28},{0xffffff9,28},{0xffffffa,28},{0xffffffb,28},
    {0x14,6},{0x3f8,10},{0x3f9,10},{0xffa,12},{0x1ff9,13},{0x15,6},{0xf8,8},{0x7fa,11},
    {0x3fa,10},{0x3fb,10},{0xf9,8},{0x7fb,11},{0xfa,8},{0x16,6},{0x17,6},{0x18,6},
    {0x0,5},{0x1,5},{0x2,5},{0x19,6},{0x1a,6},{0x1b,6},{0x1c,6},{0x1d,6},
    {0x1e,6},{0x1f,6},{0x5c,7},{0xfb,8},{0x7ffc,15},{0x20,6},{0xffb,12},{0x3fc,10},
    {0x1ffa,13},{0x21,6},{0x5d,7},{0x5e,7},{0x5f,7},{0x60,7},{0x61,7},{0x62,7},
    {0x63,7},{0x64,7},{0x65,7},{0x66,7},{0x67,7},{0x68,7},{0x69,7},{0x6a,7},
    {0x6b,7},{0x6c,7},{0x6d,7},{0x6e,7},{0x6f,7},{0x70,7},{0x71,7},{0x72,7},
    {0xfc,8},{0x73,7},{0xfd,8},{0x1ffb,13},{0x7fff0,19},{0x1ffc,13},{0x3ffc,14},{0x22,6},
    {0x7ffd,15},{0x3,5},{0x23,6},{0x4,5},{0x24,6},{0x5,5},{0x25,6},{0x26,6},
    {0x27,6},{0x6,5},{0x74,7},{0x75,7},{0x28,6},{0x29,6},{0x2a,6},{0x7,5},
    {0x2b,6},{0x76,7},{0x2c,6},{0x8,5},{0x9,5},{0x2d,6},{0x77,7},{0x78,7},
    {0x79,7},{0x7a,7},{0x7b,7},{0x7ffe,15},{0x7fc,11},{0x3ffd,14},{0x1ffd,13},{0xffffffc,28},
    {0xfffe6,20},{0x3fffd2,22},{0xfffe7,20},{0xfffe8,20},{0x3fffd3,22},{0x3fffd4,22},{0x3fffd5,22},{0x7fffd9,23},
    {0x3fffd6,22},{0x7fffda,23},{0x7fffdb,23},{0x7fffdc,23},{0x7fffdd,23},{0x7fffde,23},{0xffffeb,24},{0x7fffdf,23},
    {0xffffec,24},{0xffffed,24},{0x3fffd7,22},{0x7fffe0,23},{0xffffee,24},{0x7fffe1,23},{0x7fffe2,23},{0x7fffe3,23},
    {0x7fffe4,23},{0x1fffdc,21},{0x3fffd8,22},{0x7fffe5,23},{0x3fffd9,22},{0x7fffe6,23},{0x7fffe7,23},{0xffffef,24},
    {0x3fffda,22},{0x1fffdd,21},{0xfffe9,20},{0x3fffdb,22},{0x3fffdc,22},{0x7fffe8,23},{0x7fffe9,23},{0x1fffde,21},
    {0x7fffea,23},{0x3fffdd,22},{0x3fffde,22},{0xfffff0,24},{0x1fffdf,21},{0x3fffdf,22},{0x7fffeb,23},{0x7fffec,23},
    {0x1fffe0,21},{0x1fffe1,21},{0x3fffe0,22},{0x1fffe2,21},{0x7fffed,23},{0x3fffe1,22},{0x7fffee,23},{0x7fffef,23},
    {0xfffea,20},{0x3fffe2,22},{0x3fffe3,22},{0x3fffe4,22},{0x7ffff0,23},{0x3fffe5,22},{0x3fffe6,22},{0x7ffff1,23},
    {0x3ffffe0,26},{0x3ffffe1,26},{0xfffeb,20},{0x7fff1,19},{0x3fffe7,22},{0x7ffff2,23},{0x3fffe8,22},{0x1ffffec,25},
    {0x3ffffe2,26},{0x3ffffe3,26},{0x3ffffe4,26},{0x7ffffde,27},{0x7ffffdf,27},{0x3ffffe5,26},{0xfffff1,24},{0x1ffffed,25},
    {0x7fff2,19},{0x1fffe3,21},{0x3ffffe6,26},{0x7ffffe0,27},{0x7ffffe1,27},{0x3ffffe7,26},{0x7ffffe2,27},{0xfffff2,24},
    {0x1fffe4,21},{0x1fffe5,21},{0x3ffffe8,26},{0x3ffffe9,26},{0xffffffd,28},{0x7ffffe3,27},{0x7ffffe4,27},{0x7ffffe5,27},
    {0xfffec,20},{0xfffff3,24},{0xfffed,20},{0x1fffe6,21},{0x3fffe9,22},{0x1fffe7,21},{0x1fffe8,21},{0x7ffff3,23},
    {0x3fffea,22},{0x3fffeb,22},{0x1ffffee,25},{0x1ffffef,25},{0xfffff4,24},{0xfffff5,24},{0x3ffffea,26},{0x7ffff4,23},
    {0x3ffffeb,26},{0x7ffffe6,27},{0x3ffffec,26},{0x3ffffed,26},{0x7ffffe7,27},{0x7ffffe8,27},{0x7ffffe9,27},{0x7ffffea,27},
    {0x7ffffeb,27},{0xffffffe,28},{0x7ffffec,27},{0x7ffffed,27},{0x7ffffee,27},{0x7ffffef,27},{0x7fffff0,27},{0x3ffffee,26},
    {0x3fffffff,30}, // 256: EOS
};

struct HuffNode {
    int16_t child[2] = {-1, -1};
    int16_t sym = -1;
};

constexpr std::array<HuffNode, 513> build_huff_trie() {
    std::array<HuffNode, 513> nodes{};
    int next_node = 1;
    for (int s = 0; s < 257; ++s) {
        int cur = 0;
        uint32_t code = kHuffTable[s].code;
        uint8_t bits = kHuffTable[s].bits;
        for (int b = bits - 1; b >= 0; --b) {
            int bit = static_cast<int>((code >> b) & 1u);
            if (nodes[static_cast<size_t>(cur)].child[bit] < 0) {
                nodes[static_cast<size_t>(cur)].child[bit] = static_cast<int16_t>(next_node++);
            }
            cur = nodes[static_cast<size_t>(cur)].child[bit];
        }
        nodes[static_cast<size_t>(cur)].sym = static_cast<int16_t>(s);
    }
    return nodes;
}

// Compile-time immutable RFC 7541 Appendix B Huffman trie (thread-safe with -fno-threadsafe-statics)
inline constexpr std::array<HuffNode, 513> kHuffTrie = build_huff_trie();

int64_t h2_monotonic_ms() {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + static_cast<int64_t>(ts.tv_nsec / 1000000);
}

void encode_int(uint32_t value, uint8_t prefix_bits, uint8_t prefix_mask, std::vector<uint8_t>& out) {
    const uint32_t max_pfx = (1u << prefix_bits) - 1u;
    if (value < max_pfx) {
        out.push_back(static_cast<uint8_t>(prefix_mask | value));
        return;
    }
    out.push_back(static_cast<uint8_t>(prefix_mask | max_pfx));
    value -= max_pfx;
    while (value >= 128u) {
        out.push_back(static_cast<uint8_t>((value & 0x7Fu) | 0x80u));
        value >>= 7;
    }
    out.push_back(static_cast<uint8_t>(value));
}

bool decode_int(const uint8_t* data, size_t len, size_t& pos, uint8_t prefix_bits, uint32_t& out) {
    if (pos >= len) return false;
    const uint32_t max_pfx = (1u << prefix_bits) - 1u;
    uint32_t val = data[pos++] & max_pfx;
    if (val < max_pfx) {
        out = val;
        return true;
    }
    uint32_t shift = 0;
    while (pos < len) {
        uint8_t b = data[pos++];
        if (shift > 28) return false;
        if (shift == 28 && (b & 0x7Fu) > 0x0Fu) return false;
        uint32_t add = static_cast<uint32_t>(b & 0x7Fu) << shift;
        if (val > 0xFFFFFFFFu - add) return false;
        val += add;
        if ((b & 0x80u) == 0) {
            out = val;
            return true;
        }
        shift += 7;
    }
    return false;
}

inline constexpr uint32_t kH2ConnInitialWindow   = 4u * 1024u * 1024u; // 4 MiB
inline constexpr uint32_t kH2StreamInitialWindow = 2u * 1024u * 1024u; // 2 MiB
inline constexpr uint32_t kH2WindowUpdateThresh  = 256u * 1024u;       // 256 KiB

size_t huff_encoded_size(std::string_view s) {
    size_t bits = 0;
    for (unsigned char c : s) bits += kHuffTable[c].bits;
    return (bits + 7u) / 8u;
}

void huff_append_bytes(std::string_view s, std::vector<uint8_t>& out) {
    uint64_t acc = 0;
    int bits = 0;
    for (unsigned char c : s) {
        const HuffSym& sym = kHuffTable[c];
        acc = (acc << sym.bits) | sym.code;
        bits += sym.bits;
        while (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((acc >> bits) & 0xFFu));
        }
    }
    if (bits > 0) {
        const int rem = 8 - bits;
        const uint8_t tail = static_cast<uint8_t>(((acc << rem) | ((1u << rem) - 1u)) & 0xFFu);
        out.push_back(tail);
    }
}

void encode_string(std::string_view s, std::vector<uint8_t>& out) {
    const size_t hlen = huff_encoded_size(s);
    if (hlen < s.size()) {
        encode_int(static_cast<uint32_t>(hlen), 7, 0x80u, out);
        out.reserve(out.size() + hlen);
        huff_append_bytes(s, out);
    } else {
        encode_int(static_cast<uint32_t>(s.size()), 7, 0x00u, out);
        out.insert(out.end(), s.begin(), s.end());
    }
}

bool decode_string(const uint8_t* data, size_t len, size_t& pos, std::string& out) {
    if (pos >= len) return false;
    const bool huff = (data[pos] & 0x80u) != 0;
    uint32_t slen = 0;
    if (!decode_int(data, len, pos, 7, slen)) return false;
    if (slen > len - pos) return false;
    if (huff) {
        if (!hpack_huffman_decode(data + pos, slen, out)) return false;
    } else {
        out.assign(reinterpret_cast<const char*>(data + pos), slen);
    }
    pos += slen;
    return true;
}

bool read_exact_fn(const H2ReadFn& read_fn, uint8_t* dst, size_t n) {
    size_t got = 0;
    while (got < n) {
        ssize_t r = read_fn(dst + got, n - got);
        if (r <= 0) return false;
        got += static_cast<size_t>(r);
    }
    return true;
}

void append_frame(std::vector<uint8_t>& dst, H2FrameType type, uint8_t flags, uint32_t stream_id,
                  const uint8_t* payload, size_t plen) {
    const size_t base = dst.size();
    dst.resize(base + 9 + plen);
    uint8_t* p = dst.data() + base;
    p[0] = static_cast<uint8_t>((plen >> 16) & 0xFFu);
    p[1] = static_cast<uint8_t>((plen >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>(plen & 0xFFu);
    p[3] = static_cast<uint8_t>(type);
    p[4] = flags;
    abi::wr_be32(p + 5, stream_id & 0x7FFFFFFFu);
    if (plen > 0 && payload) std::memcpy(p + 9, payload, plen);
}

void append_preface_and_settings(std::vector<uint8_t>& out) {
    out.insert(out.end(), kHttp2ClientPreface.begin(), kHttp2ClientPreface.end());
    // SETTINGS: HEADER_TABLE_SIZE(0x1)=64 KiB, ENABLE_PUSH(0x2)=0,
    //           INITIAL_WINDOW_SIZE(0x4)=2 MiB, MAX_FRAME_SIZE(0x5)=64 KiB,
    //           NO_RFC7540_PRIORITIES(0x9)=1 (RFC 9218)
    uint8_t settings_pl[30];
    abi::wr_be16(settings_pl + 0,  0x0001u); abi::wr_be32(settings_pl + 2,  65536u);
    abi::wr_be16(settings_pl + 6,  0x0002u); abi::wr_be32(settings_pl + 8,  0u);
    abi::wr_be16(settings_pl + 12, 0x0004u); abi::wr_be32(settings_pl + 14, kH2StreamInitialWindow);
    abi::wr_be16(settings_pl + 18, 0x0005u); abi::wr_be32(settings_pl + 20, 65536u);
    abi::wr_be16(settings_pl + 24, 0x0009u); abi::wr_be32(settings_pl + 26, 1u);
    append_frame(out, H2FrameType::Settings, 0, 0, settings_pl, sizeof(settings_pl));
    // Connection WINDOW_UPDATE to 4 MiB
    uint8_t wu_pl[4];
    abi::wr_be32(wu_pl, kH2ConnInitialWindow - 65535u);
    append_frame(out, H2FrameType::WindowUpdate, 0, 0, wu_pl, sizeof(wu_pl));
}

size_t parse_cl_reserve_hint(std::string_view val) {
    constexpr size_t kMaxReserve = 64u << 20; // 64 MiB clamp
    size_t i = 0;
    while (i < val.size() && (val[i] == ' ' || val[i] == '\t')) ++i;
    if (i >= val.size() || val[i] < '0' || val[i] > '9') return 0;
    uint64_t acc = 0;
    for (; i < val.size(); ++i) {
        if (val[i] < '0' || val[i] > '9') break;
        acc = acc * 10u + static_cast<uint64_t>(val[i] - '0');
        if (acc >= kMaxReserve) return kMaxReserve;
    }
    return static_cast<size_t>(acc);
}

void append_headers_frames(std::vector<uint8_t>& out, uint32_t sid,
                           const std::vector<uint8_t>& hblock,
                           bool end_stream, uint32_t max_frame_size) {
    const size_t lim = std::max<uint32_t>(16384u, max_frame_size);
    if (hblock.size() <= lim) {
        uint8_t fl = h2_flags::kEndHeaders | (end_stream ? h2_flags::kEndStream : 0);
        append_frame(out, H2FrameType::Headers, fl, sid, hblock.data(), hblock.size());
        return;
    }
    size_t off = 0;
    bool first = true;
    while (off < hblock.size()) {
        const size_t take = std::min(lim, hblock.size() - off);
        const bool last = (off + take == hblock.size());
        uint8_t fl = last ? h2_flags::kEndHeaders : 0;
        if (first && end_stream) fl |= h2_flags::kEndStream;
        append_frame(out, first ? H2FrameType::Headers : H2FrameType::Continuation,
                     fl, sid, hblock.data() + off, take);
        off += take;
        first = false;
    }
}

} // namespace

std::vector<uint8_t> h2_encode_frame(const H2Frame& frame) {
    const uint32_t plen = static_cast<uint32_t>(frame.payload.size());
    std::vector<uint8_t> out(9 + plen);
    out[0] = static_cast<uint8_t>((plen >> 16) & 0xFFu);
    out[1] = static_cast<uint8_t>((plen >> 8) & 0xFFu);
    out[2] = static_cast<uint8_t>(plen & 0xFFu);
    out[3] = static_cast<uint8_t>(frame.type);
    out[4] = frame.flags;
    abi::wr_be32(out.data() + 5, frame.stream_id & 0x7FFFFFFFu);
    if (plen > 0) std::memcpy(out.data() + 9, frame.payload.data(), plen);
    return out;
}

bool h2_decode_frame(const uint8_t* data, size_t len, H2Frame& out, size_t& consumed) {
    consumed = 0;
    if (!data || len < 9) return false;
    const uint32_t plen = (static_cast<uint32_t>(data[0]) << 16) |
                          (static_cast<uint32_t>(data[1]) << 8) |
                          static_cast<uint32_t>(data[2]);
    if (len < 9u + plen) return false;
    out.type = static_cast<H2FrameType>(data[3]);
    out.flags = data[4];
    out.stream_id = abi::rd_be32(data + 5) & 0x7FFFFFFFu;
    out.payload.assign(data + 9, data + 9 + plen);
    consumed = 9u + plen;
    return true;
}

void hpack_huffman_encode(std::string_view src, std::vector<uint8_t>& out) {
    out.clear();
    out.reserve(huff_encoded_size(src));
    huff_append_bytes(src, out);
}

bool hpack_huffman_decode(const uint8_t* src, size_t len, std::string& out) {
    const auto& trie = kHuffTrie;
    out.clear();
    out.reserve(len * 2);
    int cur = 0;
    int pending_bits = 0;
    bool all_ones = true;
    for (size_t i = 0; i < len; ++i) {
        uint8_t byte = src[i];
        for (int b = 7; b >= 0; --b) {
            int bit = (byte >> b) & 1;
            if (!bit) all_ones = false;
            int nxt = trie[cur].child[bit];
            if (nxt < 0) return false;
            cur = nxt;
            ++pending_bits;
            if (trie[cur].sym >= 0) {
                if (trie[cur].sym == 256) return false; // EOS in stream is invalid
                out.push_back(static_cast<char>(trie[cur].sym));
                cur = 0;
                pending_bits = 0;
                all_ones = true;
            }
        }
    }
    return pending_bits <= 7 && all_ones;
}

void HpackCodec::resize_dynamic(size_t sz) {
    _max_table_size = sz;
    while (_dyn_size > _max_table_size && !_dyn.empty()) {
        _dyn_size -= _dyn.back().size();
        _dyn.pop_back();
    }
}

void HpackCodec::set_max_table_size(size_t sz) {
    if (sz != _max_table_size) _pending_size_update = true;
    resize_dynamic(sz);
}

void HpackCodec::insert_dynamic(std::string name, std::string value) {
    Entry e{std::move(name), std::move(value)};
    const size_t esz = e.size();
    while (_dyn_size + esz > _max_table_size && !_dyn.empty()) {
        _dyn_size -= _dyn.back().size();
        _dyn.pop_back();
    }
    if (esz <= _max_table_size) {
        _dyn.push_front(std::move(e));
        _dyn_size += esz;
    }
}

bool HpackCodec::lookup_index(size_t idx, std::string& name, std::string& value) const {
    if (idx == 0) return false;
    if (idx <= 61) {
        name = kStaticTable[idx - 1].name;
        value = kStaticTable[idx - 1].value;
        return true;
    }
    const size_t d = idx - 62;
    if (d < _dyn.size()) {
        name = _dyn[d].name;
        value = _dyn[d].value;
        return true;
    }
    return false;
}

void HpackCodec::encode(const H2HeaderList& headers, std::vector<uint8_t>& out) {
    if (_pending_size_update) {
        encode_int(static_cast<uint32_t>(_max_table_size), 5, 0x20u, out);
        _pending_size_update = false;
    }
    for (const auto& kv : headers) {
        const bool sensitive = (kv.first == "cookie" || kv.first == "authorization" ||
                                kv.first == "proxy-authorization");

        size_t full_idx = 0;
        size_t name_idx = 0;
        for (size_t i = 0; i < 61; ++i) {
            if (kv.first == kStaticTable[i].name) {
                if (name_idx == 0) name_idx = i + 1;
                if (!sensitive && kv.second == kStaticTable[i].value) {
                    full_idx = i + 1;
                    break;
                }
            }
        }
        if (full_idx == 0 && !sensitive) {
            for (size_t i = 0; i < _dyn.size(); ++i) {
                if (kv.first == _dyn[i].name) {
                    if (name_idx == 0) name_idx = 62 + i;
                    if (kv.second == _dyn[i].value) {
                        full_idx = 62 + i;
                        break;
                    }
                }
            }
        }

        if (sensitive) {
            // RFC 7541 §6.2.3: Literal Header Field Never Indexed (0x10)
            if (name_idx > 0) {
                encode_int(static_cast<uint32_t>(name_idx), 4, 0x10u, out);
            } else {
                out.push_back(0x10u);
                encode_string(kv.first, out);
            }
            encode_string(kv.second, out);
        } else if (full_idx > 0) {
            encode_int(static_cast<uint32_t>(full_idx), 7, 0x80u, out);
        } else {
            const bool unique_path = (kv.first == ":path") &&
                                     (kv.second.size() > 16 ||
                                      kv.second.find('?') != std::string::npos ||
                                      kv.second.find('#') != std::string::npos);
            const size_t entry_sz = kv.first.size() + kv.second.size() + 32u;
            const bool skip_index = (_max_table_size == 0) || unique_path ||
                                    (entry_sz > _max_table_size / 2u);
            if (skip_index) {
                // RFC 7541 §6.2.2: Literal Header Field without Indexing (0x00)
                if (name_idx > 0) {
                    encode_int(static_cast<uint32_t>(name_idx), 4, 0x00u, out);
                } else {
                    out.push_back(0x00u);
                    encode_string(kv.first, out);
                }
                encode_string(kv.second, out);
            } else {
                if (name_idx > 0) {
                    encode_int(static_cast<uint32_t>(name_idx), 6, 0x40u, out);
                } else {
                    out.push_back(0x40u);
                    encode_string(kv.first, out);
                }
                encode_string(kv.second, out);
                insert_dynamic(kv.first, kv.second);
            }
        }
    }
}

bool HpackCodec::decode(const uint8_t* data, size_t len, H2HeaderList& out) {
    static constexpr size_t kMaxHeaderList = 256u * 1024u; // with 32 bytes for each field, RFC 9113 6.5.2
    size_t pos = 0;
    size_t decoded_bytes = 0;
    auto push_field = [&](std::string&& n, std::string&& v) -> bool {
        decoded_bytes += n.size() + v.size() + 32;
        if (decoded_bytes > kMaxHeaderList) return false;
        out.emplace_back(std::move(n), std::move(v));
        return true;
    };
    while (pos < len) {
        const uint8_t b = data[pos];
        if ((b & 0x80u) != 0) {
            uint32_t idx = 0;
            if (!decode_int(data, len, pos, 7, idx)) return false;
            std::string n, v;
            if (!lookup_index(idx, n, v)) return false;
            if (!push_field(std::move(n), std::move(v))) return false;
        } else if ((b & 0x40u) != 0) {
            uint32_t idx = 0;
            if (!decode_int(data, len, pos, 6, idx)) return false;
            std::string n, v;
            if (idx > 0) {
                std::string dummy;
                if (!lookup_index(idx, n, dummy)) return false;
            } else {
                if (!decode_string(data, len, pos, n)) return false;
            }
            if (!decode_string(data, len, pos, v)) return false;
            insert_dynamic(n, v);
            if (!push_field(std::move(n), std::move(v))) return false;
        } else if ((b & 0x20u) != 0) {
            uint32_t newsz = 0;
            if (!decode_int(data, len, pos, 5, newsz)) return false;
            if (newsz > _protocol_max_table_size) return false;
            resize_dynamic(newsz);
        } else {
            uint32_t idx = 0;
            if (!decode_int(data, len, pos, 4, idx)) return false;
            std::string n, v;
            if (idx > 0) {
                std::string dummy;
                if (!lookup_index(idx, n, dummy)) return false;
            } else {
                if (!decode_string(data, len, pos, n)) return false;
            }
            if (!decode_string(data, len, pos, v)) return false;
            if (!push_field(std::move(n), std::move(v))) return false;
        }
    }
    return true;
}

H2ExchangeResult h2_perform_request(const H2HeaderList& req_headers,
                                    const uint8_t* req_body, size_t req_body_len,
                                    const H2ReadFn& read_fn, const H2WriteFn& write_fn) {
    H2ExchangeResult res;
    if (!read_fn || !write_fn) {
        res.error = "Invalid HTTP/2 transport";
        return res;
    }

    // Coalesce client preface + SETTINGS + connection WINDOW_UPDATE + stream 1 HEADERS into 1 write!
    HpackCodec enc;
    HpackCodec dec(65536u);
    std::vector<uint8_t> init_buf;
    init_buf.reserve(256);
    append_preface_and_settings(init_buf);
    std::vector<uint8_t> hblock;
    enc.encode(req_headers, hblock);
    append_headers_frames(init_buf, 1u, hblock, req_body_len == 0, 16384u);

    size_t body_sent = 0;
    int64_t conn_send_window = 65535;
    int64_t stream_send_window = 65535;
    uint32_t peer_max_frame_size = 16384u;

    // Coalesce initial DATA frames fitting within initial send window
    while (req_body && body_sent < req_body_len && conn_send_window > 0 && stream_send_window > 0) {
        const size_t avail = std::min<size_t>(
            req_body_len - body_sent,
            std::min<size_t>(peer_max_frame_size,
                             static_cast<size_t>(std::min(conn_send_window, stream_send_window))));
        const bool is_last = (body_sent + avail == req_body_len);
        append_frame(init_buf, H2FrameType::Data, is_last ? h2_flags::kEndStream : 0,
                     1u, req_body + body_sent, avail);
        body_sent += avail;
        conn_send_window -= static_cast<int64_t>(avail);
        stream_send_window -= static_cast<int64_t>(avail);
    }

    if (!write_fn(init_buf.data(), init_buf.size())) {
        res.error = "Failed to send HTTP/2 request";
        return res;
    }

    int64_t last_activity_ms = h2_monotonic_ms();
    std::vector<uint8_t> hdr_block;
    bool in_hdr_block = false;
    size_t cont_frames = 0;
    bool stream_ended = false;
    uint32_t pending_window_conn = 0;
    uint32_t pending_window_stream = 0;
    static constexpr size_t kMaxH2HdrBlockBytes = 256u * 1024u;
    static constexpr size_t kMaxH2ContFrames = 32u;
    static constexpr size_t kMaxH2BodyBytes = 256u * 1024u * 1024u;

    auto flush_pending_body = [&]() -> bool {
        if (!req_body || body_sent >= req_body_len) return true;
        std::vector<uint8_t> out_data;
        while (body_sent < req_body_len && conn_send_window > 0 && stream_send_window > 0) {
            const size_t avail = std::min<size_t>(
                req_body_len - body_sent,
                std::min<size_t>(peer_max_frame_size,
                                 static_cast<size_t>(std::min(conn_send_window, stream_send_window))));
            const bool is_last = (body_sent + avail == req_body_len);
            append_frame(out_data, H2FrameType::Data, is_last ? h2_flags::kEndStream : 0,
                         1u, req_body + body_sent, avail);
            body_sent += avail;
            conn_send_window -= static_cast<int64_t>(avail);
            stream_send_window -= static_cast<int64_t>(avail);
        }
        if (out_data.empty()) return true;
        return write_fn(out_data.data(), out_data.size());
    };

    while (!stream_ended) {
        if (h2_monotonic_ms() - last_activity_ms >= 12000) {
            if (res.status == 0) res.error = "HTTP/2 request timed out";
            break;
        }
        uint8_t fh[9];
        if (!read_exact_fn(read_fn, fh, 9)) {
            if (res.status == 0) res.error = "Unexpected EOF in HTTP/2 stream";
            break;
        }
        last_activity_ms = h2_monotonic_ms();
        const uint32_t plen = (static_cast<uint32_t>(fh[0]) << 16) |
                              (static_cast<uint32_t>(fh[1]) << 8) |
                              static_cast<uint32_t>(fh[2]);
        if (plen > (16u << 20)) {
            res.error = "HTTP/2 frame too large";
            break;
        }
        H2Frame f;
        f.type = static_cast<H2FrameType>(fh[3]);
        f.flags = fh[4];
        f.stream_id = abi::rd_be32(fh + 5) & 0x7FFFFFFFu;
        f.payload.resize(plen);
        if (plen > 0 && !read_exact_fn(read_fn, f.payload.data(), plen)) {
            res.error = "Truncated HTTP/2 frame payload";
            break;
        }

        if (in_hdr_block && (f.type != H2FrameType::Continuation || f.stream_id != 1u)) {
            res.error = "HTTP/2 protocol error: unexpected frame during CONTINUATION";
            break;
        }
        if (f.type == H2FrameType::Settings) {
            if ((f.flags & h2_flags::kAck) == 0) {
                for (size_t off = 0; off + 6 <= f.payload.size(); off += 6) {
                    uint16_t sid = abi::rd_be16(f.payload.data() + off);
                    uint32_t sval = abi::rd_be32(f.payload.data() + off + 2);
                    if (sid == 0x0001u) enc.set_max_table_size(std::min<size_t>(sval, 65536u));
                    else if (sid == 0x0004u) stream_send_window += static_cast<int64_t>(sval) - 65535;
                    else if (sid == 0x0005u && sval >= 16384u) peer_max_frame_size = std::min<uint32_t>(sval, 65536u);
                }
                H2Frame ack;
                ack.type = H2FrameType::Settings;
                ack.flags = h2_flags::kAck;
                auto af = h2_encode_frame(ack);
                write_fn(af.data(), af.size());
                if (!flush_pending_body()) { res.error = "Failed to send HTTP/2 DATA"; break; }
            }
        } else if (f.type == H2FrameType::WindowUpdate && f.payload.size() == 4) {
            uint32_t inc = abi::rd_be32(f.payload.data()) & 0x7FFFFFFFu;
            if (f.stream_id == 0) conn_send_window += inc;
            else if (f.stream_id == 1) stream_send_window += inc;
            if (!flush_pending_body()) { res.error = "Failed to send HTTP/2 DATA"; break; }
        } else if (f.type == H2FrameType::Ping) {
            if ((f.flags & h2_flags::kAck) == 0 && f.payload.size() == 8) {
                H2Frame pong = f;
                pong.flags = h2_flags::kAck;
                auto pf = h2_encode_frame(pong);
                write_fn(pf.data(), pf.size());
            }
        } else if (f.type == H2FrameType::GoAway) {
            if (res.status == 0) res.error = "HTTP/2 GOAWAY";
            break;
        } else if (f.stream_id == 1) {
            if (f.type == H2FrameType::RstStream) {
                res.error = "HTTP/2 RST_STREAM";
                break;
            } else if (f.type == H2FrameType::Headers || f.type == H2FrameType::Continuation) {
                size_t start = 0;
                size_t end = f.payload.size();
                if (f.type == H2FrameType::Headers) {
                    uint8_t pad = 0;
                    if (f.flags & h2_flags::kPadded) {
                        if (start < end) pad = f.payload[start++];
                    }
                    if (f.flags & h2_flags::kPriority) {
                        start = (start + 5 <= end) ? (start + 5) : end;
                    }
                    if (pad <= end - start) end -= pad;
                    else end = start;
                    hdr_block.clear();
                    cont_frames = 0;
                    in_hdr_block = true;
                } else {
                    if (!in_hdr_block || ++cont_frames > kMaxH2ContFrames) {
                        res.error = "HTTP/2 CONTINUATION frame limit exceeded";
                        break;
                    }
                }
                if (start < end) {
                    const size_t frag = end - start;
                    if (frag > kMaxH2HdrBlockBytes - hdr_block.size()) {
                        res.error = "HTTP/2 header block too large";
                        break;
                    }
                    hdr_block.insert(hdr_block.end(), f.payload.begin() + static_cast<ptrdiff_t>(start),
                                     f.payload.begin() + static_cast<ptrdiff_t>(end));
                }
                if (f.flags & h2_flags::kEndHeaders) {
                    in_hdr_block = false;
                    cont_frames = 0;
                    H2HeaderList decoded;
                    if (!dec.decode(hdr_block.data(), hdr_block.size(), decoded)) {
                        res.error = "HTTP/2 HPACK decode error";
                        break;
                    }
                    if (res.status >= 100 && res.status < 200) {
                        res.status = 0;
                        res.headers.clear();
                    }
                    for (auto& kv : decoded) {
                        if (kv.first == ":status") {
                            res.status = std::atoi(kv.second.c_str());
                        } else {
                            if (kv.first == "content-length") {
                                const size_t hint = parse_cl_reserve_hint(kv.second);
                                if (hint > res.body.capacity()) res.body.reserve(hint);
                            }
                            res.headers.push_back(std::move(kv));
                        }
                    }
                    hdr_block.clear();
                }
                if (f.flags & h2_flags::kEndStream) stream_ended = true;
            } else if (f.type == H2FrameType::Data) {
                size_t start = 0;
                size_t end = f.payload.size();
                if (f.flags & h2_flags::kPadded) {
                    uint8_t pad = (start < end) ? f.payload[start++] : 0;
                    if (pad <= end - start) end -= pad;
                    else end = start;
                }
                if (start < end) {
                    const size_t chunk_len = end - start;
                    if (chunk_len > kMaxH2BodyBytes - res.body.size()) {
                        res.error = "HTTP/2 response body too large";
                        break;
                    }
                    append_bytes(res.body, f.payload.data() + start, end - start);
                }
                if (plen > 0) {
                    pending_window_conn += plen;
                    pending_window_stream += plen;
                    if (pending_window_conn >= kH2WindowUpdateThresh) {
                        std::vector<uint8_t> wubuf;
                        uint8_t wu0[4];
                        abi::wr_be32(wu0, pending_window_conn);
                        append_frame(wubuf, H2FrameType::WindowUpdate, 0, 0, wu0, 4);
                        pending_window_conn = 0;
                        if (pending_window_stream >= kH2WindowUpdateThresh && (f.flags & h2_flags::kEndStream) == 0) {
                            uint8_t wu1[4];
                            abi::wr_be32(wu1, pending_window_stream);
                            append_frame(wubuf, H2FrameType::WindowUpdate, 0, 1u, wu1, 4);
                            pending_window_stream = 0;
                        }
                        write_fn(wubuf.data(), wubuf.size());
                    }
                }
                if (f.flags & h2_flags::kEndStream) stream_ended = true;
            }
        }
    }
    return res;
}

#ifndef BRWSR_KRNL

// ---------------------------------------------------------------------------
// True Multiplexed HTTP/2 Session (RFC 9113)
// ---------------------------------------------------------------------------

struct H2Session::Impl {
    static constexpr uint32_t kMaxStreamId = 0x7FFFFFFFu; // (1u << 31) - 1
    static constexpr int64_t  kIdleTtlMs   = 60000;
    static constexpr int64_t  kQuietMs     = 10000; // as Chromium: a PING goes before the next request then
    static constexpr int64_t  kPingLimitMs = 10000;

    struct RxChunk {
        std::vector<uint8_t> data;
        uint32_t flow_bytes = 0;
    };

    struct StreamState {
        std::mutex mu;
        std::condition_variable cv;

        uint32_t stream_id = 0;
        H2HeaderList req_headers;
        std::vector<uint8_t> req_body;
        size_t req_body_off = 0;
        int64_t send_window = 65535;
        uint32_t pending_recv_window = 0;
        std::atomic<uint32_t> stream_consumed_window{0};

        bool streaming = false;
        int status = 0;
        H2HeaderList headers;
        bool headers_updated = false;
        bool shown = false; // all of one read is here, see tell()
        int64_t last_activity_ms = 0;
        std::vector<uint8_t> body;
        std::deque<RxChunk> rx_chunks;

        bool ended = false;
        std::atomic<bool> ended_atomic{false};
        bool cancelled = false;
        bool retryable = false;
        bool unprocessed = false;
        std::string error;
        double sent_ms = steady_ms(), head_ms = 0, end_ms = 0;
    };

    int fd = -1;
    std::unique_ptr<TlsStream> tls;
    int wake_fds[2] = {-1, -1};
    std::atomic<bool> wake_pending{false};

    mutable std::mutex mu;
    std::mutex shutdown_mu;
    std::deque<std::shared_ptr<StreamState>> submit_queue;
    std::vector<uint32_t> cancel_ids;
    std::atomic<bool> stop{false};
    std::atomic<bool> closed{false};
    std::atomic<bool> goaway{false};
    std::atomic<size_t> active_count{0};
    std::atomic<uint32_t> peer_max_concurrent{100u};
    std::atomic<uint32_t> atomic_next_sid{1u};
    std::atomic<int64_t> last_active_ms{0};

    std::thread io_thread;

    // Owned exclusively by io_thread:
    std::unordered_map<uint32_t, std::shared_ptr<StreamState>> active_streams;
    uint32_t next_stream_id = 1u;
    bool preface_sent = false;
    int64_t last_read_ms = h2_monotonic_ms(), ping_ms = 0; // 0: no answer to a PING is missing
    uint32_t peer_max_frame_size = 16384u;
    uint32_t peer_initial_window_size = 65535u;
    int64_t conn_send_window = 65535;
    uint32_t pending_conn_recv_window = 0;
    HpackCodec enc;
    HpackCodec dec{65536u};

    std::vector<uint8_t> tx_buf;
    size_t tx_off = 0;
    std::vector<uint8_t> rx_buf;
    size_t rx_off = 0;
    std::vector<std::shared_ptr<StreamState>> told; // got something from this read, see tell()

    // CONTINUATION header block reassembly (RFC 9113 §6.10)
    static constexpr size_t kMaxContHeaderBytes = 256u * 1024u;
    static constexpr size_t kMaxContFrames = 32u;
    static constexpr size_t kMaxBufferedBodyBytes = 256u * 1024u * 1024u;
    uint32_t cont_stream_id = 0;
    size_t cont_frame_count = 0;
    bool cont_end_stream = false;
    std::vector<uint8_t> cont_hdr_block;

    ~Impl() {
        for (int i = 0; i < 2; ++i) {
            if (wake_fds[i] >= 0) {
                sockets::close(wake_fds[i]);
                wake_fds[i] = -1;
            }
        }
    }

    void wake_io() {
        if (wake_fds[1] >= 0 && !wake_pending.exchange(true, std::memory_order_seq_cst)) {
            uint8_t b = 1;
#ifdef _WIN32
            ssize_t r = sockets::send(wake_fds[1], &b, 1, 0);
#else
            ssize_t r = ::write(wake_fds[1], &b, 1);
#endif
            (void)r;
        }
    }

    void drain_wake() {
        if (wake_fds[0] < 0) return;
        uint8_t tmp[64];
#ifdef _WIN32
        while (sockets::recv(wake_fds[0], tmp, sizeof(tmp), 0) > 0) {}
#else
        while (::read(wake_fds[0], tmp, sizeof(tmp)) > 0) {}
#endif
        wake_pending.store(false, std::memory_order_seq_cst);
    }

    void queue_rst_stream(uint32_t sid, uint32_t err_code) {
        uint8_t pl[4];
        abi::wr_be32(pl, err_code);
        append_frame(tx_buf, H2FrameType::RstStream, 0, sid, pl, 4);
    }

    void pump_upload_data() {
        if (conn_send_window <= 0) return;
        for (auto& kv : active_streams) {
            auto& st = kv.second;
            if (st->req_body_off >= st->req_body.size()) continue;
            while (st->req_body_off < st->req_body.size() && conn_send_window > 0 && st->send_window > 0) {
                const size_t rem = st->req_body.size() - st->req_body_off;
                const size_t win = static_cast<size_t>(std::min(conn_send_window, st->send_window));
                const size_t take = std::min<size_t>(rem, std::min<size_t>(peer_max_frame_size, win));
                const bool is_last = (st->req_body_off + take == st->req_body.size());
                append_frame(tx_buf, H2FrameType::Data, is_last ? h2_flags::kEndStream : 0,
                             st->stream_id, st->req_body.data() + st->req_body_off, take);
                st->req_body_off += take;
                conn_send_window -= static_cast<int64_t>(take);
                st->send_window -= static_cast<int64_t>(take);
                if (is_last) {
                    std::vector<uint8_t>().swap(st->req_body);
                    st->req_body_off = 0;
                    break;
                }
            }
            if (conn_send_window <= 0) break;
        }
    }

    void start_queued_streams() {
        const uint32_t max_conc = std::max<uint32_t>(1u, peer_max_concurrent.load(std::memory_order_relaxed));
        std::vector<std::shared_ptr<StreamState>> to_start;
        {
            std::lock_guard<std::mutex> lk(mu);
            while (!submit_queue.empty()) {
                auto& front = submit_queue.front();
                bool is_canc = false;
                {
                    std::lock_guard<std::mutex> slk(front->mu);
                    is_canc = front->cancelled;
                }
                if (is_canc) {
                    submit_queue.pop_front();
                    continue;
                }
                if (goaway.load(std::memory_order_acquire) || next_stream_id > kMaxStreamId - 2u) {
                    auto st = std::move(front);
                    submit_queue.pop_front();
                    {
                        std::lock_guard<std::mutex> slk(st->mu);
                        st->error = "HTTP/2 session draining";
                        st->retryable = st->unprocessed = true;
                        st->ended = true;
                        st->ended_atomic.store(true, std::memory_order_release);
                    }
                    st->cv.notify_all();
                    continue;
                }
                if (active_streams.size() + to_start.size() >= max_conc) break;
                to_start.push_back(std::move(front));
                submit_queue.pop_front();
            }
        }

        if (to_start.empty()) return;

        // Coalesce initial preface + SETTINGS + connection WINDOW_UPDATE + first stream HEADERS into 1 write!
        if (!preface_sent) {
            append_preface_and_settings(tx_buf);
            preface_sent = true;
        }

        // A connection that was lost in silence must not hold the new requests
        if (const int64_t now = h2_monotonic_ms(); ping_ms == 0 && now - last_read_ms > kQuietMs) {
            constexpr uint8_t payload[8] = {};
            append_frame(tx_buf, H2FrameType::Ping, 0, 0, payload, sizeof(payload));
            ping_ms = now;
        }

        for (auto& st : to_start) {
            const uint32_t sid = next_stream_id;
            next_stream_id = (next_stream_id <= kMaxStreamId - 2u) ? (next_stream_id + 2u) : (kMaxStreamId + 1u);
            atomic_next_sid.store(next_stream_id, std::memory_order_relaxed);

            {
                std::lock_guard<std::mutex> slk(st->mu);
                st->stream_id = sid;
            }
            st->send_window = static_cast<int64_t>(peer_initial_window_size);

            std::vector<uint8_t> hblock;
            enc.encode(st->req_headers, hblock);
            append_headers_frames(tx_buf, sid, hblock, st->req_body.empty(), peer_max_frame_size);
            active_streams.emplace(sid, std::move(st));
        }

        active_count.store(active_streams.size(), std::memory_order_release);
        last_active_ms.store(h2_monotonic_ms(), std::memory_order_relaxed);
        pump_upload_data();
    }

    void process_cancellations() {
        std::vector<uint32_t> cids;
        {
            std::lock_guard<std::mutex> lk(mu);
            if (cancel_ids.empty()) return;
            cids.swap(cancel_ids);
        }
        for (uint32_t sid : cids) {
            auto it = active_streams.find(sid);
            if (it != active_streams.end()) {
                queue_rst_stream(sid, 0x08u); // CANCEL
                active_streams.erase(it);
            }
        }
        active_count.store(active_streams.size(), std::memory_order_release);
    }

    void pump_stream_window_updates() {
        for (auto& kv : active_streams) {
            auto& st = kv.second;
            if (!st->streaming) continue;
            if (st->stream_consumed_window.load(std::memory_order_acquire) >= kH2WindowUpdateThresh) {
                uint32_t inc = st->stream_consumed_window.exchange(0, std::memory_order_acq_rel);
                if (inc > 0) {
                    uint8_t wu[4];
                    abi::wr_be32(wu, inc);
                    append_frame(tx_buf, H2FrameType::WindowUpdate, 0, kv.first, wu, 4);
                }
            }
        }
    }

    // Wakes the requests once all that arrived is there, a small answer then comes at once
    void tell() {
        for (const auto& st : told) {
            {
                std::lock_guard<std::mutex> slk(st->mu);
                st->shown = true;
            }
            st->cv.notify_all();
        }
        told.clear();
    }

    bool process_frames() {
        while (rx_buf.size() - rx_off >= 9) {
            const uint8_t* p = rx_buf.data() + rx_off;
            const uint32_t plen = (static_cast<uint32_t>(p[0]) << 16) |
                                  (static_cast<uint32_t>(p[1]) << 8) |
                                  static_cast<uint32_t>(p[2]);
            if (plen > (16u << 20)) return false;
            if (rx_buf.size() - rx_off < 9u + plen) break;

            const H2FrameType ftype = static_cast<H2FrameType>(p[3]);
            const uint8_t fflags = p[4];
            const uint32_t sid = abi::rd_be32(p + 5) & 0x7FFFFFFFu;
            const uint8_t* pl = p + 9;
            rx_off += 9u + plen;
            last_active_ms.store(h2_monotonic_ms(), std::memory_order_relaxed);

            // RFC 9113 §6.10: while expecting CONTINUATION, no other frame type or stream ID is allowed.
            if (cont_stream_id != 0 && (ftype != H2FrameType::Continuation || sid != cont_stream_id)) {
                return false;
            }

            if (ftype == H2FrameType::Settings) {
                if ((fflags & h2_flags::kAck) == 0) {
                    for (size_t off = 0; off + 6 <= plen; off += 6) {
                        const uint16_t set_id = abi::rd_be16(pl + off);
                        const uint32_t sval = abi::rd_be32(pl + off + 2);
                        if (set_id == 0x0001u) {
                            enc.set_max_table_size(std::min<size_t>(sval, 65536u));
                        } else if (set_id == 0x0003u) {
                            peer_max_concurrent.store(std::max<uint32_t>(1u, sval), std::memory_order_relaxed);
                        } else if (set_id == 0x0004u) {
                            const int64_t delta = static_cast<int64_t>(sval) - static_cast<int64_t>(peer_initial_window_size);
                            peer_initial_window_size = sval;
                            for (auto& kv : active_streams) kv.second->send_window += delta;
                        } else if (set_id == 0x0005u && sval >= 16384u) {
                            peer_max_frame_size = std::min<uint32_t>(sval, 65536u);
                        }
                    }
                    append_frame(tx_buf, H2FrameType::Settings, h2_flags::kAck, 0, nullptr, 0);
                    pump_upload_data();
                }
            } else if (ftype == H2FrameType::Ping) {
                if ((fflags & h2_flags::kAck) == 0 && plen == 8) {
                    append_frame(tx_buf, H2FrameType::Ping, h2_flags::kAck, 0, pl, 8);
                }
            } else if (ftype == H2FrameType::WindowUpdate) {
                if (plen == 4) {
                    const uint32_t inc = abi::rd_be32(pl) & 0x7FFFFFFFu;
                    if (inc > 0) {
                        if (sid == 0) {
                            conn_send_window += inc;
                        } else {
                            auto it = active_streams.find(sid);
                            if (it != active_streams.end()) it->second->send_window += inc;
                        }
                        pump_upload_data();
                    }
                }
            } else if (ftype == H2FrameType::GoAway) {
                goaway.store(true, std::memory_order_release);
                const uint32_t last_sid = (plen >= 4) ? (abi::rd_be32(pl) & 0x7FFFFFFFu) : 0u;
                // Fail streams > last_sid (server never processed them -> retryable!)
                for (auto it = active_streams.begin(); it != active_streams.end(); ) {
                    if (it->first > last_sid) {
                        auto st = it->second;
                        it = active_streams.erase(it);
                        {
                            std::lock_guard<std::mutex> slk(st->mu);
                            st->error = "HTTP/2 GOAWAY";
                            st->retryable = st->unprocessed = (st->status == 0);
                            st->ended = true;
                            st->ended_atomic.store(true, std::memory_order_release);
                        }
                        st->cv.notify_all();
                    } else {
                        ++it;
                    }
                }
                active_count.store(active_streams.size(), std::memory_order_release);
                start_queued_streams(); // Fails queued requests as retryable
            } else if (ftype == H2FrameType::RstStream) {
                auto it = active_streams.find(sid);
                if (it != active_streams.end()) {
                    auto st = it->second;
                    active_streams.erase(it);
                    active_count.store(active_streams.size(), std::memory_order_release);
                    {
                        std::lock_guard<std::mutex> slk(st->mu);
                        st->error = "HTTP/2 RST_STREAM";
                        constexpr uint32_t kRefusedStream = 7;
                        st->retryable = st->unprocessed = plen >= 4 && abi::rd_be32(pl) == kRefusedStream && st->status == 0;
                        st->ended = true;
                        st->ended_atomic.store(true, std::memory_order_release);
                    }
                    st->cv.notify_all();
                }
            } else if (ftype == H2FrameType::Headers || ftype == H2FrameType::Continuation) {
                size_t start = 0;
                size_t end = plen;
                if (ftype == H2FrameType::Headers) {
                    uint8_t pad = 0;
                    if (fflags & h2_flags::kPadded) {
                        if (start < end) pad = pl[start++];
                    }
                    if (fflags & h2_flags::kPriority) {
                        start = (start + 5 <= end) ? (start + 5) : end;
                    }
                    if (pad <= end - start) end -= pad;
                    else end = start;
                    cont_stream_id = sid;
                    cont_frame_count = 0;
                    cont_end_stream = (fflags & h2_flags::kEndStream) != 0;
                    cont_hdr_block.clear();
                } else {
                    if (cont_stream_id == 0 || sid != cont_stream_id) return false;
                    if (++cont_frame_count > kMaxContFrames) return false;
                }
                if (start < end) {
                    const size_t frag = end - start;
                    if (frag > kMaxContHeaderBytes - cont_hdr_block.size()) return false;
                    cont_hdr_block.insert(cont_hdr_block.end(), pl + start, pl + end);
                }
                if (fflags & h2_flags::kEndHeaders) {
                    // Always decode HPACK to keep dynamic table synchronized even for cancelled streams.
                    H2HeaderList decoded;
                    if (!dec.decode(cont_hdr_block.data(), cont_hdr_block.size(), decoded)) {
                        return false;
                    }
                    cont_hdr_block.clear();
                    cont_frame_count = 0;
                    auto it = active_streams.find(cont_stream_id);
                    if (it != active_streams.end()) {
                        auto st = it->second;
                        if (cont_end_stream) {
                            active_streams.erase(it);
                            active_count.store(active_streams.size(), std::memory_order_release);
                        }
                        {
                            std::lock_guard<std::mutex> slk(st->mu);
                            if (st->status >= 100 && st->status < 200) {
                                st->status = 0;
                                st->headers.clear();
                            }
                            for (auto& kv : decoded) {
                                if (kv.first == ":status") {
                                    st->status = std::atoi(kv.second.c_str());
                                } else {
                                    if (!st->streaming && kv.first == "content-length") {
                                        const size_t hint = parse_cl_reserve_hint(kv.second);
                                        if (hint > st->body.capacity()) st->body.reserve(hint);
                                    }
                                    st->headers.push_back(std::move(kv));
                                }
                            }
                            st->headers_updated = true;
                            st->last_activity_ms = h2_monotonic_ms();
                            st->end_ms = steady_ms();
                            if (st->head_ms == 0) st->head_ms = st->end_ms;
                            if (cont_end_stream) {
                                st->ended = true;
                                st->ended_atomic.store(true, std::memory_order_release);
                            }
                        }
                        if (told.empty() || told.back() != st) told.push_back(st);
                    }
                    cont_stream_id = 0;
                    cont_end_stream = false;
                }
            } else if (ftype == H2FrameType::Data) {
                size_t start = 0;
                size_t end = plen;
                if (fflags & h2_flags::kPadded) {
                    uint8_t pad = (start < end) ? pl[start++] : 0;
                    if (pad <= end - start) end -= pad;
                    else end = start;
                }
                // RFC 9113 §6.9: connection flow control always counts full DATA payload (even for cancelled streams)
                if (plen > 0) {
                    pending_conn_recv_window += plen;
                    if (pending_conn_recv_window >= kH2WindowUpdateThresh) {
                        uint8_t wu0[4];
                        abi::wr_be32(wu0, pending_conn_recv_window);
                        append_frame(tx_buf, H2FrameType::WindowUpdate, 0, 0, wu0, 4);
                        pending_conn_recv_window = 0;
                    }
                }
                auto it = active_streams.find(sid);
                if (it != active_streams.end()) {
                    auto st = it->second;
                    const bool end_stream = (fflags & h2_flags::kEndStream) != 0;
                    // For buffered streams, credit stream WINDOW_UPDATE immediately at threshold.
                    // For streaming streams, defer stream WINDOW_UPDATE until the caller thread
                    // drains rx_chunks (backpressure caps in-flight RAM at kH2StreamInitialWindow).
                    if (!st->streaming && plen > 0 && !end_stream) {
                        st->pending_recv_window += plen;
                        if (st->pending_recv_window >= kH2WindowUpdateThresh) {
                            uint8_t wu1[4];
                            abi::wr_be32(wu1, st->pending_recv_window);
                            append_frame(tx_buf, H2FrameType::WindowUpdate, 0, sid, wu1, 4);
                            st->pending_recv_window = 0;
                        }
                    }
                    if (end_stream) {
                        active_streams.erase(it);
                        active_count.store(active_streams.size(), std::memory_order_release);
                    }
                    bool body_overflow = false;
                    {
                        std::lock_guard<std::mutex> slk(st->mu);
                        if (st->streaming) {
                            if (start < end || plen > 0) {
                                RxChunk ch;
                                if (start < end) ch.data.assign(pl + start, pl + end);
                                ch.flow_bytes = plen;
                                st->rx_chunks.push_back(std::move(ch));
                            }
                        } else if (start < end) {
                            const size_t chunk_len = end - start;
                            if (chunk_len > kMaxBufferedBodyBytes - st->body.size()) {
                                body_overflow = true;
                                st->body.clear();
                                st->error = "HTTP/2 response body too large";
                                st->ended = true;
                                st->ended_atomic.store(true, std::memory_order_release);
                            } else {
                                append_bytes(st->body, pl + start, end - start);
                            }
                        }
                        st->last_activity_ms = h2_monotonic_ms();
                        st->end_ms = steady_ms();
                        if (end_stream && !body_overflow) {
                            st->ended = true;
                            st->ended_atomic.store(true, std::memory_order_release);
                        }
                    }
                    if (body_overflow && !end_stream) {
                        queue_rst_stream(sid, 0x08u); // CANCEL
                        active_streams.erase(sid);
                        active_count.store(active_streams.size(), std::memory_order_release);
                    }
                    if (told.empty() || told.back() != st) told.push_back(st);
                }
            }
        }
        if (rx_off > 0) {
            if (rx_off == rx_buf.size()) {
                rx_buf.clear();
                rx_off = 0;
            } else if (rx_off >= 65536u) {
                rx_buf.erase(rx_buf.begin(), rx_buf.begin() + static_cast<ptrdiff_t>(rx_off));
                rx_off = 0;
            }
        }
        return true;
    }

    void fail_all_streams(const char* err_msg) {
        closed.store(true, std::memory_order_release);
        std::deque<std::shared_ptr<StreamState>> queued;
        {
            std::lock_guard<std::mutex> lk(mu);
            queued.swap(submit_queue);
        }
        for (auto& st : queued) {
            {
                std::lock_guard<std::mutex> slk(st->mu);
                if (!st->ended) {
                    st->error = err_msg;
                    st->retryable = st->unprocessed = true;
                    st->ended = true;
                    st->ended_atomic.store(true, std::memory_order_release);
                }
            }
            st->cv.notify_all();
        }
        for (auto& kv : active_streams) {
            auto& st = kv.second;
            {
                std::lock_guard<std::mutex> slk(st->mu);
                if (!st->ended) {
                    st->error = err_msg;
                    st->retryable = (st->status == 0 && st->body.empty() && st->rx_chunks.empty());
                    st->ended = true;
                    st->ended_atomic.store(true, std::memory_order_release);
                }
            }
            st->cv.notify_all();
        }
        active_streams.clear();
        active_count.store(0, std::memory_order_release);
    }

    void io_loop() {
        last_active_ms.store(h2_monotonic_ms(), std::memory_order_relaxed);
        const char* close_reason = "HTTP/2 session closed";

        while (!stop.load(std::memory_order_acquire)) {
            process_cancellations();
            start_queued_streams();
            if (!preface_sent) { // comes before any answer to the server, also without a request
                append_preface_and_settings(tx_buf);
                preface_sent = true;
            }
            pump_stream_window_updates();
            pump_upload_data();

            // 1. Flush outgoing tx_buf
            bool tx_want_write = false;
            bool tx_want_read = false;
            bool fatal = false;
            while (tx_off < tx_buf.size()) {
                size_t written = 0;
                TlsIoResult wr = tls->try_write_nonblock(tx_buf.data() + tx_off, tx_buf.size() - tx_off, written);
                if (wr == TlsIoResult::Ok) {
                    tx_off += written;
                    last_active_ms.store(h2_monotonic_ms(), std::memory_order_relaxed);
                } else if (wr == TlsIoResult::WantWrite) {
                    tx_want_write = true;
                    break;
                } else if (wr == TlsIoResult::WantRead) {
                    tx_want_read = true;
                    break;
                } else {
                    close_reason = "HTTP/2 write failed";
                    fatal = true;
                    break;
                }
            }
            if (tx_off == tx_buf.size()) {
                tx_buf.clear();
                tx_off = 0;
            } else if (tx_off >= 65536u) {
                tx_buf.erase(tx_buf.begin(), tx_buf.begin() + static_cast<ptrdiff_t>(tx_off));
                tx_off = 0;
            }
            if (fatal) break;

            // 2. Drain incoming TLS bytes & process frames
            bool rx_want_write = false;
            uint8_t tmp[16384];
            size_t total_read_this_iter = 0;
            while (total_read_this_iter < 262144u) {
                size_t got = 0;
                TlsIoResult rr = tls->try_read_nonblock(tmp, sizeof(tmp), got);
                if (rr == TlsIoResult::Ok && got > 0) {
                    rx_buf.insert(rx_buf.end(), tmp, tmp + got);
                    total_read_this_iter += got;
                    last_read_ms = h2_monotonic_ms();
                    ping_ms = 0;
                    if (!process_frames()) {
                        close_reason = "HTTP/2 protocol error";
                        fatal = true;
                        break;
                    }
                } else if (rr == TlsIoResult::WantRead) {
                    break;
                } else if (rr == TlsIoResult::WantWrite) {
                    rx_want_write = true;
                    break;
                } else if (rr == TlsIoResult::Eof) {
                    close_reason = "Unexpected EOF in HTTP/2 stream";
                    fatal = true;
                    break;
                } else {
                    close_reason = "HTTP/2 read error";
                    fatal = true;
                    break;
                }
            }
            tell();
            if (fatal) break;

            // If frame processing queued new tx frames (SETTINGS ACK / PING ACK / WINDOW_UPDATE), flush immediately!
            if (tx_off < tx_buf.size() && !tx_want_write && !tx_want_read) continue;
            // If OpenSSL still has buffered decrypted plaintext, keep reading!
            if (tls->pending() > 0) continue;

            // Exit cleanly once GOAWAY is drained or idle TTL elapsed with no active/queued streams
            bool any_queued = false;
            {
                std::lock_guard<std::mutex> lk(mu);
                any_queued = !submit_queue.empty() || !cancel_ids.empty();
            }
            if (any_queued) continue;

            // 3. Poll the connection and the wake channel.
            int poll_ms = 5000;
            if (active_streams.empty()) {
                if (goaway.load(std::memory_order_acquire)) break;
                const int64_t rem = kIdleTtlMs - (h2_monotonic_ms() - last_active_ms.load(std::memory_order_relaxed));
                if (rem <= 0) break;
                poll_ms = static_cast<int>(std::min<int64_t>(rem, kIdleTtlMs));
            }

            if (ping_ms != 0) {
                const int64_t rem = ping_ms + kPingLimitMs - h2_monotonic_ms();
                if (rem <= 0) {
                    close_reason = "HTTP/2 PING without answer";
                    break;
                }
                poll_ms = static_cast<int>(std::min<int64_t>(poll_ms, rem));
            }

            short fd_ev = POLLIN;
            if (tx_want_write || rx_want_write || tx_off < tx_buf.size()) fd_ev |= POLLOUT;
            struct pollfd pfds[2] = {
                sockets::poll_fd(fd, fd_ev),
                sockets::poll_fd(wake_fds[0], POLLIN),
            };
            int pr = sockets::poll(pfds, 2, poll_ms);
            if (pr > 0) {
                if (pfds[1].revents & POLLIN) drain_wake();
                if (pfds[0].revents & (POLLERR | POLLNVAL)) {
                    close_reason = "HTTP/2 socket error";
                    break;
                }
            } else if (pr < 0 && errno != EINTR) {
                close_reason = "HTTP/2 poll error";
                break;
            }
        }

        fail_all_streams(close_reason);
        if (tls) { tls->close(); tls.reset(); }
        if (fd >= 0) { sockets::close(fd); fd = -1; }
    }
};

#ifdef _WIN32
namespace {

// WSAPoll accepts sockets only. Use a loopback connection for wake bytes.
bool open_wake_channel(int (&fds)[2]) {
    int listener = sockets::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener < 0) return false;
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(local);
    if (::bind(listener, reinterpret_cast<sockaddr*>(&local), len) != 0 ||
        ::listen(listener, 1) != 0 ||
        ::getsockname(listener, reinterpret_cast<sockaddr*>(&local), &len) != 0) {
        sockets::close(listener);
        return false;
    }
    int writer = sockets::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (writer < 0 || ::connect(writer, reinterpret_cast<sockaddr*>(&local), len) != 0) {
        if (writer >= 0) sockets::close(writer);
        sockets::close(listener);
        return false;
    }
    int reader_fd = sockets::accept(listener);
    sockets::close(listener);
    if (reader_fd < 0) {
        sockets::close(writer);
        return false;
    }
    if (!sockets::set_flags(reader_fd, sockets::kNonblocking) ||
        !sockets::set_flags(writer, sockets::kNonblocking)) {
        sockets::close(reader_fd);
        sockets::close(writer);
        return false;
    }
    fds[0] = reader_fd;
    fds[1] = writer;
    return true;
}

} // namespace
#endif

H2Session::H2Session(std::unique_ptr<Impl> impl) : _impl(std::move(impl)) {}

std::shared_ptr<H2Session> H2Session::create(int sock_fd, std::unique_ptr<TlsStream> tls) {
    if (sock_fd < 0 || !tls) return nullptr;
    auto impl = std::make_unique<Impl>();
#ifdef _WIN32
    if (!open_wake_channel(impl->wake_fds)) return nullptr;
#else
    if (::pipe(impl->wake_fds) != 0) return nullptr;
    for (int fd : impl->wake_fds) {
        int flags = sockets::get_flags(fd);
        if (flags >= 0) sockets::set_flags(fd, flags | sockets::kNonblocking);
    }
#endif
    int flags = sockets::get_flags(sock_fd);
    if (flags >= 0 && (flags & sockets::kNonblocking) == 0 &&
        !sockets::set_flags(sock_fd, flags | sockets::kNonblocking)) {
        return nullptr;
    }

    impl->fd = sock_fd;
    impl->tls = std::move(tls);
    impl->last_active_ms.store(h2_monotonic_ms(), std::memory_order_relaxed);
    Impl* raw = impl.get();
    impl->io_thread = std::thread([raw]() { raw->io_loop(); });
    return std::shared_ptr<H2Session>(new H2Session(std::move(impl)));
}

H2Session::~H2Session() {
    shutdown();
}

void H2Session::shutdown() {
    if (!_impl) return;
    std::lock_guard<std::mutex> slk(_impl->shutdown_mu);
    _impl->stop.store(true, std::memory_order_release);
    _impl->wake_io();
    if (_impl->io_thread.joinable()) {
        _impl->io_thread.join();
    }
}

bool H2Session::is_usable() const {
    if (!_impl) return false;
    return !_impl->closed.load(std::memory_order_acquire) &&
           !_impl->goaway.load(std::memory_order_acquire) &&
           !_impl->stop.load(std::memory_order_acquire) &&
           _impl->atomic_next_sid.load(std::memory_order_relaxed) <= Impl::kMaxStreamId - 2u;
}

bool H2Session::has_capacity() const {
    if (!is_usable()) return false;
    return _impl->active_count.load(std::memory_order_acquire) <
           _impl->peer_max_concurrent.load(std::memory_order_relaxed);
}

bool H2Session::has_pending_work() const {
    if (!_impl) return false;
    if (_impl->active_count.load(std::memory_order_acquire) > 0) return true;
    std::lock_guard<std::mutex> lk(_impl->mu);
    return !_impl->submit_queue.empty();
}

size_t H2Session::active_streams() const {
    return _impl ? _impl->active_count.load(std::memory_order_acquire) : 0;
}

int64_t H2Session::last_active_ms() const {
    return _impl ? _impl->last_active_ms.load(std::memory_order_relaxed) : 0;
}

struct H2StreamHandle::State {
    std::shared_ptr<H2Session> session;
    std::shared_ptr<H2Session::Impl::StreamState> stream;
    bool waited = false;
};

H2StreamHandle::H2StreamHandle(std::unique_ptr<State> state) : _state(std::move(state)) {}

H2StreamHandle::~H2StreamHandle() {
    if (_state && _state->stream && !_state->waited &&
        !_state->stream->ended_atomic.load(std::memory_order_acquire)) {
        cancel();
    }
}

bool H2StreamHandle::ready() const {
    if (!_state || !_state->stream) return true;
    return _state->stream->ended_atomic.load(std::memory_order_acquire);
}

void H2StreamHandle::cancel() {
    if (!_state || !_state->stream || !_state->session || !_state->session->_impl) return;
    auto& st = _state->stream;
    auto* impl = _state->session->_impl.get();
    uint32_t sid = 0;
    {
        std::lock_guard<std::mutex> slk(st->mu);
        if (st->ended || st->cancelled) return;
        st->cancelled = true;
        sid = st->stream_id;
    }
    if (sid != 0) {
        std::lock_guard<std::mutex> lk(impl->mu);
        impl->cancel_ids.push_back(sid);
    }
    impl->wake_io();
}

H2ExchangeResult H2StreamHandle::wait(const CancelToken& cancel,
                                      int idle_timeout_ms,
                                      int64_t total_deadline_ms) {
    H2ExchangeResult res;
    if (!_state || !_state->stream) {
        res.error = "HTTP/2 invalid stream handle";
        res.retryable = res.unprocessed = true;
        return res;
    }
    _state->waited = true;
    auto& st = _state->stream;
    int64_t last_activity = h2_monotonic_ms();

    for (;;) {
        bool done = false;
        {
            std::unique_lock<std::mutex> slk(st->mu);
            const int64_t now = h2_monotonic_ms();
            int64_t wait_ms = (cancel.gen != nullptr) ? 50 : 250;
            if (total_deadline_ms > 0) {
                int64_t rem = total_deadline_ms - now;
                if (rem <= 0) wait_ms = 0;
                else if (rem < wait_ms) wait_ms = rem;
            }
            if (idle_timeout_ms > 0) {
                int64_t rem = idle_timeout_ms - (now - last_activity);
                if (rem <= 0) wait_ms = 0;
                else if (rem < wait_ms) wait_ms = rem;
            }
            if (!st->ended && wait_ms > 0) {
                st->cv.wait_for(slk, std::chrono::milliseconds(wait_ms), [&]() {
                    return st->ended || st->headers_updated;
                });
            }
            if (st->headers_updated) {
                st->headers_updated = false;
                last_activity = h2_monotonic_ms();
            }
            if (st->last_activity_ms > last_activity) {
                last_activity = st->last_activity_ms;
            }
            done = st->ended;
        }
        if (done) break;
        if (cancel.is_cancelled()) {
            res.error = "HTTP/2 request cancelled";
            res.aborted = true;
            this->cancel();
            break;
        }
        const int64_t now = h2_monotonic_ms();
        if ((total_deadline_ms > 0 && now >= total_deadline_ms) ||
            (idle_timeout_ms > 0 && now - last_activity >= idle_timeout_ms)) {
            res.error = "HTTP/2 request timed out";
            this->cancel();
            break;
        }
    }

    {
        std::lock_guard<std::mutex> slk(st->mu);
        res.status = st->status;
        res.headers = std::move(st->headers);
        res.body = std::move(st->body);
        if (res.error.empty()) res.error = std::move(st->error);
        res.retryable = st->retryable;
        res.unprocessed = st->unprocessed;
        res.sent_ms = st->sent_ms, res.head_ms = st->head_ms, res.end_ms = st->end_ms;
    }
    return res;
}

uint32_t H2Session::max_concurrent_streams() const {
    return _impl ? _impl->peer_max_concurrent.load(std::memory_order_relaxed) : 0u;
}

std::shared_ptr<H2StreamHandle> H2Session::submit(const H2HeaderList& req_headers,
                                                  const uint8_t* req_body,
                                                  size_t req_body_len,
                                                  const CancelToken& cancel) {
    if (!_impl || !is_usable() || cancel.is_cancelled()) return nullptr;
    auto st = std::make_shared<Impl::StreamState>();
    st->req_headers = req_headers;
    if (req_body && req_body_len > 0) {
        st->req_body.assign(req_body, req_body + req_body_len);
    }
    st->streaming = false;

    {
        std::lock_guard<std::mutex> lk(_impl->mu);
        if (_impl->closed.load(std::memory_order_acquire) ||
            _impl->goaway.load(std::memory_order_acquire) ||
            _impl->stop.load(std::memory_order_acquire)) {
            return nullptr;
        }
        _impl->submit_queue.push_back(st);
    }
    _impl->wake_io();

    auto hstate = std::make_unique<H2StreamHandle::State>();
    hstate->session = shared_from_this();
    hstate->stream = std::move(st);
    return std::shared_ptr<H2StreamHandle>(new H2StreamHandle(std::move(hstate)));
}

H2ExchangeResult H2Session::request(const H2HeaderList& req_headers,
                                    const uint8_t* req_body, size_t req_body_len,
                                    const CancelToken& cancel,
                                    int idle_timeout_ms,
                                    int64_t total_deadline_ms,
                                    const H2StreamHeadersCb& on_headers,
                                    const H2StreamDataCb& on_data,
                                    const std::function<void()>& on_idle) {
    H2ExchangeResult res;
    if (!_impl || !is_usable()) {
        res.error = "HTTP/2 session closed";
        res.retryable = res.unprocessed = true;
        return res;
    }
    if (cancel.is_cancelled()) {
        res.error = "HTTP/2 request cancelled";
        res.aborted = true;
        return res;
    }

    auto st = std::make_shared<Impl::StreamState>();
    st->req_headers = req_headers;
    if (req_body && req_body_len > 0) {
        st->req_body.assign(req_body, req_body + req_body_len);
    }
    const bool streaming = static_cast<bool>(on_headers) || static_cast<bool>(on_data);
    st->streaming = streaming;

    {
        std::lock_guard<std::mutex> lk(_impl->mu);
        if (_impl->closed.load(std::memory_order_acquire) ||
            _impl->goaway.load(std::memory_order_acquire) ||
            _impl->stop.load(std::memory_order_acquire)) {
            res.error = "HTTP/2 session closed";
            res.retryable = res.unprocessed = true;
            return res;
        }
        _impl->submit_queue.push_back(st);
    }
    _impl->wake_io();

    auto cancel_stream = [&]() {
        uint32_t sid = 0;
        {
            std::lock_guard<std::mutex> slk(st->mu);
            st->cancelled = true;
            sid = st->stream_id;
        }
        if (sid != 0) {
            std::lock_guard<std::mutex> lk(_impl->mu);
            _impl->cancel_ids.push_back(sid);
        }
        _impl->wake_io();
    };

    int64_t last_activity = h2_monotonic_ms();
    bool headers_delivered = false;
    bool callback_aborted = false;

    for (;;) {
        int cb_status = 0;
        H2HeaderList cb_headers;
        bool fire_headers = false;
        std::deque<Impl::RxChunk> chunks;
        bool done = false;

        {
            std::unique_lock<std::mutex> slk(st->mu);
            st->cv.wait_for(slk, std::chrono::milliseconds(50), [&]() {
                return st->ended || st->shown;
            });
            const bool shown = st->ended || std::exchange(st->shown, false);
            if (shown && st->headers_updated) {
                st->headers_updated = false;
                last_activity = h2_monotonic_ms();
                if (streaming && on_headers && !headers_delivered && st->status >= 200) {
                    cb_status = st->status;
                    cb_headers = st->headers;
                    fire_headers = true;
                    headers_delivered = true;
                }
            }
            if (shown && !st->rx_chunks.empty()) {
                chunks.swap(st->rx_chunks);
                last_activity = h2_monotonic_ms();
            }
            done = st->ended;
        }

        if (fire_headers) {
            if (!on_headers(cb_status, cb_headers)) {
                callback_aborted = true;
                res.aborted = true;
                cancel_stream();
                break;
            }
        }
        if (!chunks.empty()) {
            uint32_t drained_flow = 0;
            for (const auto& ch : chunks) {
                if (!ch.data.empty() && on_data && !on_data(ch.data.data(), ch.data.size())) {
                    callback_aborted = true;
                    res.aborted = true;
                    cancel_stream();
                    break;
                }
                drained_flow += ch.flow_bytes;
            }
            if (callback_aborted) break;
            last_activity = h2_monotonic_ms(); // the callback may have waited
            if (!done && drained_flow > 0) {
                const uint32_t acc = st->stream_consumed_window.fetch_add(drained_flow, std::memory_order_acq_rel) + drained_flow;
                if (acc >= kH2WindowUpdateThresh) {
                    _impl->wake_io();
                }
            }
        }

        if (done) break;
        if (on_idle && headers_delivered) {
            std::unique_lock<std::mutex> slk(st->mu);
            const bool more = st->ended || !st->rx_chunks.empty();
            slk.unlock();
            if (!more) on_idle();
        }

        if (cancel.is_cancelled()) {
            res.error = "HTTP/2 request cancelled";
            res.aborted = true;
            cancel_stream();
            break;
        }

        const int64_t now = h2_monotonic_ms();
        if ((total_deadline_ms > 0 && now >= total_deadline_ms) ||
            (idle_timeout_ms > 0 && now - last_activity >= idle_timeout_ms)) {
            res.error = "HTTP/2 request timed out";
            cancel_stream();
            break;
        }
    }

    {
        std::lock_guard<std::mutex> slk(st->mu);
        res.status = st->status;
        res.headers = std::move(st->headers);
        if (!streaming) res.body = std::move(st->body);
        if (res.error.empty()) res.error = std::move(st->error);
        res.retryable = st->retryable;
        res.unprocessed = st->unprocessed;
        res.sent_ms = st->sent_ms, res.head_ms = st->head_ms, res.end_ms = st->end_ms;
    }
    return res;
}

#endif // !BRWSR_KRNL

} // namespace brwsr
