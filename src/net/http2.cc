// RFC 9113 HTTP/2 framing + RFC 7541 HPACK header compression (zero external dependencies)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "net/http2.h"

#include "abi/endian.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <time.h>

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
        val += static_cast<uint32_t>(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0) {
            out = val;
            return true;
        }
        shift += 7;
    }
    return false;
}

void encode_string(std::string_view s, std::vector<uint8_t>& out) {
    encode_int(static_cast<uint32_t>(s.size()), 7, 0x00u, out);
    out.insert(out.end(), s.begin(), s.end());
}

bool decode_string(const uint8_t* data, size_t len, size_t& pos, std::string& out) {
    if (pos >= len) return false;
    const bool huff = (data[pos] & 0x80u) != 0;
    uint32_t slen = 0;
    if (!decode_int(data, len, pos, 7, slen)) return false;
    if (pos + slen > len) return false;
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
    // RFC 7541 §5.2: trailing padding must be <= 7 bits and all 1s
    return pending_bits <= 7 && all_ones;
}

void HpackCodec::set_max_table_size(size_t sz) {
    if (sz != _max_table_size) _pending_size_update = true;
    _max_table_size = sz;
    while (_dyn_size > _max_table_size && !_dyn.empty()) {
        _dyn_size -= _dyn.back().size();
        _dyn.pop_back();
    }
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
        // RFC 7541 §6.3: Dynamic Table Size Update
        encode_int(static_cast<uint32_t>(_max_table_size), 5, 0x20u, out);
        _pending_size_update = false;
    }
    for (const auto& kv : headers) {
        size_t full_idx = 0;
        size_t name_idx = 0;
        for (size_t i = 0; i < 61; ++i) {
            if (kv.first == kStaticTable[i].name) {
                if (name_idx == 0) name_idx = i + 1;
                if (kv.second == kStaticTable[i].value) {
                    full_idx = i + 1;
                    break;
                }
            }
        }
        if (full_idx == 0) {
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

        if (full_idx > 0) {
            // Indexed Header Field Representation (RFC 7541 §6.1)
            encode_int(static_cast<uint32_t>(full_idx), 7, 0x80u, out);
        } else if (_max_table_size == 0) {
            // Literal Header Field without Indexing (RFC 7541 §6.2.2)
            if (name_idx > 0) {
                encode_int(static_cast<uint32_t>(name_idx), 4, 0x00u, out);
            } else {
                out.push_back(0x00u);
                encode_string(kv.first, out);
            }
            encode_string(kv.second, out);
        } else {
            // Literal Header Field with Incremental Indexing (RFC 7541 §6.2.1)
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

bool HpackCodec::decode(const uint8_t* data, size_t len, H2HeaderList& out) {
    size_t pos = 0;
    while (pos < len) {
        const uint8_t b = data[pos];
        if ((b & 0x80u) != 0) {
            // Indexed Header Field
            uint32_t idx = 0;
            if (!decode_int(data, len, pos, 7, idx)) return false;
            std::string n, v;
            if (!lookup_index(idx, n, v)) return false;
            out.emplace_back(std::move(n), std::move(v));
        } else if ((b & 0x40u) != 0) {
            // Literal with Incremental Indexing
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
            out.emplace_back(std::move(n), std::move(v));
        } else if ((b & 0x20u) != 0) {
            // Dynamic Table Size Update
            uint32_t newsz = 0;
            if (!decode_int(data, len, pos, 5, newsz)) return false;
            set_max_table_size(newsz);
        } else {
            // Literal without Indexing (0x00) or Never Indexed (0x10)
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
            out.emplace_back(std::move(n), std::move(v));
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

    // 1. Send client connection preface + initial SETTINGS frame (disable server push)
    if (!write_fn(reinterpret_cast<const uint8_t*>(kHttp2ClientPreface.data()), kHttp2ClientPreface.size())) {
        res.error = "Failed to send HTTP/2 preface";
        return res;
    }
    H2Frame cli_settings;
    cli_settings.type = H2FrameType::Settings;
    cli_settings.payload.resize(12);
    // SETTINGS_ENABLE_PUSH (0x2) = 0, SETTINGS_INITIAL_WINDOW_SIZE (0x4) = 1 MiB
    abi::wr_be16(cli_settings.payload.data() + 0, 0x0002u);
    abi::wr_be32(cli_settings.payload.data() + 2, 0u);
    abi::wr_be16(cli_settings.payload.data() + 6, 0x0004u);
    abi::wr_be32(cli_settings.payload.data() + 8, 1048576u);
    auto sf = h2_encode_frame(cli_settings);
    if (!write_fn(sf.data(), sf.size())) {
        res.error = "Failed to send HTTP/2 SETTINGS";
        return res;
    }
    // Expand connection-level receive window to match stream initial window (1 MiB)
    {
        H2Frame cwu;
        cwu.type = H2FrameType::WindowUpdate;
        cwu.stream_id = 0;
        cwu.payload.resize(4);
        abi::wr_be32(cwu.payload.data(), 1048576u - 65535u);
        auto cwuf = h2_encode_frame(cwu);
        if (!write_fn(cwuf.data(), cwuf.size())) {
            res.error = "Failed to send HTTP/2 WINDOW_UPDATE";
            return res;
        }
    }

    // 2. Encode and send HEADERS on stream 1 (+ optional DATA)
    HpackCodec enc, dec;
    H2Frame hdr_frame;
    hdr_frame.type = H2FrameType::Headers;
    hdr_frame.stream_id = 1;
    hdr_frame.flags = h2_flags::kEndHeaders | (req_body_len == 0 ? h2_flags::kEndStream : 0);
    enc.encode(req_headers, hdr_frame.payload);
    auto hf = h2_encode_frame(hdr_frame);
    if (!write_fn(hf.data(), hf.size())) {
        res.error = "Failed to send HTTP/2 HEADERS";
        return res;
    }
    if (req_body && req_body_len > 0) {
        size_t off = 0;
        while (off < req_body_len) {
            size_t chunk = std::min<size_t>(req_body_len - off, 16384u);
            H2Frame df;
            df.type = H2FrameType::Data;
            df.stream_id = 1;
            df.flags = (off + chunk == req_body_len) ? h2_flags::kEndStream : 0;
            df.payload.assign(req_body + off, req_body + off + chunk);
            auto enc_df = h2_encode_frame(df);
            if (!write_fn(enc_df.data(), enc_df.size())) {
                res.error = "Failed to send HTTP/2 DATA";
                return res;
            }
            off += chunk;
        }
    }

    // 3. Receive frames until stream 1 END_STREAM (or RST_STREAM / GOAWAY / deadline / size cap)
    constexpr size_t kMaxH2BodyBytes = 24u << 20;
    auto monotonic_ms = []() -> int64_t {
        struct timespec ts{};
        ::clock_gettime(CLOCK_MONOTONIC, &ts);
        return static_cast<int64_t>(ts.tv_sec) * 1000 + static_cast<int64_t>(ts.tv_nsec / 1000000);
    };
    const int64_t h2_deadline_ms = monotonic_ms() + 12000;
    std::vector<uint8_t> hdr_block;
    bool stream_ended = false;
    uint32_t pending_window_conn = 0;
    uint32_t pending_window_stream = 0;

    while (!stream_ended) {
        if (monotonic_ms() >= h2_deadline_ms) {
            if (res.status == 0) res.error = "HTTP/2 request timed out";
            break;
        }
        uint8_t fh[9];
        if (!read_exact_fn(read_fn, fh, 9)) {
            if (res.status == 0) res.error = "Unexpected EOF in HTTP/2 stream";
            break;
        }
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

        if (f.type == H2FrameType::Settings) {
            if ((f.flags & h2_flags::kAck) == 0) {
                // Respect peer SETTINGS_HEADER_TABLE_SIZE (0x0001) if advertised
                for (size_t off = 0; off + 6 <= f.payload.size(); off += 6) {
                    uint16_t sid = abi::rd_be16(f.payload.data() + off);
                    uint32_t sval = abi::rd_be32(f.payload.data() + off + 2);
                    if (sid == 0x0001u) enc.set_max_table_size(std::min<size_t>(sval, 65536u));
                }
                H2Frame ack;
                ack.type = H2FrameType::Settings;
                ack.flags = h2_flags::kAck;
                auto af = h2_encode_frame(ack);
                write_fn(af.data(), af.size());
            }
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
                }
                if (start < end) hdr_block.insert(hdr_block.end(), f.payload.begin() + static_cast<ptrdiff_t>(start),
                                                  f.payload.begin() + static_cast<ptrdiff_t>(end));
                if (f.flags & h2_flags::kEndHeaders) {
                    H2HeaderList decoded;
                    if (dec.decode(hdr_block.data(), hdr_block.size(), decoded)) {
                        // RFC 9113 §8.1: discard interim 1xx headers when final response HEADERS arrive
                        if (res.status >= 100 && res.status < 200) {
                            res.status = 0;
                            res.headers.clear();
                        }
                        for (auto& kv : decoded) {
                            if (kv.first == ":status") {
                                res.status = std::atoi(kv.second.c_str());
                            } else {
                                res.headers.push_back(std::move(kv));
                            }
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
                    size_t n = end - start;
                    if (res.body.size() + n > kMaxH2BodyBytes) {
                        size_t take = kMaxH2BodyBytes - res.body.size();
                        if (take > 0)
                            res.body.insert(res.body.end(), f.payload.begin() + static_cast<ptrdiff_t>(start),
                                            f.payload.begin() + static_cast<ptrdiff_t>(start + take));
                        break;
                    }
                    res.body.insert(res.body.end(), f.payload.begin() + static_cast<ptrdiff_t>(start),
                                    f.payload.begin() + static_cast<ptrdiff_t>(end));
                    pending_window_conn += static_cast<uint32_t>(n);
                    pending_window_stream += static_cast<uint32_t>(n);
                    if (pending_window_conn >= 32768u) {
                        H2Frame wu;
                        wu.type = H2FrameType::WindowUpdate;
                        wu.payload.resize(4);
                        abi::wr_be32(wu.payload.data(), pending_window_conn);
                        auto w0 = h2_encode_frame(wu);
                        write_fn(w0.data(), w0.size());
                        wu.stream_id = 1;
                        abi::wr_be32(wu.payload.data(), pending_window_stream);
                        auto w1 = h2_encode_frame(wu);
                        write_fn(w1.data(), w1.size());
                        pending_window_conn = 0;
                        pending_window_stream = 0;
                    }
                }
                if (f.flags & h2_flags::kEndStream) stream_ended = true;
            }
        }
    }
    return res;
}

} // namespace brwsr
