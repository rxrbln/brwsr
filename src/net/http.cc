// HTTP/1.1, HTTP/2 multiplexed, HTTP/3/QUIC, streaming downloads, LRU cache, RFC 6265bis cookies & CORS
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "net/http.h"
#include "core/text.h"
#include "core/memory_profile.h"
#include "core/str.h"
#include "core/thread_pool.h"
#include "net/brotli.h"
#include "net/http2.h"
#include "net/public_suffix.h"
#include "net/security.h"
#include "net/tls.h"

#include "abi/endian.h"
#include "net/socket.h"
#include "common/decompress.h"
#include "crypto/sha256.h"

#include <algorithm>
#ifndef _WIN32
#include <arpa/inet.h>
#endif
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <optional>
#include <tuple>
#include <unordered_set>

#ifndef BRWSR_KRNL
#include <atomic>
#include <chrono>
#include <dirent.h>
#include <mutex>
#ifndef _WIN32
#include <netinet/in.h>
#include <netinet/tcp.h>
#else
#include <filesystem>
#include <io.h>
#include <process.h>
#include <windows.h>
#endif
#include <thread>
#endif

namespace brwsr {

namespace {

// Dynamic decompression bomb guard: generous minimum for small inputs (32 MiB),
// max 256x expansion ratio for larger inputs, clamped to physical RAM / 2 when known.
// Resource budget for the head(s) of one response, all interim responses included.
constexpr size_t kMaxResponseHeadBytes = 256u << 10;
constexpr const char* kOnUsedConnection = " on a connection that was used before";
constexpr size_t kHardCeil = 512u << 20; // 512 MiB sanity ceiling for single in-memory HTTP response

// Largest body fetch() buffers; bigger resources are streamed by fetch_stream().
size_t max_buffered_body_bytes() {
    const uint64_t phys_ram = MemoryProfile::detect_total_ram_bytes();
    if (phys_ram == 0) return kHardCeil;
    return static_cast<size_t>(std::min<uint64_t>(kHardCeil, std::max<uint64_t>(16ull << 20, phys_ram / 2ull)));
}

size_t compute_max_decompressed_size(size_t compressed_len) {
    constexpr size_t kMinBudget = 32u << 20;  // 32 MiB for small legitimate highly-compressible inputs
    size_t ratio_cap = (compressed_len <= SIZE_MAX / 256u) ? (compressed_len * 256u) : SIZE_MAX;
    size_t limit = std::max(kMinBudget, ratio_cap);
    if (limit > kHardCeil) limit = kHardCeil;
    if (compressed_len > limit) limit = compressed_len; // Never smaller than input itself
    const uint64_t phys_ram = MemoryProfile::detect_total_ram_bytes();
    if (phys_ram > 0) {
        const uint64_t half_ram = std::max<uint64_t>(16ull << 20, phys_ram / 2ull);
        const size_t ram_cap = (half_ram >= static_cast<uint64_t>(SIZE_MAX))
                                   ? SIZE_MAX
                                   : static_cast<size_t>(half_ram);
        if (limit > ram_cap) limit = ram_cap;
    }
    return limit;
}

// Single-pass growing DEFLATE decompressor (zero retries from byte 0, bomb-guarded)
bool inflate_codes_growing(usr::detail::DeflateBitReader& br,
                           const usr::detail::DeflateHuffTable& litlen,
                           const usr::detail::DeflateHuffTable& dist,
                           std::vector<uint8_t>& out,
                           size_t max_out) {
    static constexpr uint16_t kLenBase[29] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
    };
    static constexpr uint8_t kLenExtra[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
    };
    static constexpr uint16_t kDistBase[30] = {
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
    };
    static constexpr uint8_t kDistExtra[30] = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
    };

    for (;;) {
        uint16_t sym = 0u;
        if (!litlen.decode(br, &sym)) return false;
        if (sym < 256u) {
            if (out.size() >= max_out) return false;
            out.push_back(static_cast<uint8_t>(sym));
        } else if (sym == 256u) {
            return true;
        } else if (sym <= 285u) {
            const uint32_t li = sym - 257u;
            uint32_t extra = 0u;
            if (!br.read_bits(kLenExtra[li], &extra)) return false;
            const size_t length = static_cast<size_t>(kLenBase[li]) + extra;

            uint16_t dsym = 0u;
            if (!dist.decode(br, &dsym) || dsym >= 30u) return false;
            uint32_t dextra = 0u;
            if (!br.read_bits(kDistExtra[dsym], &dextra)) return false;
            const size_t distance = static_cast<size_t>(kDistBase[dsym]) + dextra;

            const size_t dst_pos = out.size();
            if (distance == 0u || distance > dst_pos || length > max_out - dst_pos) return false;
            out.resize(dst_pos + length);
            uint8_t* dst = out.data() + dst_pos;
            const uint8_t* src = out.data() + (dst_pos - distance);
            if (distance >= length) {
                std::memcpy(dst, src, length);
            } else if (distance == 1u) {
                std::memset(dst, *src, length);
            } else {
                size_t copied = distance;
                std::memcpy(dst, src, copied);
                while (copied < length) {
                    const size_t chunk = std::min(copied, length - copied);
                    std::memcpy(dst + copied, dst, chunk);
                    copied += chunk;
                }
            }
        } else {
            return false;
        }
    }
}

// `used` receives the length of the deflate stream within src.
bool inflate_raw_growing(const uint8_t* src, size_t src_len, std::vector<uint8_t>& out, size_t max_out,
                         size_t* used = nullptr) {
    if (!src) return false;
    usr::detail::DeflateBitReader br{src, src_len, 0u, 0u, 0u};
    uint32_t bfinal = 0u;
    do {
        uint32_t btype = 0u;
        if (!br.read_bits(1u, &bfinal) || !br.read_bits(2u, &btype)) return false;
        if (btype == 0u) {
            br.align_byte();
            if (br.pos + 4u > br.len) return false;
            const uint16_t blen = abi::rd_le16(br.src + br.pos);
            const uint16_t nlen = abi::rd_le16(br.src + br.pos + 2u);
            br.pos += 4u;
            if (static_cast<uint16_t>(blen ^ 0xFFFFu) != nlen) return false;
            if (blen > br.len - br.pos || blen > max_out - out.size()) return false;
            out.insert(out.end(), br.src + br.pos, br.src + br.pos + blen);
            br.pos += blen;
        } else if (btype == 1u) {
            uint8_t ll_lens[288];
            uint8_t d_lens[30];
            for (uint32_t i = 0u; i <= 143u; ++i) ll_lens[i] = 8u;
            for (uint32_t i = 144u; i <= 255u; ++i) ll_lens[i] = 9u;
            for (uint32_t i = 256u; i <= 279u; ++i) ll_lens[i] = 7u;
            for (uint32_t i = 280u; i <= 287u; ++i) ll_lens[i] = 8u;
            for (uint32_t i = 0u; i < 30u; ++i) d_lens[i] = 5u;
            usr::detail::DeflateHuffTable litlen{}, dist{};
            if (!litlen.build(ll_lens, 288u) || !dist.build(d_lens, 30u)) return false;
            if (!inflate_codes_growing(br, litlen, dist, out, max_out)) return false;
        } else if (btype == 2u) {
            uint32_t hlit = 0u, hdist = 0u, hclen = 0u;
            if (!br.read_bits(5u, &hlit) || !br.read_bits(5u, &hdist) || !br.read_bits(4u, &hclen)) {
                return false;
            }
            hlit += 257u;
            hdist += 1u;
            hclen += 4u;
            if (hlit > 286u || hdist > 30u) return false;

            static constexpr uint8_t kOrder[19] = {
                16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
            };
            uint8_t cl_lens[19]{};
            for (uint32_t i = 0u; i < hclen; ++i) {
                uint32_t v = 0u;
                if (!br.read_bits(3u, &v)) return false;
                cl_lens[kOrder[i]] = static_cast<uint8_t>(v);
            }
            usr::detail::DeflateHuffTable cl_tbl{};
            if (!cl_tbl.build(cl_lens, 19u)) return false;

            uint8_t lens[286u + 30u]{};
            const uint32_t total = hlit + hdist;
            uint32_t idx = 0u;
            while (idx < total) {
                uint16_t sym = 0u;
                if (!cl_tbl.decode(br, &sym)) return false;
                if (sym < 16u) {
                    lens[idx++] = static_cast<uint8_t>(sym);
                } else {
                    uint8_t val = 0u;
                    uint32_t rep = 0u;
                    if (sym == 16u) {
                        if (idx == 0u) return false;
                        val = lens[idx - 1u];
                        if (!br.read_bits(2u, &rep)) return false;
                        rep += 3u;
                    } else if (sym == 17u) {
                        if (!br.read_bits(3u, &rep)) return false;
                        rep += 3u;
                    } else if (sym == 18u) {
                        if (!br.read_bits(7u, &rep)) return false;
                        rep += 11u;
                    } else {
                        return false;
                    }
                    if (idx + rep > total) return false;
                    for (uint32_t r = 0u; r < rep; ++r) lens[idx++] = val;
                }
            }
            usr::detail::DeflateHuffTable litlen{}, dist{};
            if (!litlen.build(lens, hlit) || !dist.build(lens + hlit, hdist)) return false;
            if (!inflate_codes_growing(br, litlen, dist, out, max_out)) return false;
        } else {
            return false;
        }
    } while (bfinal == 0u);
    br.align_byte();
    if (used) *used = br.pos;
    return true;
}

bool inflate_zlib_growing(const uint8_t* src, size_t src_len, std::vector<uint8_t>& out, size_t max_out) {
    if (!src || src_len < 6u) return false;
    const uint8_t cmf = src[0];
    const uint8_t flg = src[1];
    if ((cmf & 0x0Fu) != 8u || (cmf >> 4) > 7u) return false;
    if ((((static_cast<uint16_t>(cmf) << 8) | flg) % 31u) != 0u) return false;
    if ((flg & 0x20u) != 0u) return false;

    out.clear();
    out.reserve(std::min(max_out, src_len * 4u + 4096u));
    size_t used = 0;
    if (!inflate_raw_growing(src + 2u, src_len - 2u, out, max_out, &used)) return false;
    // Some servers omit the Adler-32 trailer or append bytes after it
    const uint8_t* trailer = src + 2u + used;
    return src + src_len - trailer < 4 || usr::adler32(out.data(), out.size()) == abi::rd_be32(trailer);
}

bool gunzip(const uint8_t* src, size_t len, std::vector<uint8_t>& out) {
    if (len < 12 || src[0] != 0x1F || src[1] != 0x8B || src[2] != 8) return false;
    uint8_t flg = src[3];
    size_t pos = 10;
    if (flg & 0x04) {
        if (pos + 2 > len) return false;
        pos += 2 + abi::rd_le16(src + pos);
    }
    if (flg & 0x08) { while (pos < len && src[pos] != 0) ++pos; ++pos; }
    if (flg & 0x10) { while (pos < len && src[pos] != 0) ++pos; ++pos; }
    if (flg & 0x02) pos += 2;
    if (pos >= len) return false;

    const size_t max_out = compute_max_decompressed_size(len);
    const uint32_t isize = abi::rd_le32(src + len - 4);
    const size_t hint = std::min<size_t>(std::min<size_t>(isize, len * 8 + 65536), max_out);
    out.clear();
    out.reserve(hint > 0 ? hint : std::min<size_t>(len * 4 + 4096, max_out));
    // The deflate stream ends itself: servers omit the CRC and length after it or append bytes
    return inflate_raw_growing(src + pos, len - pos, out, max_out);
}

bool inflate_auto(const uint8_t* src, size_t len, std::vector<uint8_t>& out) {
    const size_t max_out = compute_max_decompressed_size(len);
    if (inflate_zlib_growing(src, len, out, max_out)) return true;
    out.clear();
    out.reserve(std::min(max_out, len * 4u + 4096u));
    return inflate_raw_growing(src, len, out, max_out);
}

// Single-pass growing Zstandard decompressor (zero retries from byte 0, bomb-guarded)
bool decode_zstd(const uint8_t* src, size_t src_len, std::vector<uint8_t>& out) {
    if (!src || src_len < 4u) return false;
    const size_t max_out = compute_max_decompressed_size(src_len);

    static constexpr uint32_t kZstdMagic          = 0xFD2FB528u;
    static constexpr uint32_t kSkippableMagicMask = 0xFFFFFFF0u;
    static constexpr uint32_t kSkippableMagicBase = 0x184D2A50u;
    static constexpr uint32_t kMaxBlockSize       = 131072u;

    out.clear();
    size_t pos = 0u;
    size_t dst_pos = 0u;
    usr::detail::ZstdFrameState st{};

    auto ensure_room = [&](size_t need) -> bool {
        if (need > max_out - dst_pos) return false;
        const size_t required = dst_pos + need;
        if (out.size() >= required) return true;
        size_t next_cap = std::max(required, out.size() <= (max_out / 2u) ? out.size() * 2u : max_out);
        if (next_cap > max_out) next_cap = max_out;
        out.resize(next_cap);
        return true;
    };

    while (pos < src_len) {
        if (src_len - pos < 4u) return false;
        const uint32_t magic = abi::rd_le32(src + pos);
        pos += 4u;

        if ((magic & kSkippableMagicMask) == kSkippableMagicBase) {
            if (src_len - pos < 4u) return false;
            const uint32_t skip_len = abi::rd_le32(src + pos);
            pos += 4u;
            if (skip_len > src_len - pos) return false;
            pos += skip_len;
            continue;
        }
        if (magic != kZstdMagic) return false;

        if (pos >= src_len) return false;
        const uint8_t fhd = src[pos++];
        const uint32_t fcs_flag       = (fhd >> 6) & 3u;
        const bool     single_segment = ((fhd >> 5) & 1u) != 0u;
        if (((fhd >> 3) & 3u) != 0u) return false;
        const bool     has_checksum   = ((fhd >> 2) & 1u) != 0u;
        const uint32_t did_flag       = fhd & 3u;

        if (!single_segment) {
            if (pos >= src_len) return false;
            ++pos;
        }
        static constexpr uint8_t kDidBytes[4] = {0, 1, 2, 4};
        const size_t did_len = kDidBytes[did_flag];
        if (did_len > src_len - pos) return false;
        uint32_t dict_id = 0u;
        if (did_len == 1u) dict_id = src[pos];
        else if (did_len == 2u) dict_id = abi::rd_le16(src + pos);
        else if (did_len == 4u) dict_id = abi::rd_le32(src + pos);
        pos += did_len;
        if (dict_id != 0u) return false;

        bool has_fcs = false;
        uint64_t fcs = 0u;
        if (fcs_flag == 0u) {
            if (single_segment) {
                if (pos >= src_len) return false;
                fcs = src[pos++];
                has_fcs = true;
            }
        } else if (fcs_flag == 1u) {
            if (src_len - pos < 2u) return false;
            fcs = static_cast<uint64_t>(abi::rd_le16(src + pos)) + 256u;
            pos += 2u;
            has_fcs = true;
        } else if (fcs_flag == 2u) {
            if (src_len - pos < 4u) return false;
            fcs = abi::rd_le32(src + pos);
            pos += 4u;
            has_fcs = true;
        } else {
            if (src_len - pos < 8u) return false;
            fcs = abi::rd_le64(src + pos);
            pos += 8u;
            has_fcs = true;
        }

        if (has_fcs) {
            if (fcs > static_cast<uint64_t>(max_out - dst_pos)) return false;
            if (!ensure_room(static_cast<size_t>(fcs))) return false;
        }

        st.reset();
        const size_t frame_start_dst = dst_pos;

        for (;;) {
            if (src_len - pos < 3u) return false;
            const uint32_t bh = usr::detail::rd_le24(src + pos);
            pos += 3u;

            const bool     last_block = (bh & 1u) != 0u;
            const uint32_t block_type = (bh >> 1) & 3u;
            const uint32_t block_size = bh >> 3;

            if (block_type == 0u) {
                if (block_size > kMaxBlockSize || block_size > src_len - pos) return false;
                if (!ensure_room(block_size)) return false;
                std::memcpy(out.data() + dst_pos, src + pos, block_size);
                dst_pos += block_size;
                pos += block_size;
            } else if (block_type == 1u) {
                if (block_size > kMaxBlockSize || pos >= src_len) return false;
                if (!ensure_room(block_size)) return false;
                const uint8_t b = src[pos++];
                std::memset(out.data() + dst_pos, b, block_size);
                dst_pos += block_size;
            } else if (block_type == 2u) {
                if (block_size > kMaxBlockSize || block_size > src_len - pos) return false;
                // A Zstd block outputs at most 128 KiB; guarantee slack for in-place literals tail.
                const size_t want_slack = std::min<size_t>(max_out - dst_pos, 262144u);
                if (out.size() < dst_pos + want_slack) {
                    size_t next_cap = std::max(dst_pos + want_slack,
                                               out.size() <= (max_out / 2u) ? out.size() * 2u : max_out);
                    if (next_cap > max_out) next_cap = max_out;
                    out.resize(next_cap);
                }
                if (!usr::detail::zstd_decode_compressed_block(src + pos, block_size,
                                                               out.data(), out.size(),
                                                               frame_start_dst, &dst_pos, st)) {
                    return false;
                }
                pos += block_size;
            } else {
                return false;
            }

            if (last_block) break;
        }

        const size_t frame_out_len = dst_pos - frame_start_dst;
        if (has_fcs && frame_out_len != fcs) return false;

        if (has_checksum) {
            if (src_len - pos < 4u) return false;
            const uint32_t expected = abi::rd_le32(src + pos);
            pos += 4u;
            const uint32_t actual = static_cast<uint32_t>(
                usr::detail::xxh64(out.data() + frame_start_dst, frame_out_len) & 0xFFFFFFFFULL);
            if (actual != expected) return false;
        }
    }

    out.resize(dst_pos);
    return true;
}

// RFC 9110 §8.4: decode single or comma-separated stacked Content-Encoding tokens in reverse order.
bool decompress_single_encoding(std::string_view enc, const uint8_t* src, size_t src_len,
                                std::vector<uint8_t>& out) {
    if (enc == "br") {
        return decompress_brotli(src, src_len, out, compute_max_decompressed_size(src_len));
    }
    if (enc == "gzip" || enc == "x-gzip") {
        return gunzip(src, src_len, out);
    }
    if (enc == "deflate") {
        return inflate_auto(src, src_len, out);
    }
    if (enc == "zstd") {
        return decode_zstd(src, src_len, out);
    }
    return false;
}

std::vector<std::string> parse_content_encodings(std::string_view content_encoding) {
    std::vector<std::string> tokens;
    size_t pos = 0;
    while (pos < content_encoding.size()) {
        size_t comma = content_encoding.find(',', pos);
        if (comma == std::string_view::npos) comma = content_encoding.size();
        std::string tok = ascii_lower(trim_view(content_encoding.substr(pos, comma - pos)));
        if (!tok.empty() && tok != "identity") tokens.push_back(std::move(tok));
        pos = comma + 1;
    }
    return tokens;
}

// Decodes in place. Unknown codings leave the body as received; false if a known coding fails to decode.
bool decompress_body(std::string_view content_encoding, std::vector<uint8_t>& body) {
    if (content_encoding.empty() || body.empty()) return true;
    const auto tokens = parse_content_encodings(content_encoding);
    for (const auto& t : tokens)
        if (t != "br" && t != "gzip" && t != "x-gzip" && t != "deflate" && t != "zstd") return true;
    if (tokens.size() > 4) return false;
    for (auto it = tokens.rbegin(); it != tokens.rend(); ++it) {
        std::vector<uint8_t> uncomp;
        if (!decompress_single_encoding(*it, body.data(), body.size(), uncomp)) return false;
        body = std::move(uncomp);
    }
    return true;
}

std::string guess_mime(std::string_view path) {
    auto ends = [&](std::string_view ext) {
        return path.size() >= ext.size() && ascii_ieq(path.substr(path.size() - ext.size()), ext);
    };
    if (ends(".html") || ends(".htm")) return "text/html";
    if (ends(".css")) return "text/css";
    if (ends(".js") || ends(".mjs")) return "application/javascript";
    if (ends(".png")) return "image/png";
    if (ends(".jpg") || ends(".jpeg")) return "image/jpeg";
    if (ends(".avif")) return "image/avif";
    if (ends(".jxl")) return "image/jxl";
    if (ends(".webp")) return "image/webp";
    if (ends(".gif")) return "image/gif";
    if (ends(".ico")) return "image/x-icon";
    if (ends(".bmp")) return "image/bmp";
    if (ends(".ppm")) return "image/x-portable-pixmap";
    if (ends(".svg")) return "image/svg+xml";
    if (ends(".json")) return "application/json";
    return "text/plain";
}

// Streaming chunked Transfer-Encoding decoder (zero full-body RAM buffering).
struct ChunkedStreamDecoder {
    enum class State : uint8_t { SizeLine, Data, DataCr, DataLf, Trailers, Done, Error };
    State state = State::SizeLine;
    std::string line_buf;
    uint64_t remaining = 0;
    size_t consumed = 0; // bytes of the last feed() that belong to this body

    static bool parse_size(std::string_view line, uint64_t& sz) {
        size_t k = 0;
        for (sz = 0; k < line.size() && hex_val(line[k]) >= 0; ++k) {
            if (sz > (UINT64_MAX >> 4)) return false;
            sz = (sz << 4) | static_cast<uint64_t>(hex_val(line[k]));
        }
        const std::string_view rest = trim_view(line.substr(k));
        return k > 0 && (rest.empty() || rest.front() == ';');
    }

    bool feed(const uint8_t* data, size_t len, const HttpChunkCallback& on_chunk,
              bool& out_aborted, uint64_t& out_bytes) {
        size_t i = 0;
        while (i < len && state != State::Done && state != State::Error) {
            if (state == State::SizeLine) {
                char c = static_cast<char>(data[i++]);
                line_buf.push_back(c);
                if (line_buf.size() > 4096) { state = State::Error; return false; }
                if (line_buf.size() >= 2 && line_buf[line_buf.size() - 2] == '\r' && line_buf.back() == '\n') {
                    uint64_t sz = 0;
                    if (!parse_size(std::string_view(line_buf).substr(0, line_buf.size() - 2), sz)) {
                        state = State::Error;
                        return false;
                    }
                    line_buf.clear();
                    if (sz == 0) {
                        state = State::Trailers;
                    } else {
                        remaining = sz;
                        state = State::Data;
                    }
                }
            } else if (state == State::Data) {
                const size_t avail = len - i;
                const size_t take = (remaining < static_cast<uint64_t>(avail))
                                        ? static_cast<size_t>(remaining)
                                        : avail;
                if (take > 0) {
                    if (on_chunk && !on_chunk(data + i, take)) {
                        out_aborted = true;
                        return false;
                    }
                    out_bytes += take;
                    remaining -= take;
                    i += take;
                }
                if (remaining == 0) state = State::DataCr;
            } else if (state == State::DataCr) {
                if (data[i++] != '\r') { state = State::Error; return false; }
                state = State::DataLf;
            } else if (state == State::DataLf) {
                if (data[i++] != '\n') { state = State::Error; return false; }
                state = State::SizeLine;
            } else if (state == State::Trailers) {
                char c = static_cast<char>(data[i++]);
                line_buf.push_back(c);
                if (line_buf.size() > 16384) { state = State::Error; return false; }
                if (line_buf.size() == 2 && line_buf[0] == '\r' && line_buf[1] == '\n') {
                    line_buf.clear();
                    state = State::Done;
                } else if (line_buf.size() >= 4 &&
                           line_buf[line_buf.size() - 4] == '\r' &&
                           line_buf[line_buf.size() - 3] == '\n' &&
                           line_buf[line_buf.size() - 2] == '\r' &&
                           line_buf[line_buf.size() - 1] == '\n') {
                    line_buf.clear();
                    state = State::Done;
                }
            }
        }
        consumed = i;
        return state != State::Error;
    }
};

bool is_valid_http_token(std::string_view s) {
    if (s.empty()) return false;
    for (char c : s) {
        unsigned char u = static_cast<unsigned char>(c);
        if (u <= 0x20 || u >= 0x7F) return false;
        if (c == '(' || c == ')' || c == '<' || c == '>' || c == '@' || c == ',' || c == ';' ||
            c == ':' || c == '\\' || c == '"' || c == '/' || c == '[' || c == ']' || c == '?' ||
            c == '=' || c == '{' || c == '}') return false;
    }
    return true;
}

bool has_ctl_chars(std::string_view s) {
    for (char c : s) {
        unsigned char u = static_cast<unsigned char>(c);
        if (u < 0x20 || u == 0x7F) return true;
    }
    return false;
}

bool is_http_url(const Url& u) { return u.scheme == "http" || u.scheme == "https"; }

// Sec-Fetch-* is only sent to potentially trustworthy URLs.
bool is_trustworthy_url(const Url& u) {
    if (u.scheme == "https") return true;
    const std::string h = ascii_lower(u.host);
    return h == "localhost" || h.ends_with(".localhost") || h == "[::1]" || h == "::1" ||
           (h.starts_with("127.") && host_is_ip_literal(h));
}

// Url drops the userinfo while parsing, so look for it in the raw Location.
bool location_has_userinfo(std::string_view loc) {
    const size_t slashes = loc.find_first_of("/\\");
    if (slashes == std::string_view::npos || slashes + 1 >= loc.size() ||
        (loc[slashes + 1] != '/' && loc[slashes + 1] != '\\')) return false;
    if (slashes > 0 && loc[slashes - 1] != ':') return false;
    const std::string_view authority = loc.substr(slashes + 2);
    return authority.substr(0, authority.find_first_of("/\\?#")).find('@') != std::string_view::npos;
}

const char* fetch_mode_name(RequestMode m) {
    switch (m) {
    case RequestMode::Navigate:   return "navigate";
    case RequestMode::SameOrigin: return "same-origin";
    case RequestMode::NoCors:     return "no-cors";
    case RequestMode::Cors:       break;
    }
    return "cors";
}

const char* fetch_destination_name(RequestDestination d) {
    static constexpr const char* kNames[] = {"document", "iframe", "empty", "script", "style",
                                             "image",    "font",   "audio", "video",  "worker"};
    return kNames[static_cast<size_t>(d)];
}

bool is_top_level_navigation(const HttpClient::Hop& h) {
    return h.mode == RequestMode::Navigate && h.destination == RequestDestination::Document;
}

// SameSite=Lax cookies accompany a cross-site request only if it is a top-level navigation by a safe method.
bool allows_lax_cookies(const HttpClient::Hop& h) {
    return is_top_level_navigation(h) && (h.method == "GET" || h.method == "HEAD");
}

bool is_redirect_status(int status) {
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

template <class F> void for_each_list_item(std::string_view list, F&& fn) {
    for (size_t pos = 0; pos <= list.size();) {
        const size_t comma = std::min(list.find(',', pos), list.size());
        const std::string_view item = trim_view(list.substr(pos, comma - pos));
        if (!item.empty()) fn(item);
        pos = comma + 1;
    }
}

bool parse_i64(std::string_view s, int64_t& out);

// Content-Length of possibly repeated fields: -1 if absent or not a number, false if they contradict.
bool parse_content_length(const H2HeaderList& fields, int64_t& out) {
    out = -1;
    bool seen = false, conflict = false;
    for (const auto& f : fields) {
        if (!ascii_ieq(f.first, "content-length")) continue;
        for_each_list_item(f.second, [&](std::string_view item) {
            int64_t v = -1;
            const bool digits = item.find_first_not_of("0123456789") == std::string_view::npos;
            if (!digits || !parse_i64(item, v)) v = -1;
            if (seen && v != out) conflict = true;
            seen = true;
            out = v;
        });
    }
    return !conflict;
}

// RFC 9110 §5.3: repeated fields form one list; single-valued fields keep one value.
bool add_response_header(std::unordered_map<std::string, std::string>& headers, const std::string& name,
                         const std::string& value) {
    static constexpr std::string_view kSingle[] = {
        "age", "content-disposition", "content-length", "content-location", "content-range", "date", "etag",
        "expires", "last-modified", "refresh", "retry-after", "server", "sourcemap", "strict-transport-security"};
    auto it = headers.find(name);
    if (it == headers.end()) {
        headers.emplace(name, value);
        return true;
    }
    if (name == "location") return it->second == value;
    if (name == "content-type") {
        if (value.find('/') != std::string::npos) it->second = value;
    } else if (std::find(std::begin(kSingle), std::end(kSingle), name) == std::end(kSingle)) {
        it->second += ", " + value;
    }
    return true;
}

struct H1Head {
    int status = 0;
    bool chunked = false;
    bool close = false;
    int64_t length = -1;
    H2HeaderList fields; // lower-case names in wire order
};

// Incremental parser for the head of the final response; interim 1xx heads are skipped (RFC 9110 §15.2).
struct H1HeadReader {
    H1Head head;
    std::string error;
    size_t pos = 0; // once done: offset of the body
    size_t scan = 0;

    // True when done, successfully or with `error` set.
    bool feed(const std::vector<uint8_t>& buf) {
        for (;;) {
            size_t end = std::string::npos;
            for (size_t i = std::max(scan, pos); i < buf.size(); ++i) {
                if (buf[i] != '\n') continue;
                const size_t k = i + 1 + (i + 1 < buf.size() && buf[i + 1] == '\r' ? 1 : 0);
                if (k < buf.size() && buf[k] == '\n') { end = k + 1; break; }
            }
            if ((end == std::string::npos ? buf.size() : end) > kMaxResponseHeadBytes) {
                error = "HTTP response headers too large";
                return true;
            }
            if (end == std::string::npos) {
                scan = buf.size() > 2 ? buf.size() - 2 : 0;
                return false;
            }
            if (!parse(std::string_view(reinterpret_cast<const char*>(buf.data()) + pos, end - pos))) return true;
            pos = scan = end;
            if (head.status == 101) {
                error = "Unexpected protocol switch";
                return true;
            }
            if (head.status >= 200) return true;
        }
    }

    bool fail(const char* msg) {
        error = msg;
        return false;
    }

    bool parse(std::string_view text) {
        head = {};
        bool first = true, http10 = false, keep_last = false;
        while (!text.empty()) {
            const size_t nl = text.find('\n');
            std::string_view line = text.substr(0, nl);
            text.remove_prefix(nl + 1);
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            if (line.empty()) continue;
            if (line.find('\0') != std::string_view::npos || line.find('\r') != std::string_view::npos)
                return fail("Malformed HTTP response");
            if (first) {
                first = false;
                const size_t sp = line.find(' ');
                if (!ascii_istarts_with(line, "HTTP/") || sp == std::string_view::npos)
                    return fail("Malformed HTTP response");
                http10 = line.substr(5, sp - 5) == "1.0";
                line = trim_view(line.substr(sp));
                if (!parse_int(line.substr(0, line.find(' ')), head.status) || head.status < 100 || head.status > 999)
                    return fail("Malformed HTTP response");
                continue;
            }
            if (line.front() == ' ' || line.front() == '\t') { // obs-fold
                if (keep_last) head.fields.back().second += " " + trim(line);
                continue;
            }
            const size_t colon = line.find(':');
            const std::string_view name = trim_view(line.substr(0, colon));
            keep_last = colon != std::string_view::npos && is_valid_http_token(name);
            if (keep_last) head.fields.emplace_back(ascii_lower(name), trim(line.substr(colon + 1)));
        }

        bool keep_alive = false, unknown_coding = false;
        for (const auto& f : head.fields) {
            if (f.first == "connection") {
                for_each_list_item(f.second, [&](std::string_view t) {
                    if (ascii_ieq(t, "close")) head.close = true;
                    else if (ascii_ieq(t, "keep-alive")) keep_alive = true;
                });
            } else if (f.first == "transfer-encoding") {
                for_each_list_item(f.second, [&](std::string_view t) {
                    if (head.chunked || !(ascii_ieq(t, "chunked") || ascii_ieq(t, "identity"))) unknown_coding = true;
                    if (ascii_ieq(t, "chunked")) head.chunked = true;
                });
            }
        }
        if (unknown_coding) return fail("Unsupported transfer coding");
        if (http10 && !keep_alive) head.close = true;
        if (!parse_content_length(head.fields, head.length)) return fail("Conflicting Content-Length");
        if (head.chunked && head.length >= 0) { // RFC 9112 §6.3: chunked wins, the connection is not trusted
            head.length = -1;
            head.close = true;
        }
        return true;
    }
};

// Reads up to len bytes: 0 at a clean EOF, <0 on failure with one of the flags set for cancel or timeout.
using H1ReadFn = std::function<ssize_t(uint8_t* buf, size_t len, bool* cancelled, bool* timed_out)>;

struct H1Exchange {
    H1Head head;        // status 0 until a complete final head arrived
    std::string error;  // transport or framing failure; the body is then incomplete
    bool got_data = false;
    bool cancelled = false;
    bool timed_out = false;
    bool aborted = false;  // a callback asked to stop
    bool reusable = false; // the connection is positioned at the next response
};

// The one HTTP/1 response reader: head, framing (RFC 9112 §6.3) and body delivery.
H1Exchange read_h1_response(const H1ReadFn& read, bool head_request,
                            const std::function<bool(const H1Head&)>& on_head, const HttpChunkCallback& on_body) {
    H1Exchange x;
    std::vector<uint8_t> buf(65536), start;
    H1HeadReader hr;
    while (!hr.feed(start)) {
        const ssize_t n = read(buf.data(), buf.size(), &x.cancelled, &x.timed_out);
        if (n <= 0) {
            x.error = x.cancelled ? "HTTP request cancelled"
                      : x.timed_out ? "HTTP request timed out"
                      : x.got_data ? "Malformed HTTP response" : n == 0 ? "Connection closed without an answer" : "Connection lost without an answer";
            return x;
        }
        x.got_data = true;
        start.insert(start.end(), buf.data(), buf.data() + n);
    }
    if (!hr.error.empty()) {
        x.error = std::move(hr.error);
        return x;
    }
    x.head = std::move(hr.head);
    if (on_head && !on_head(x.head)) {
        x.aborted = true;
        return x;
    }

    const bool no_body = head_request || x.head.status == 204 || x.head.status == 304;
    const bool chunked = x.head.chunked && !no_body;
    const int64_t length = no_body ? 0 : x.head.length;
    ChunkedStreamDecoder dec;
    uint64_t got = 0;
    bool done = length == 0, surplus = false;
    auto deliver = [&](const uint8_t* p, size_t n) {
        if (done) {
            surplus = surplus || n > 0;
        } else if (chunked) {
            if (!dec.feed(p, n, on_body, x.aborted, got)) {
                if (!x.aborted) x.error = "Malformed chunked response";
                return;
            }
            done = dec.state == ChunkedStreamDecoder::State::Done;
            surplus = dec.consumed < n;
        } else {
            const size_t take = length < 0 ? n : static_cast<size_t>(std::min<uint64_t>(n, static_cast<uint64_t>(length) - got));
            surplus = take < n;
            if (take > 0 && on_body && !on_body(p, take)) {
                x.aborted = true;
                return;
            }
            got += take;
            done = length >= 0 && got == static_cast<uint64_t>(length);
        }
    };
    deliver(start.data() + hr.pos, start.size() - hr.pos);
    std::vector<uint8_t>().swap(start);
    while (!done && !x.aborted && x.error.empty()) {
        const ssize_t n = read(buf.data(), buf.size(), &x.cancelled, &x.timed_out);
        if (n > 0) {
            deliver(buf.data(), static_cast<size_t>(n));
            continue;
        }
        if (n == 0 && !chunked && length < 0) return x; // delimited by the end of the connection
        // An event stream has no defined end, so whatever arrived is complete.
        const auto& fs = x.head.fields;
        const bool events = std::any_of(fs.begin(), fs.end(), [](const auto& f) {
            return f.first == "content-type" && ascii_istarts_with(f.second, "text/event-stream");
        });
        if (!x.cancelled && events && (n == 0 || x.timed_out)) return x;
        x.error = x.cancelled ? "HTTP request cancelled"
                              : (x.timed_out ? "HTTP request timed out" : "Truncated HTTP response");
    }
    x.reusable = done && !surplus && !x.aborted && x.error.empty() && !x.head.close;
    return x;
}

int64_t monotonic_ms() {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + static_cast<int64_t>(ts.tv_nsec / 1000000);
}

int64_t current_epoch_sec() {
    return static_cast<int64_t>(::time(nullptr));
}

int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= (m <= 2) ? 1 : 0;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153u * (m + (m > 2 ? -3u : 9u)) + 2u) / 5u + d - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

int parse_month_name(std::string_view m) {
    if (m.size() < 3) return 0;
    std::string_view p = m.substr(0, 3);
    if (ascii_ieq(p, "jan")) return 1;
    if (ascii_ieq(p, "feb")) return 2;
    if (ascii_ieq(p, "mar")) return 3;
    if (ascii_ieq(p, "apr")) return 4;
    if (ascii_ieq(p, "may")) return 5;
    if (ascii_ieq(p, "jun")) return 6;
    if (ascii_ieq(p, "jul")) return 7;
    if (ascii_ieq(p, "aug")) return 8;
    if (ascii_ieq(p, "sep")) return 9;
    if (ascii_ieq(p, "oct")) return 10;
    if (ascii_ieq(p, "nov")) return 11;
    if (ascii_ieq(p, "dec")) return 12;
    return 0;
}

bool parse_i64(std::string_view s, int64_t& out) {
    s = trim_view(s);
    if (s.empty()) return false;
    size_t i = 0;
    bool neg = false;
    if (s[i] == '-') { neg = true; ++i; }
    else if (s[i] == '+') { ++i; }
    if (i >= s.size() || !is_ascii_digit(s[i])) return false;
    uint64_t acc = 0;
    for (; i < s.size(); ++i) {
        if (!is_ascii_digit(s[i])) return false;
        uint64_t d = static_cast<uint64_t>(s[i] - '0');
        if (acc > (static_cast<uint64_t>(INT64_MAX) - d) / 10ULL) {
            acc = static_cast<uint64_t>(INT64_MAX);
        } else {
            acc = acc * 10ULL + d;
        }
    }
    out = neg ? -static_cast<int64_t>(acc) : static_cast<int64_t>(acc);
    return true;
}

bool parse_hms(std::string_view s, int& h, int& m, int& sec) {
    size_t c1 = s.find(':');
    if (c1 == std::string_view::npos) return false;
    size_t c2 = s.find(':', c1 + 1);
    if (c2 == std::string_view::npos) return false;
    if (!parse_int(s.substr(0, c1), h) ||
        !parse_int(s.substr(c1 + 1, c2 - c1 - 1), m) ||
        !parse_int(s.substr(c2 + 1), sec)) return false;
    if (h < 0 || h > 23 || m < 0 || m > 59 || sec < 0 || sec > 60) return false;
    if (sec == 60) sec = 59;
    return true;
}

#ifndef BRWSR_KRNL
std::string sha256_hex(std::string_view key) {
    uint8_t digest[crypto::Sha256::kHash]{};
    const uint8_t empty = 0;
    crypto::Sha256().update(key.empty() ? static_cast<const void*>(&empty) : key.data(), key.size()).final(digest);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (uint8_t b : digest) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0x0Fu]);
    }
    return out;
}

void mkdir_p(const std::string& path) {
    if (path.empty()) return;
#ifdef _WIN32
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
#else
    std::string cur;
    cur.reserve(path.size());
    size_t i = 0;
    if (path[0] == '/') {
        cur.push_back('/');
        i = 1;
    }
    while (i < path.size()) {
        size_t sl = path.find('/', i);
        if (sl == std::string::npos) sl = path.size();
        if (sl > i) {
            if (!cur.empty() && cur.back() != '/') cur.push_back('/');
            cur.append(path, i, sl - i);
            ::mkdir(cur.c_str(), 0700);
        }
        i = sl + 1;
    }
#endif
}

std::atomic<uint64_t> g_tmp_file_seq{1};

bool write_all_fd(int fd, const uint8_t* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = ::write(fd, data + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        off += static_cast<size_t>(w);
    }
    return true;
}

bool atomic_write_file_parts(const std::string& path,
                             const uint8_t* part1, size_t len1,
                             const uint8_t* part2, size_t len2,
                             mode_t mode) {
    const uint64_t seq = g_tmp_file_seq.fetch_add(1, std::memory_order_relaxed);
    std::string tmp = path + ".tmp." + std::to_string(static_cast<long>(::getpid())) + "." + std::to_string(seq);
#ifdef _WIN32
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_BINARY, _S_IREAD | _S_IWRITE);
    (void)mode;
#else
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, mode);
#endif
    if (fd < 0) return false;
    bool ok = true;
    if (part1 && len1 > 0) ok = write_all_fd(fd, part1, len1);
    if (ok && part2 && len2 > 0) ok = write_all_fd(fd, part2, len2);
    if (::close(fd) != 0) ok = false;
    if (!ok) {
        ::unlink(tmp.c_str());
        return false;
    }
#ifdef _WIN32
    if (!::MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
#else
    if (::rename(tmp.c_str(), path.c_str()) != 0) {
#endif
        ::unlink(tmp.c_str());
        return false;
    }
    return true;
}

bool atomic_write_file(const std::string& path, const uint8_t* data, size_t len, mode_t mode) {
    return atomic_write_file_parts(path, data, len, nullptr, 0, mode);
}

void prune_disk_cache_dir(const std::string& dir, size_t budget_bytes,
                          std::vector<std::string>* out_removed_hashes = nullptr) {
    if (dir.empty() || budget_bytes == 0) return;
    DIR* dp = ::opendir(dir.c_str());
    if (!dp) return;
    struct FileRec {
        std::string path;
        std::string hash;
        time_t mtime;
        size_t size;
    };
    std::vector<FileRec> files;
    size_t total = 0;
    while (struct dirent* de = ::readdir(dp)) {
        std::string_view name(de->d_name);
        if (name.size() <= 6 || name.substr(name.size() - 6) != ".cache") continue;
        std::string full = dir + "/" + std::string(name);
        struct stat st{};
        if (::stat(full.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
            const size_t sz = static_cast<size_t>(std::max<off_t>(0, st.st_size));
            total += sz;
            files.push_back(FileRec{std::move(full), std::string(name.substr(0, name.size() - 6)), st.st_mtime, sz});
        }
    }
    ::closedir(dp);
    if (total <= budget_bytes) return;
    std::sort(files.begin(), files.end(), [](const FileRec& a, const FileRec& b) {
        return a.mtime < b.mtime;
    });
    const size_t target = (budget_bytes * 4u) / 5u;
    for (const auto& f : files) {
        if (total <= target) break;
        if (::unlink(f.path.c_str()) == 0) {
            total = (total >= f.size) ? (total - f.size) : 0;
            if (out_removed_hashes) out_removed_hashes->push_back(f.hash);
        }
    }
}

void append_be32(std::vector<uint8_t>& buf, uint32_t v) {
    uint8_t b[4];
    abi::wr_be32(b, v);
    buf.insert(buf.end(), b, b + 4);
}

void append_be64(std::vector<uint8_t>& buf, uint64_t v) {
    uint8_t b[8];
    abi::wr_be64(b, v);
    buf.insert(buf.end(), b, b + 8);
}

void append_lstr(std::vector<uint8_t>& buf, std::string_view s) {
    append_be32(buf, static_cast<uint32_t>(s.size()));
    buf.insert(buf.end(), s.begin(), s.end());
}

bool read_be32(const uint8_t* p, size_t len, size_t& pos, uint32_t& out) {
    if (4 > len - pos) return false;
    out = abi::rd_be32(p + pos);
    pos += 4;
    return true;
}

bool read_be64(const uint8_t* p, size_t len, size_t& pos, uint64_t& out) {
    if (8 > len - pos) return false;
    out = abi::rd_be64(p + pos);
    pos += 8;
    return true;
}

std::string escape_cookie_field(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '\t') out += "\\t";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else out.push_back(c);
    }
    return out;
}

std::string unescape_cookie_field(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            char nxt = s[++i];
            if (nxt == 't') out.push_back('\t');
            else if (nxt == 'n') out.push_back('\n');
            else if (nxt == 'r') out.push_back('\r');
            else out.push_back(nxt);
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}
#endif

size_t estimate_response_bytes(const std::string& key, const HttpResponse& r) {
    size_t sz = key.size() + r.body.size() + r.content_type.size() + 256u;
    for (const auto& kv : r.headers) sz += kv.first.size() + kv.second.size() + 48u;
    return sz;
}

bool vary_contains_wildcard(std::string_view vary_hdr) {
    size_t pos = 0;
    while (pos < vary_hdr.size()) {
        size_t comma = vary_hdr.find(',', pos);
        if (comma == std::string_view::npos) comma = vary_hdr.size();
        if (trim_view(vary_hdr.substr(pos, comma - pos)) == "*") return true;
        pos = comma + 1;
    }
    return false;
}

inline constexpr const char* kAcceptXhr = "application/json, text/plain, */*";
inline constexpr const char* kAcceptDocument = "text/html,application/xhtml+xml,text/css,image/avif,image/webp,image/jxl,image/png,image/jpeg,image/gif,image/svg+xml,*/*;q=0.8";

// Cookie jar budget: RFC 6265bis size limits, per-site and total counts as in Chromium.
inline constexpr size_t kMaxCookieBytes     = 4096;
inline constexpr size_t kMaxCookieAttrBytes = 1024;
inline constexpr size_t kMaxCookiesPerSite  = 180;
inline constexpr size_t kKeepCookiesPerSite = 150;
inline constexpr size_t kMaxCookiesTotal    = 3300;
inline constexpr size_t kKeepCookiesTotal   = 3000;
[[maybe_unused]] inline constexpr size_t kMaxCookieRowBytes  = 4u * (kMaxCookieBytes + kMaxCookieAttrBytes);

inline constexpr const char* kAcceptEncodingHeader = "zstd, br, gzip, deflate";

std::string resolve_h2_priority_header(const Url& url, bool xhr, HttpPriority hint) {
    switch (hint) {
    case HttpPriority::Urgent: return "u=0";
    case HttpPriority::High:   return "u=1";
    case HttpPriority::Low:    return "u=4, i";
    case HttpPriority::Idle:   return "u=6, i";
    case HttpPriority::Normal:
    default:
        break;
    }
    if (xhr) return "u=3";
    std::string_view p = url.path;
    auto ends = [&](std::string_view ext) {
        return p.size() >= ext.size() && ascii_ieq(p.substr(p.size() - ext.size()), ext);
    };
    if (ends(".css")) return "u=0";
    if (ends(".js") || ends(".mjs") || ends(".woff2") || ends(".woff") ||
        ends(".ttf") || ends(".otf") || ends(".eot")) return "u=1";
    if (ends(".png") || ends(".jpg") || ends(".jpeg") || ends(".gif") ||
        ends(".webp") || ends(".avif") || ends(".jxl") || ends(".svg") ||
        ends(".ico") || ends(".bmp")) return "u=4, i";
    if (ends(".html") || ends(".htm") || p.empty() || p.back() == '/') return "u=0";
    size_t slash = p.rfind('/');
    size_t dot = p.rfind('.');
    if (dot == std::string_view::npos || (slash != std::string_view::npos && dot < slash)) {
        return "u=0";
    }
    return "u=3";
}

struct CacheAnalysis {
    bool cacheable = false;
    int64_t expires_epoch = -1;
    int64_t swr_until_epoch = 0;
    bool must_revalidate = false;
    bool no_cache = false;
    bool immutable = false;
};

bool response_has_validators(const HttpResponse& r) {
    auto et = r.headers.find("etag");
    if (et != r.headers.end() && !et->second.empty()) return true;
    auto lm = r.headers.find("last-modified");
    if (lm != r.headers.end() && !lm->second.empty()) return true;
    return false;
}

CacheAnalysis analyze_cache_headers(const HttpResponse& r, int64_t now) {
    CacheAnalysis ca;
    const size_t ram_budget = active_memory_profile().http_ram_cache_bytes;
    const size_t max_single = std::min<size_t>(8u << 20, std::max<size_t>(1u << 20, ram_budget / 2u));
    const bool redirect = is_redirect_status(r.status) && r.error.empty();
    ca.cacheable = (r.ok() || redirect) && r.body.size() < max_single;
    if (!ca.cacheable) return ca;

    // RFC 9111 §4.1: a response with Vary: * MUST NOT be served from cache.
    if (auto vy = r.headers.find("vary"); vy != r.headers.end() && vary_contains_wildcard(vy->second)) {
        ca.cacheable = false;
        return ca;
    }

    // RFC 9111 §5.1: subtract Age header from freshness lifetime
    int64_t age_sec = 0;
    if (auto ag = r.headers.find("age"); ag != r.headers.end()) {
        int64_t a = 0;
        if (parse_i64(ag->second, a) && a > 0) age_sec = a;
    }

    bool has_max_age = false;
    int64_t raw_expires_epoch = -1;
    int64_t swr_sec = 0;

    auto cc = r.headers.find("cache-control");
    if (cc != r.headers.end()) {
        std::string_view val = cc->second;
        size_t pos = 0;
        while (pos < val.size()) {
            size_t comma = val.find(',', pos);
            if (comma == std::string_view::npos) comma = val.size();
            std::string_view dir = trim_view(val.substr(pos, comma - pos));
            pos = comma + 1;
            if (dir.empty()) continue;

            size_t eq = dir.find('=');
            std::string_view k = trim_view(eq == std::string_view::npos ? dir : dir.substr(0, eq));
            std::string_view v = (eq == std::string_view::npos) ? std::string_view{} : trim_view(dir.substr(eq + 1));
            if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);

            if (ascii_ieq(k, "no-store")) {
                ca.cacheable = false;
                return ca;
            } else if (ascii_ieq(k, "private")) {
                // RFC 9111 §5.2.2.7: browser is a private cache; private responses ARE cacheable.
            } else if (ascii_ieq(k, "no-cache")) {
                ca.no_cache = true;
                ca.must_revalidate = true;
            } else if (ascii_ieq(k, "must-revalidate")) {
                ca.must_revalidate = true;
            } else if (ascii_ieq(k, "immutable")) {
                ca.immutable = true;
            } else if (ascii_ieq(k, "max-age") && !v.empty()) {
                int64_t ma = 0;
                if (parse_i64(v, ma)) {
                    has_max_age = true;
                    const int64_t rem = ma - age_sec;
                    raw_expires_epoch = (rem > INT64_MAX - now) ? INT64_MAX : (now + rem);
                    ca.expires_epoch = (rem <= 0) ? -1 : raw_expires_epoch;
                }
            } else if (ascii_ieq(k, "stale-while-revalidate") && !v.empty()) {
                int64_t s = 0;
                if (parse_i64(v, s) && s > 0) swr_sec = s;
            }
        }
    }

    if (redirect && !has_max_age && r.headers.find("expires") == r.headers.end()) {
        ca.cacheable = false; // redirects are kept only with explicit freshness
        return ca;
    }

    int64_t date_ep = 0;
    bool has_date = false;
    if (auto dt = r.headers.find("date"); dt != r.headers.end()) {
        has_date = parse_http_date(dt->second, date_ep);
    }

    if (!has_max_age) {
        auto exp = r.headers.find("expires");
        if (exp != r.headers.end()) {
            int64_t ep = 0;
            if (parse_http_date(exp->second, ep)) {
                const int64_t ref = has_date ? date_ep : now;
                const int64_t rem = (ep - ref) - age_sec;
                raw_expires_epoch = (rem > INT64_MAX - now) ? INT64_MAX : (now + rem);
                ca.expires_epoch = (rem <= 0) ? -1 : raw_expires_epoch;
            } else {
                ca.expires_epoch = -1;
            }
        } else {
            // RFC 9111 §4.2.2 heuristic freshness: (Date - Last-Modified) / 10
            auto lm = r.headers.find("last-modified");
            if (lm != r.headers.end()) {
                int64_t lm_ep = 0;
                if (parse_http_date(lm->second, lm_ep)) {
                    const int64_t ref = has_date ? date_ep : now;
                    if (ref > lm_ep) {
                        int64_t heur = std::min<int64_t>((ref - lm_ep) / 10, 7LL * 86400LL) - age_sec;
                        if (heur > 0) {
                            raw_expires_epoch = (heur > INT64_MAX - now) ? INT64_MAX : (now + heur);
                            ca.expires_epoch = raw_expires_epoch;
                        }
                    }
                }
            }
        }
    }

    if (swr_sec > 0 && !ca.no_cache && !ca.must_revalidate) {
        const int64_t base = (raw_expires_epoch > 0) ? raw_expires_epoch : now;
        const int64_t swr_end = (swr_sec > INT64_MAX - base) ? INT64_MAX : (base + swr_sec);
        if (swr_end > now) {
            ca.swr_until_epoch = swr_end;
        }
    }
    return ca;
}

// Returns true when a cached or in-flight response stored under the opposite xhr flag
// (e.g. <link rel="modulepreload"> / <script> vs fetch()) can be safely reused without
// violating Vary or HTML-vs-JSON Accept content negotiation.
bool is_xhr_cache_shareable(const HttpResponse& resp, bool req_xhr) {
    if (!resp.ok()) return false;
    if (auto vy = resp.headers.find("vary"); vy != resp.headers.end() && !vy->second.empty()) {
        std::string_view val = vy->second;
        size_t pos = 0;
        while (pos < val.size()) {
            size_t comma = val.find(',', pos);
            if (comma == std::string_view::npos) comma = val.size();
            std::string tok = ascii_lower(trim_view(val.substr(pos, comma - pos)));
            pos = comma + 1;
            if (tok == "*" || tok == "accept" || tok == "cookie" || tok == "origin" ||
                tok == "sec-fetch-mode" || tok == "sec-fetch-dest" || tok == "sec-fetch-site") {
                return false;
            }
        }
    }
    std::string ct = ascii_lower(trim_view(resp.content_type));
    if (size_t semi = ct.find(';'); semi != std::string::npos) {
        ct = ascii_lower(trim_view(std::string_view(ct).substr(0, semi)));
    }
    if (ct == "application/javascript" || ct == "text/javascript" ||
        ct == "application/x-javascript" || ct == "text/x-javascript" ||
        ct == "application/ecmascript" || ct == "text/ecmascript" ||
        ct == "text/css" || ct == "application/wasm" ||
        ct == "application/octet-stream" ||
        ascii_istarts_with(ct, "font/") || ascii_istarts_with(ct, "application/font") ||
        ascii_istarts_with(ct, "image/") || ascii_istarts_with(ct, "audio/") ||
        ascii_istarts_with(ct, "video/")) {
        return true;
    }
    if (req_xhr && (ct == "text/html" || ct == "application/xhtml+xml")) return false;
    if (!req_xhr && (ct == "application/json" || ct.ends_with("+json"))) return false;
    return !ct.empty();
}

#ifndef BRWSR_KRNL
thread_local int64_t g_active_request_deadline_ms = 0;
#else
int64_t g_active_request_deadline_ms = 0;
#endif

struct ScopedRequestDeadline {
    int64_t prev = 0;
    explicit ScopedRequestDeadline(int64_t deadline_ms) {
        prev = g_active_request_deadline_ms;
        if (g_active_request_deadline_ms == 0 || (deadline_ms > 0 && deadline_ms < g_active_request_deadline_ms)) {
            g_active_request_deadline_ms = deadline_ms;
        }
    }
    ~ScopedRequestDeadline() {
        g_active_request_deadline_ms = prev;
    }
};

// Where the exchange of this thread notes its steps, if somebody wants them
#ifndef BRWSR_KRNL
thread_local FetchSteps* g_steps = nullptr;
#else
FetchSteps* g_steps = nullptr;
#endif

struct NotedSteps {
    FetchSteps* const prev = g_steps;
    explicit NotedSteps(FetchSteps& steps) { g_steps = &steps; }
    ~NotedSteps() { g_steps = prev; }
    NotedSteps(const NotedSteps&) = delete;
    NotedSteps& operator=(const NotedSteps&) = delete;
};

void note_step(double FetchSteps::* step) {
    if (g_steps) g_steps->*step = steady_ms();
}

// Single-stream HTTP/2 connection state (used under BRWSR_KRNL fallback).
struct H2ConnState {
    static constexpr uint32_t kMaxStreamId = 0x7FFFFFFFu;
    uint32_t next_stream_id = 1u;
    uint32_t pending_window_conn = 0;
    uint32_t peer_max_frame_size = 16384u;
    int64_t  conn_send_window = 65535;
    uint32_t peer_initial_window_size = 65535u;
    bool preface_sent = false;
    HpackCodec enc;
    HpackCodec dec{65536u};
};

#ifdef BRWSR_KRNL
bool read_exact_h2(const H2ReadFn& read_fn, uint8_t* dst, size_t n) {
    size_t got = 0;
    while (got < n) {
        ssize_t r = read_fn(dst + got, n - got);
        if (r <= 0) return false;
        got += static_cast<size_t>(r);
    }
    return true;
}

H2ExchangeResult h2_perform_stream(H2ConnState& conn,
                                   const H2HeaderList& req_headers,
                                   const uint8_t* req_body, size_t req_body_len,
                                   const H2ReadFn& read_fn, const H2WriteFn& write_fn,
                                   bool& out_can_reuse) {
    out_can_reuse = false;
    H2ExchangeResult res;
    if (!read_fn || !write_fn) {
        res.error = "Invalid HTTP/2 transport";
        return res;
    }

    const uint32_t sid = conn.next_stream_id;
    if (sid > H2ConnState::kMaxStreamId - 2u) {
        res.error = "HTTP/2 stream ID exhausted";
        return res;
    }
    conn.next_stream_id += 2u;

    // Coalesce preface + SETTINGS + WINDOW_UPDATE + HEADERS into 1 write
    std::vector<uint8_t> init_wire;
    init_wire.reserve(256);
    if (!conn.preface_sent) {
        init_wire.insert(init_wire.end(), kHttp2ClientPreface.begin(), kHttp2ClientPreface.end());
        H2Frame cli_settings;
        cli_settings.type = H2FrameType::Settings;
        cli_settings.payload.resize(30);
        abi::wr_be16(cli_settings.payload.data() + 0,  0x0001u); abi::wr_be32(cli_settings.payload.data() + 2,  65536u);
        abi::wr_be16(cli_settings.payload.data() + 6,  0x0002u); abi::wr_be32(cli_settings.payload.data() + 8,  0u);
        abi::wr_be16(cli_settings.payload.data() + 12, 0x0004u); abi::wr_be32(cli_settings.payload.data() + 14, 2097152u);
        abi::wr_be16(cli_settings.payload.data() + 18, 0x0005u); abi::wr_be32(cli_settings.payload.data() + 20, 65536u);
        abi::wr_be16(cli_settings.payload.data() + 24, 0x0009u); abi::wr_be32(cli_settings.payload.data() + 26, 1u);
        auto sf = h2_encode_frame(cli_settings);
        init_wire.insert(init_wire.end(), sf.begin(), sf.end());

        H2Frame cwu;
        cwu.type = H2FrameType::WindowUpdate;
        cwu.stream_id = 0;
        cwu.payload.resize(4);
        abi::wr_be32(cwu.payload.data(), 4194304u - 65535u);
        auto cwuf = h2_encode_frame(cwu);
        init_wire.insert(init_wire.end(), cwuf.begin(), cwuf.end());
        conn.preface_sent = true;
    }

    H2Frame hdr_frame;
    hdr_frame.type = H2FrameType::Headers;
    hdr_frame.stream_id = sid;
    hdr_frame.flags = h2_flags::kEndHeaders | (req_body_len == 0 ? h2_flags::kEndStream : 0);
    conn.enc.encode(req_headers, hdr_frame.payload);
    auto hf = h2_encode_frame(hdr_frame);
    init_wire.insert(init_wire.end(), hf.begin(), hf.end());

    size_t body_off = 0;
    int64_t stream_send_window = static_cast<int64_t>(conn.peer_initial_window_size);
    while (req_body && body_off < req_body_len && conn.conn_send_window > 0 && stream_send_window > 0) {
        size_t chunk = std::min<size_t>(
            req_body_len - body_off,
            std::min<size_t>(conn.peer_max_frame_size,
                             static_cast<size_t>(std::min(conn.conn_send_window, stream_send_window))));
        H2Frame df;
        df.type = H2FrameType::Data;
        df.stream_id = sid;
        df.flags = (body_off + chunk == req_body_len) ? h2_flags::kEndStream : 0;
        df.payload.assign(req_body + body_off, req_body + body_off + chunk);
        auto enc_df = h2_encode_frame(df);
        init_wire.insert(init_wire.end(), enc_df.begin(), enc_df.end());
        body_off += chunk;
        conn.conn_send_window -= static_cast<int64_t>(chunk);
        stream_send_window -= static_cast<int64_t>(chunk);
    }

    if (!write_fn(init_wire.data(), init_wire.size())) {
        res.error = "Failed to send HTTP/2 request";
        return res;
    }

    std::vector<uint8_t> hdr_block;
    bool stream_ended = false;
    bool saw_goaway = false;
    uint32_t pending_window_stream = 0;

    while (!stream_ended) {
        uint8_t fh[9];
        if (!read_exact_h2(read_fn, fh, 9)) {
            if (res.status == 0) res.error = "Unexpected EOF in HTTP/2 stream";
            break;
        }
        const uint32_t plen = (static_cast<uint32_t>(fh[0]) << 16) |
                              (static_cast<uint32_t>(fh[1]) << 8) |
                              static_cast<uint32_t>(fh[2]);
        if (plen > (16u << 20)) { res.error = "HTTP/2 frame too large"; break; }
        H2Frame f;
        f.type = static_cast<H2FrameType>(fh[3]);
        f.flags = fh[4];
        f.stream_id = abi::rd_be32(fh + 5) & 0x7FFFFFFFu;
        f.payload.resize(plen);
        if (plen > 0 && !read_exact_h2(read_fn, f.payload.data(), plen)) {
            res.error = "Truncated HTTP/2 frame payload";
            break;
        }

        if (f.type == H2FrameType::Settings) {
            if ((f.flags & h2_flags::kAck) == 0) {
                for (size_t off = 0; off + 6 <= f.payload.size(); off += 6) {
                    uint16_t set_id = abi::rd_be16(f.payload.data() + off);
                    uint32_t sval = abi::rd_be32(f.payload.data() + off + 2);
                    if (set_id == 0x0001u) conn.enc.set_max_table_size(std::min<size_t>(sval, 65536u));
                    else if (set_id == 0x0004u) {
                        stream_send_window += static_cast<int64_t>(sval) - static_cast<int64_t>(conn.peer_initial_window_size);
                        conn.peer_initial_window_size = sval;
                    } else if (set_id == 0x0005u && sval >= 16384u) {
                        conn.peer_max_frame_size = std::min<uint32_t>(sval, 65536u);
                    }
                }
                H2Frame ack;
                ack.type = H2FrameType::Settings;
                ack.flags = h2_flags::kAck;
                auto af = h2_encode_frame(ack);
                if (!write_fn(af.data(), af.size())) { saw_goaway = true; break; }
            }
        } else if (f.type == H2FrameType::WindowUpdate && f.payload.size() == 4) {
            uint32_t inc = abi::rd_be32(f.payload.data()) & 0x7FFFFFFFu;
            if (f.stream_id == 0) conn.conn_send_window += inc;
            else if (f.stream_id == sid) stream_send_window += inc;
            while (req_body && body_off < req_body_len && conn.conn_send_window > 0 && stream_send_window > 0) {
                size_t chunk = std::min<size_t>(
                    req_body_len - body_off,
                    std::min<size_t>(conn.peer_max_frame_size,
                                     static_cast<size_t>(std::min(conn.conn_send_window, stream_send_window))));
                H2Frame df;
                df.type = H2FrameType::Data;
                df.stream_id = sid;
                df.flags = (body_off + chunk == req_body_len) ? h2_flags::kEndStream : 0;
                df.payload.assign(req_body + body_off, req_body + body_off + chunk);
                auto enc_df = h2_encode_frame(df);
                if (!write_fn(enc_df.data(), enc_df.size())) { saw_goaway = true; break; }
                body_off += chunk;
                conn.conn_send_window -= static_cast<int64_t>(chunk);
                stream_send_window -= static_cast<int64_t>(chunk);
            }
        } else if (f.type == H2FrameType::Ping) {
            if ((f.flags & h2_flags::kAck) == 0 && f.payload.size() == 8) {
                H2Frame pong = f;
                pong.flags = h2_flags::kAck;
                auto pf = h2_encode_frame(pong);
                if (!write_fn(pf.data(), pf.size())) { saw_goaway = true; break; }
            }
        } else if (f.type == H2FrameType::GoAway) {
            saw_goaway = true;
            if (res.status == 0) res.error = "HTTP/2 GOAWAY";
            break;
        } else if (f.stream_id == sid) {
            if (f.type == H2FrameType::RstStream) {
                res.error = "HTTP/2 RST_STREAM";
                break;
            } else if (f.type == H2FrameType::Headers || f.type == H2FrameType::Continuation) {
                size_t start = 0;
                size_t end = f.payload.size();
                if (f.type == H2FrameType::Headers) {
                    uint8_t pad = 0;
                    if (f.flags & h2_flags::kPadded) { if (start < end) pad = f.payload[start++]; }
                    if (f.flags & h2_flags::kPriority) { start = (start + 5 <= end) ? (start + 5) : end; }
                    if (pad <= end - start) end -= pad; else end = start;
                }
                if (start < end) {
                    hdr_block.insert(hdr_block.end(),
                                     f.payload.begin() + static_cast<ptrdiff_t>(start),
                                     f.payload.begin() + static_cast<ptrdiff_t>(end));
                }
                if (f.flags & h2_flags::kEndHeaders) {
                    H2HeaderList decoded;
                    if (!conn.dec.decode(hdr_block.data(), hdr_block.size(), decoded)) {
                        res.error = "HPACK decode failed";
                        break;
                    }
                    if (res.status >= 100 && res.status < 200) {
                        res.status = 0;
                        res.headers.clear();
                    }
                    for (auto& kv : decoded) {
                        if (kv.first == ":status") res.status = std::atoi(kv.second.c_str());
                        else res.headers.push_back(std::move(kv));
                    }
                    hdr_block.clear();
                }
                if (f.flags & h2_flags::kEndStream) stream_ended = true;
            } else if (f.type == H2FrameType::Data) {
                size_t start = 0;
                size_t end = f.payload.size();
                if (f.flags & h2_flags::kPadded) {
                    uint8_t pad = (start < end) ? f.payload[start++] : 0;
                    if (pad <= end - start) end -= pad; else end = start;
                }
                if (start < end) {
                    res.body.insert(res.body.end(),
                                    f.payload.begin() + static_cast<ptrdiff_t>(start),
                                    f.payload.begin() + static_cast<ptrdiff_t>(end));
                }
                if (plen > 0) {
                    conn.pending_window_conn += plen;
                    pending_window_stream += plen;
                    if (conn.pending_window_conn >= 262144u) {
                        H2Frame wu;
                        wu.type = H2FrameType::WindowUpdate;
                        wu.stream_id = 0;
                        wu.payload.resize(4);
                        abi::wr_be32(wu.payload.data(), conn.pending_window_conn);
                        auto w0 = h2_encode_frame(wu);
                        if (!write_fn(w0.data(), w0.size())) { saw_goaway = true; break; }
                        conn.pending_window_conn = 0;
                    }
                    if (pending_window_stream >= 262144u && (f.flags & h2_flags::kEndStream) == 0) {
                        H2Frame wu;
                        wu.type = H2FrameType::WindowUpdate;
                        wu.stream_id = sid;
                        wu.payload.resize(4);
                        abi::wr_be32(wu.payload.data(), pending_window_stream);
                        auto w1 = h2_encode_frame(wu);
                        if (!write_fn(w1.data(), w1.size())) { saw_goaway = true; break; }
                        pending_window_stream = 0;
                    }
                }
                if (f.flags & h2_flags::kEndStream) stream_ended = true;
            }
        } else if (f.type == H2FrameType::Headers || f.type == H2FrameType::Continuation || f.type == H2FrameType::PushPromise) {
            saw_goaway = true;
        }
    }

    out_can_reuse = stream_ended && res.error.empty() && !saw_goaway &&
                    hdr_block.empty() && conn.next_stream_id <= H2ConnState::kMaxStreamId - 2u;
    return res;
}
#endif // BRWSR_KRNL

void set_sock_timeout_ms(int fd, int ms) {
    if (fd >= 0) sockets::set_timeout(fd, ms < 1 ? 1 : ms);
}

#ifndef BRWSR_KRNL
void set_tcp_nodelay(int fd) {
#if defined(TCP_NODELAY)
    if (fd >= 0) {
        int one = 1;
        sockets::set_option(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    }
#else
    (void)fd;
#endif
}
#endif

#ifndef BRWSR_KRNL
// Thread-safe TTL LRU DNS Cache (60 s TTL, max 512 hosts, safe under -fno-threadsafe-statics)
struct DnsCache {
    static constexpr size_t  kMaxHosts = 512;
    static constexpr int64_t kTtlMs    = 60000;

    struct CachedAddr {
        int family = 0;
        int socktype = 0;
        int protocol = 0;
        struct sockaddr_storage addr{};
        socklen_t addrlen = 0;
    };
    struct Entry {
        std::vector<CachedAddr> addrs;
        int64_t expires_ms = 0;
        std::list<std::string>::iterator lru_it;
    };

    std::mutex mu;
    std::list<std::string> lru;
    std::unordered_map<std::string, Entry> map;
    std::unordered_map<std::string, int> winning_family;

    bool lookup(const std::string& lhost, std::vector<CachedAddr>& out) {
        std::lock_guard<std::mutex> lk(mu);
        auto it = map.find(lhost);
        if (it == map.end()) return false;
        if (monotonic_ms() >= it->second.expires_ms) {
            lru.erase(it->second.lru_it);
            map.erase(it);
            return false;
        }
        lru.splice(lru.begin(), lru, it->second.lru_it);
        out = it->second.addrs;
        return !out.empty();
    }

    int get_preferred_family(const std::string& lhost) {
        std::lock_guard<std::mutex> lk(mu);
        auto it = winning_family.find(lhost);
        return (it != winning_family.end()) ? it->second : AF_UNSPEC;
    }

    void record_winning_family(const std::string& lhost, int family) {
        if (lhost.empty() || (family != AF_INET && family != AF_INET6)) return;
        std::lock_guard<std::mutex> lk(mu);
        if (winning_family.size() >= kMaxHosts && winning_family.find(lhost) == winning_family.end()) {
            winning_family.clear();
        }
        winning_family[lhost] = family;
    }

    void put(const std::string& lhost, std::vector<CachedAddr> addrs) {
        if (lhost.empty() || addrs.empty()) return;
        std::lock_guard<std::mutex> lk(mu);
        const int64_t exp = monotonic_ms() + kTtlMs;
        auto it = map.find(lhost);
        if (it != map.end()) {
            it->second.addrs = std::move(addrs);
            it->second.expires_ms = exp;
            lru.splice(lru.begin(), lru, it->second.lru_it);
            return;
        }
        while (map.size() >= kMaxHosts && !lru.empty()) {
            map.erase(lru.back());
            lru.pop_back();
        }
        lru.push_front(lhost);
        map.emplace(lhost, Entry{std::move(addrs), exp, lru.begin()});
    }

    void invalidate(const std::string& lhost) {
        std::lock_guard<std::mutex> lk(mu);
        auto it = map.find(lhost);
        if (it != map.end()) {
            lru.erase(it->second.lru_it);
            map.erase(it);
        }
    }
};

DnsCache g_dns_cache;

// Cancelable singleflight DNS resolver backed by a dedicated lightweight ThreadPool
// (avoids thread-pool starvation deadlock when global_thread_pool() is busy in fetch_batch).
struct DnsQueryState {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    bool ok = false;
    std::vector<DnsCache::CachedAddr> addrs;
};

struct DnsSingleflight {
    std::mutex mu;
    std::unordered_map<std::string, std::shared_ptr<DnsQueryState>> inflight;
};

DnsSingleflight g_dns_inflight;
ThreadPool g_dns_pool;

bool resolve_host_cancelable(const std::string& host, const std::string& lhost, bool cacheable_host,
                             int64_t deadline_ms, const CancelToken& cancel,
                             std::vector<DnsCache::CachedAddr>& out_addrs, bool& out_from_cache,
                             std::string& error) {
    out_from_cache = false;
    if (cacheable_host && g_dns_cache.lookup(lhost, out_addrs)) {
        out_from_cache = true;
        return true;
    }

    std::shared_ptr<DnsQueryState> st;
    bool launch_query = false;
    {
        std::lock_guard<std::mutex> lk(g_dns_inflight.mu);
        auto it = g_dns_inflight.inflight.find(lhost);
        if (it != g_dns_inflight.inflight.end()) {
            st = it->second;
        } else {
            st = std::make_shared<DnsQueryState>();
            g_dns_inflight.inflight.emplace(lhost, st);
            launch_query = true;
        }
    }

    if (launch_query) {
        g_dns_pool.start(8);
        g_dns_pool.submit([host, lhost, cacheable_host, st]() {
            struct addrinfo hints{}, *res = nullptr;
            hints.ai_family = AF_UNSPEC;
            hints.ai_socktype = SOCK_STREAM;
#ifdef AI_ADDRCONFIG
            if (lhost != "localhost") hints.ai_flags = AI_ADDRCONFIG;
#endif
            int rc = ::getaddrinfo(host.c_str(), nullptr, &hints, &res);
#ifdef AI_ADDRCONFIG
            if (rc != 0 && hints.ai_flags != 0) {
                hints.ai_flags = 0;
                rc = ::getaddrinfo(host.c_str(), nullptr, &hints, &res);
            }
#endif
            std::vector<DnsCache::CachedAddr> resolved;
            if (rc == 0 && res) {
                for (struct addrinfo* p = res; p; p = p->ai_next) {
                    if (p->ai_addrlen > sizeof(struct sockaddr_storage)) continue;
                    DnsCache::CachedAddr ca;
                    ca.family = p->ai_family;
                    ca.socktype = p->ai_socktype;
                    ca.protocol = p->ai_protocol;
                    std::memcpy(&ca.addr, p->ai_addr, p->ai_addrlen);
                    ca.addrlen = p->ai_addrlen;
                    resolved.push_back(ca);
                }
                ::freeaddrinfo(res);
                if (cacheable_host && !resolved.empty()) {
                    g_dns_cache.put(lhost, resolved);
                }
            }
            {
                std::lock_guard<std::mutex> lk(st->mu);
                st->addrs = std::move(resolved);
                st->ok = !st->addrs.empty();
                st->done = true;
            }
            {
                std::lock_guard<std::mutex> lk(g_dns_inflight.mu);
                auto it = g_dns_inflight.inflight.find(lhost);
                if (it != g_dns_inflight.inflight.end() && it->second == st) {
                    g_dns_inflight.inflight.erase(it);
                }
            }
            st->cv.notify_all();
        });
    }

    std::unique_lock<std::mutex> lk(st->mu);
    while (!st->done) {
        if (cancel.is_cancelled()) {
            error = "TCP connect cancelled";
            return false;
        }
        const int64_t rem = deadline_ms - monotonic_ms();
        if (rem <= 0) {
            error = "DNS resolution timed out for " + host;
            return false;
        }
        const int64_t slice = std::min<int64_t>(rem, 25);
        st->cv.wait_for(lk, std::chrono::milliseconds(slice), [&]() { return st->done; });
    }
    if (!st->ok || st->addrs.empty()) {
        error = "DNS resolution failed for " + host;
        return false;
    }
    out_addrs = st->addrs;
    return true;
}

// RFC 8305 §4: Interleave IPv6 and IPv4 addresses (remembered winning family first, alternating families).
std::vector<DnsCache::CachedAddr> interleave_happy_eyeballs(const std::vector<DnsCache::CachedAddr>& in,
                                                            int preferred_family = AF_UNSPEC) {
    std::vector<DnsCache::CachedAddr> v6, v4, other;
    for (const auto& a : in) {
        if (a.family == AF_INET6) v6.push_back(a);
        else if (a.family == AF_INET) v4.push_back(a);
        else other.push_back(a);
    }
    std::vector<DnsCache::CachedAddr> out;
    out.reserve(in.size());
    const bool prefer_v4 = (preferred_family == AF_INET);
    const size_t pairs = std::max(v6.size(), v4.size());
    for (size_t i = 0; i < pairs; ++i) {
        if (prefer_v4) {
            if (i < v4.size()) out.push_back(v4[i]);
            if (i < v6.size()) out.push_back(v6[i]);
        } else {
            if (i < v6.size()) out.push_back(v6[i]);
            if (i < v4.size()) out.push_back(v4[i]);
        }
    }
    for (const auto& o : other) out.push_back(o);
    return out;
}
#endif

int connect_tcp(const std::string& host, uint16_t port, std::string& error,
                int timeout_ms = 5000, const CancelToken& cancel = {}, bool* connect_timeout = nullptr) {
    if (connect_timeout) *connect_timeout = false;
    if (g_steps) *g_steps = {};
    note_step(&FetchSteps::lookup_start);
    if (cancel.is_cancelled()) {
        error = "TCP connect cancelled";
        return -1;
    }
#ifdef BRWSR_KRNL
    const int64_t deadline = monotonic_ms() + (timeout_ms > 0 ? timeout_ms : 5000);
    struct hostent* he = ::gethostbyname(host.c_str());
    if (!he || !he->h_addr_list || !he->h_addr_list[0]) {
        error = "DNS resolution failed for " + host;
        return -1;
    }
    note_step(&FetchSteps::lookup_end), note_step(&FetchSteps::connect_start);
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        error = "TCP socket creation failed";
        return -1;
    }
    struct sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = abi::cpu_to_be16(port);
    std::memcpy(&sa.sin_addr, he->h_addr_list[0], 4);
    // krnl socket timeouts do not bound a blocking connect. Wait in cancellable slices.
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        ::close(fd);
        error = "TCP nonblocking mode unavailable";
        return -1;
    }
    bool connected = ::connect(fd, reinterpret_cast<const struct sockaddr*>(&sa), sizeof(sa)) == 0;
    if (!connected && errno == EINPROGRESS) {
        while (!cancel.is_cancelled()) {
            const int64_t remaining = deadline - monotonic_ms();
            if (remaining <= 0) {
                if (connect_timeout) *connect_timeout = true;
                error = "TCP connect timed out";
                ::close(fd);
                return -1;
            }
            struct pollfd pfd{fd, POLLOUT, 0};
            const int ready = ::poll(&pfd, 1, static_cast<int>(std::min<int64_t>(remaining, 50)));
            if (ready == 0 || (ready < 0 && errno == EINTR)) continue;
            if (ready < 0) break;
            int status = 0;
            socklen_t len = sizeof(status);
            connected = (pfd.revents & POLLOUT) &&
                        ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &status, &len) == 0 && status == 0;
            break;
        }
    }
    if (!connected || ::fcntl(fd, F_SETFL, flags) < 0) {
        ::close(fd);
        error = cancel.is_cancelled() ? "TCP connect cancelled" :
                "TCP connect failed to " + host + ":" + std::to_string(port);
        return -1;
    }
    return fd;
#else
    const int64_t deadline_ms = monotonic_ms() + (timeout_ms > 0 ? timeout_ms : 5000);
    std::vector<DnsCache::CachedAddr> addrs;
    bool from_dns_cache = false;
    const std::string lhost = ascii_lower(host);

    // Fast path for numeric IPv4 / IPv6 literals (skips getaddrinfo + DNS cache)
    {
        struct sockaddr_in sa4{};
        struct sockaddr_in6 sa6{};
        if (::inet_pton(AF_INET, host.c_str(), &sa4.sin_addr) == 1) {
            sa4.sin_family = AF_INET;
            sa4.sin_port = htons(port);
            DnsCache::CachedAddr ca;
            ca.family = AF_INET;
            ca.socktype = SOCK_STREAM;
            ca.protocol = IPPROTO_TCP;
            std::memcpy(&ca.addr, &sa4, sizeof(sa4));
            ca.addrlen = sizeof(sa4);
            addrs.push_back(ca);
        } else if (::inet_pton(AF_INET6, host.c_str(), &sa6.sin6_addr) == 1) {
            sa6.sin6_family = AF_INET6;
            sa6.sin6_port = htons(port);
            DnsCache::CachedAddr ca;
            ca.family = AF_INET6;
            ca.socktype = SOCK_STREAM;
            ca.protocol = IPPROTO_TCP;
            std::memcpy(&ca.addr, &sa6, sizeof(sa6));
            ca.addrlen = sizeof(sa6);
            addrs.push_back(ca);
        }
    }

    const bool cacheable_host = addrs.empty() && lhost != "localhost";
    if (addrs.empty()) {
        if (!resolve_host_cancelable(host, lhost, cacheable_host, deadline_ms, cancel,
                                     addrs, from_dns_cache, error)) {
            return -1;
        }
    }

    note_step(&FetchSteps::lookup_end), note_step(&FetchSteps::connect_start);
    // RFC 8305 Happy Eyeballs: interleave IPv6/IPv4 (winning family first) and race non-blocking
    // connect() sockets in a single poll() loop with 250 ms stagger delay.
    const int pref_family = cacheable_host ? g_dns_cache.get_preferred_family(lhost) : AF_UNSPEC;
    std::vector<DnsCache::CachedAddr> ordered = interleave_happy_eyeballs(addrs, pref_family);
    constexpr int64_t kHappyEyeballsDelayMs = 250;

    struct ActiveAttempt {
        int fd = -1;
        int family = AF_UNSPEC;
    };
    std::vector<ActiveAttempt> active_fds;
    active_fds.reserve(std::min<size_t>(ordered.size(), 8u));
    size_t next_idx = 0;
    int64_t next_launch_ms = monotonic_ms();
    int winner = -1;
    int winner_family = AF_UNSPEC;

    auto launch_next = [&]() {
        while (next_idx < ordered.size()) {
            DnsCache::CachedAddr ca = ordered[next_idx++];
            if (ca.family == AF_INET) {
                reinterpret_cast<struct sockaddr_in*>(&ca.addr)->sin_port = htons(port);
            } else if (ca.family == AF_INET6) {
                reinterpret_cast<struct sockaddr_in6*>(&ca.addr)->sin6_port = htons(port);
            }

            int s = sockets::socket(ca.family, ca.socktype, ca.protocol);
            if (s < 0) continue;

            set_sock_timeout_ms(s, timeout_ms);
            int flags = sockets::get_flags(s);
            if (flags < 0 || !sockets::set_flags(s, flags | sockets::kNonblocking)) {
                sockets::close(s);
                continue;
            }
#if defined(__linux__) && defined(TCP_FASTOPEN_CONNECT)
            {
                int one = 1;
                sockets::set_option(s, IPPROTO_TCP, TCP_FASTOPEN_CONNECT, &one, sizeof(one));
            }
#endif

            int cr = ::connect(s, reinterpret_cast<const struct sockaddr*>(&ca.addr), ca.addrlen);
            if (cr == 0) {
                winner = s;
                winner_family = ca.family;
                return;
            }
            if (sockets::connect_pending()) {
                active_fds.push_back(ActiveAttempt{s, ca.family});
                next_launch_ms = monotonic_ms() + kHappyEyeballsDelayMs;
                return;
            }
            // Immediate failure (e.g. ENETUNREACH on IPv6-less host): immediately try next address!
            sockets::close(s);
        }
    };

    while (winner < 0 && !cancel.is_cancelled()) {
        const int64_t now = monotonic_ms();
        if (now >= deadline_ms) break;

        if (next_idx < ordered.size() && (active_fds.empty() || now >= next_launch_ms)) {
            launch_next();
            if (winner >= 0) break;
        }

        if (active_fds.empty()) {
            if (next_idx >= ordered.size()) break;
            continue;
        }

        const int64_t now2 = monotonic_ms();
        int64_t rem = deadline_ms - now2;
        if (rem <= 0) break;
        int64_t wait_ms = std::min<int64_t>(rem, 50);
        if (next_idx < ordered.size() && next_launch_ms > now2) {
            wait_ms = std::min<int64_t>(wait_ms, next_launch_ms - now2);
        }
        if (wait_ms < 1) wait_ms = 1;

        std::vector<struct pollfd> pfds(active_fds.size());
        for (size_t i = 0; i < active_fds.size(); ++i) {
            pfds[i].fd = active_fds[i].fd;
            pfds[i].events = POLLOUT;
            pfds[i].revents = 0;
        }

        int pr = sockets::poll(pfds.data(), pfds.size(), static_cast<int>(wait_ms));
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr > 0) {
            for (size_t i = 0; i < active_fds.size(); ++i) {
                if ((pfds[i].revents & (POLLOUT | POLLERR | POLLHUP)) == 0) continue;
                int so_err = 0;
                socklen_t sl = sizeof(so_err);
                if (sockets::get_option(active_fds[i].fd, SOL_SOCKET, SO_ERROR, &so_err, &sl) == 0 && so_err == 0) {
                    winner = active_fds[i].fd;
                    winner_family = active_fds[i].family;
                    active_fds[i].fd = -1;
                    break;
                }
                sockets::close(active_fds[i].fd);
                active_fds[i].fd = -1;
            }
            if (winner >= 0) break;
            active_fds.erase(std::remove_if(active_fds.begin(), active_fds.end(),
                                            [](const ActiveAttempt& a) { return a.fd < 0; }),
                             active_fds.end());
        }
    }

    // Immediately close all losing / in-flight sockets
    for (const auto& a : active_fds) {
        if (a.fd >= 0) sockets::close(a.fd);
    }

    if (winner >= 0) {
        // Keep the HTTP connection nonblocking so reads do not need per-chunk mode changes.
        set_tcp_nodelay(winner);
#if defined(__linux__) && defined(TCP_QUICKACK)
        {
            int one = 1;
            sockets::set_option(winner, IPPROTO_TCP, TCP_QUICKACK, &one, sizeof(one));
        }
#endif
        if (cacheable_host && winner_family != AF_UNSPEC) {
            g_dns_cache.record_winning_family(lhost, winner_family);
        }
        return winner;
    }

    if (from_dns_cache) g_dns_cache.invalidate(lhost);
    error = cancel.is_cancelled()
                ? "TCP connect cancelled"
                : ("TCP connect failed to " + host + ":" + std::to_string(port));
    return -1;
#endif
}

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

ssize_t sock_read_cancelable(int fd, TlsStream* tls, uint8_t* buf, size_t len,
                             const CancelToken& cancel, int timeout_ms,
                             bool* out_cancelled, bool* out_timed_out) {
    if (out_cancelled) *out_cancelled = false;
    if (out_timed_out) *out_timed_out = false;
    if (cancel.is_cancelled()) {
        if (out_cancelled) *out_cancelled = true;
        return -1;
    }
    if (tls) {
        return tls->read_cancelable(buf, len, cancel, timeout_ms, out_cancelled, out_timed_out);
    }
#ifdef BRWSR_KRNL
    (void)timeout_ms;
    return sockets::recv(fd, buf, len, 0);
#else
    const int64_t deadline = monotonic_ms() + (timeout_ms > 0 ? timeout_ms : 10000);
    for (;;) {
        if (cancel.is_cancelled()) {
            if (out_cancelled) *out_cancelled = true;
            return -1;
        }
        int64_t rem = deadline - monotonic_ms();
        if (rem <= 0) {
            if (out_timed_out) *out_timed_out = true;
            return -1;
        }
        int slice = static_cast<int>(std::min<int64_t>(rem, 50));
        auto pfd = sockets::poll_fd(fd, POLLIN);
        int pr = sockets::poll(&pfd, 1, slice);
        if (pr > 0) {
            ssize_t r = sockets::recv(fd, buf, len, 0);
            if (r < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
            return r;
        }
        if (pr < 0 && errno != EINTR) return -1;
    }
#endif
}

// How many bytes the peer has confirmed, nothing where the system does not tell
std::optional<uint64_t> confirmed_bytes(int fd) {
#if defined(__linux__) && defined(TCP_INFO) && !defined(BRWSR_KRNL)
    return [fd](auto info) -> std::optional<uint64_t> {
        if constexpr (requires { info.tcpi_bytes_acked; }) {
            socklen_t len = sizeof(info);
            if (::getsockopt(fd, IPPROTO_TCP, TCP_INFO, &info, &len) == 0 && len >= offsetof(decltype(info), tcpi_bytes_acked) + sizeof(info.tcpi_bytes_acked))
                return info.tcpi_bytes_acked;
        }
        return std::nullopt;
    }(tcp_info{});
#else
    (void)fd;
    return std::nullopt;
#endif
}

ssize_t sock_write_cancelable(int fd, TlsStream* tls, const uint8_t* buf, size_t len,
                              const CancelToken& cancel, int timeout_ms,
                              bool* out_cancelled, bool* out_timed_out) {
    if (out_cancelled) *out_cancelled = false;
    if (out_timed_out) *out_timed_out = false;
    if (cancel.is_cancelled()) {
        if (out_cancelled) *out_cancelled = true;
        return -1;
    }
    if (tls) {
        return tls->write_cancelable(buf, len, cancel, timeout_ms, out_cancelled, out_timed_out);
    }
#ifdef BRWSR_KRNL
    (void)timeout_ms;
    return sockets::send(fd, buf, len, kSendFlags);
#else
    const int64_t deadline = monotonic_ms() + (timeout_ms > 0 ? timeout_ms : 10000);
    for (;;) {
        if (cancel.is_cancelled()) {
            if (out_cancelled) *out_cancelled = true;
            return -1;
        }
        int64_t rem = deadline - monotonic_ms();
        if (rem <= 0) {
            if (out_timed_out) *out_timed_out = true;
            return -1;
        }
        int slice = static_cast<int>(std::min<int64_t>(rem, 50));
        auto pfd = sockets::poll_fd(fd, POLLOUT);
        int pr = sockets::poll(&pfd, 1, slice);
        if (pr > 0) {
            ssize_t w = sockets::send(fd, buf, len, kSendFlags);
            if (w < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
            return w;
        }
        if (pr < 0 && errno != EINTR) return -1;
    }
#endif
}

void lru_touch(std::list<std::string>& lru, std::list<std::string>::iterator& it) {
#ifndef BRWSR_KRNL
    lru.splice(lru.begin(), lru, it);
#else
    if (it != lru.begin()) {
        std::string k = std::move(*it);
        lru.erase(it);
        lru.push_front(std::move(k));
        it = lru.begin();
    }
#endif
}

} // namespace

bool urls_same_site(const Url& a, const Url& b) {
    if (!a.valid || !b.valid) return false;
    if (!ascii_ieq(a.scheme, b.scheme)) return false;
    if (ascii_ieq(a.host, b.host)) return true;
    const std::string site = registrable_domain(a.host);
    return !site.empty() && site == registrable_domain(b.host);
}

// ---------------------------------------------------------------------------
// Connection Pool: Multiplexed H2Sessions + HTTP/1.1 Keep-Alive + H3 Backoff
// ---------------------------------------------------------------------------

struct HttpClient::ConnPool {
    struct Entry {
        std::string origin_key;
        int fd = -1;
        std::unique_ptr<TlsStream> tls;
        std::unique_ptr<H2ConnState> h2;
        int64_t last_used_ms = 0;
    };

    static constexpr size_t  kMaxTotal      = 24;
    static constexpr size_t  kMaxPerOrigin  = 8;
    static constexpr size_t  kMaxH2Sessions = 24;
    static constexpr int64_t kIdleTtlMs     = 60000;
    static constexpr int64_t kFailTtlMs     = 15000;
    static constexpr int64_t kNonH2TtlMs    = 120000;
    static constexpr int64_t kH3BackoffMs   = 300000; // 5 min back-off on failed UDP/QUIC

    std::vector<Entry> conns;
    std::unordered_map<std::string, int64_t> failed_origins;
    std::unordered_set<std::string> known_good_origins;
    std::unordered_map<std::string, int64_t> h3_backoff_origins;
#ifndef BRWSR_KRNL
    std::unordered_map<std::string, std::vector<std::shared_ptr<H2Session>>> h2_sessions;
    std::unordered_set<std::string> connecting_h2_origins;
    std::unordered_map<std::string, int64_t> non_h2_origins;
    int64_t last_h2_sweep_ms = 0;
    std::mutex mu;
    std::condition_variable conn_cv;
#endif

    static bool is_local_host(std::string_view host) {
        return ascii_ieq(host, "localhost") || host == "127.0.0.1" || host == "::1" || host == "0.0.0.0";
    }

    static void close_entry(Entry& e) {
        if (e.fd >= 0) set_sock_timeout_ms(e.fd, 100);
        if (e.tls) { e.tls->close(); e.tls.reset(); }
        e.h2.reset();
        if (e.fd >= 0) { sockets::close(e.fd); e.fd = -1; }
    }

    ~ConnPool() {
#ifndef BRWSR_KRNL
        std::vector<std::shared_ptr<H2Session>> to_shut;
        std::vector<Entry> to_close;
        {
            std::lock_guard<std::mutex> lk(mu);
            for (auto& kv : h2_sessions) {
                for (auto& s : kv.second) to_shut.push_back(std::move(s));
            }
            h2_sessions.clear();
            to_close.swap(conns);
        }
        for (auto& s : to_shut) {
            if (s) s->shutdown();
        }
        for (auto& e : to_close) close_entry(e);
#else
        for (auto& e : conns) close_entry(e);
        conns.clear();
#endif
    }

    bool is_recently_failed(const std::string& origin) {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(mu);
#endif
        auto it = failed_origins.find(origin);
        if (it == failed_origins.end()) return false;
        if (monotonic_ms() >= it->second) {
            failed_origins.erase(it);
            return false;
        }
        return true;
    }

    void mark_succeeded(const std::string& origin) {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(mu);
#endif
        failed_origins.erase(origin);
        if (known_good_origins.size() > 512) known_good_origins.clear();
        known_good_origins.insert(origin);
    }

    void mark_failed(const std::string& origin, std::string_view host) {
        if (is_local_host(host)) return;
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(mu);
#endif
        if (known_good_origins.count(origin)) return;
        if (failed_origins.size() > 256) failed_origins.clear();
        failed_origins[origin] = monotonic_ms() + kFailTtlMs;
    }

    bool is_h3_backed_off(const std::string& origin) {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(mu);
#endif
        auto it = h3_backoff_origins.find(origin);
        if (it == h3_backoff_origins.end()) return false;
        if (monotonic_ms() >= it->second) {
            h3_backoff_origins.erase(it);
            return false;
        }
        return true;
    }

    void mark_h3_failed(const std::string& origin) {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(mu);
#endif
        if (h3_backoff_origins.size() > 256) h3_backoff_origins.clear();
        h3_backoff_origins[origin] = monotonic_ms() + kH3BackoffMs;
    }

    void clear_failed() {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(mu);
#endif
        failed_origins.clear();
        known_good_origins.clear();
        h3_backoff_origins.clear();
#ifndef BRWSR_KRNL
        non_h2_origins.clear();
#endif
    }

#ifndef BRWSR_KRNL
    // Periodically sweep dead H2Session entries across ALL origins so closed sessions
    // don't linger in h2_sessions for origins that are never revisited.
    void sweep_dead_h2_locked(int64_t now, std::vector<std::shared_ptr<H2Session>>& dead_out) {
        if (now - last_h2_sweep_ms < 5000) return;
        last_h2_sweep_ms = now;
        for (auto it = h2_sessions.begin(); it != h2_sessions.end(); ) {
            auto& vec = it->second;
            for (size_t i = 0; i < vec.size(); ) {
                if (!vec[i] || !vec[i]->is_usable()) {
                    if (vec[i]) dead_out.push_back(std::move(vec[i]));
                    vec.erase(vec.begin() + static_cast<ptrdiff_t>(i));
                } else {
                    ++i;
                }
            }
            if (vec.empty()) it = h2_sessions.erase(it);
            else ++it;
        }
        for (auto it = non_h2_origins.begin(); it != non_h2_origins.end(); ) {
            if (now >= it->second) it = non_h2_origins.erase(it);
            else ++it;
        }
        for (auto it = failed_origins.begin(); it != failed_origins.end(); ) {
            if (now >= it->second) it = failed_origins.erase(it);
            else ++it;
        }
    }

    // Look up a live, non-saturated multiplexed H2Session for `origin`.
    // Coalesces concurrent initial TLS+H2 handshakes to the same HTTPS origin so sibling
    // threads immediately multiplex onto the single newly-established H2Session!
    std::shared_ptr<H2Session> acquire_h2_or_lead(const std::string& origin,
                                                  const CancelToken& cancel,
                                                  bool& out_is_leader) {
        out_is_leader = false;
        std::vector<std::shared_ptr<H2Session>> dead_sessions;
        std::shared_ptr<H2Session> result;
        {
            std::unique_lock<std::mutex> lk(mu);
            const int64_t wait_deadline = monotonic_ms() + 2500;
            sweep_dead_h2_locked(monotonic_ms(), dead_sessions);

            for (;;) {
                // Prune dead sessions & pick one with available stream capacity
                auto sit = h2_sessions.find(origin);
                if (sit != h2_sessions.end()) {
                    auto& vec = sit->second;
                    for (size_t i = 0; i < vec.size(); ) {
                        if (!vec[i] || !vec[i]->is_usable()) {
                            if (vec[i]) dead_sessions.push_back(std::move(vec[i]));
                            vec.erase(vec.begin() + static_cast<ptrdiff_t>(i));
                        } else {
                            ++i;
                        }
                    }
                    for (auto& s : vec) {
                        if (s->has_capacity()) {
                            result = s;
                            break;
                        }
                    }
                    if (vec.empty()) h2_sessions.erase(sit);
                    if (result) break;
                }

                // If this origin was recently observed as HTTP/1.1-only, don't serialize connects
                auto nh = non_h2_origins.find(origin);
                if (nh != non_h2_origins.end()) {
                    if (monotonic_ms() < nh->second) break;
                    non_h2_origins.erase(nh);
                }

                // If another thread is already performing TLS+ALPN handshake for this origin, wait briefly
                if (connecting_h2_origins.count(origin) == 0) {
                    connecting_h2_origins.insert(origin);
                    out_is_leader = true;
                    break;
                }

                if (cancel.is_cancelled() || monotonic_ms() >= wait_deadline) {
                    break;
                }
                conn_cv.wait_for(lk, std::chrono::milliseconds(50), [&]() {
                    return connecting_h2_origins.count(origin) == 0 || cancel.is_cancelled();
                });
            }
        }
        // Release dead_sessions outside `mu` so H2Session destructors never run under the pool lock.
        dead_sessions.clear();
        return result;
    }

    bool is_known_non_h2(const std::string& origin) {
        std::lock_guard<std::mutex> lk(mu);
        auto it = non_h2_origins.find(origin);
        if (it == non_h2_origins.end()) return false;
        if (monotonic_ms() >= it->second) {
            non_h2_origins.erase(it);
            return false;
        }
        return true;
    }

    bool has_usable_h2(const std::string& origin) {
        std::lock_guard<std::mutex> lk(mu);
        auto it = h2_sessions.find(origin);
        if (it == h2_sessions.end()) return false;
        for (const auto& s : it->second) {
            if (s && s->is_usable()) return true;
        }
        return false;
    }

    bool has_idle_conn(const std::string& origin) {
        std::lock_guard<std::mutex> lk(mu);
        const int64_t now = monotonic_ms();
        for (const auto& e : conns) {
            if (e.origin_key == origin && e.fd >= 0 && (now - e.last_used_ms) <= kIdleTtlMs) {
                return true;
            }
        }
        return false;
    }

    void register_h2_session(const std::string& origin, std::shared_ptr<H2Session> sess) {
        std::vector<std::shared_ptr<H2Session>> evicted;
        {
            std::lock_guard<std::mutex> lk(mu);
            non_h2_origins.erase(origin);
            if (sess && sess->is_usable()) {
                // Prune unusable sessions first
                size_t total_sessions = 0;
                for (auto it = h2_sessions.begin(); it != h2_sessions.end(); ) {
                    auto& vec = it->second;
                    for (size_t i = 0; i < vec.size(); ) {
                        if (!vec[i] || !vec[i]->is_usable()) {
                            if (vec[i]) evicted.push_back(std::move(vec[i]));
                            vec.erase(vec.begin() + static_cast<ptrdiff_t>(i));
                        } else {
                            ++i;
                        }
                    }
                    total_sessions += vec.size();
                    if (vec.empty()) it = h2_sessions.erase(it);
                    else ++it;
                }
                // Cap total H2Session count at kMaxH2Sessions via LRU eviction of idle sessions
                while (total_sessions >= kMaxH2Sessions) {
                    std::string victim_origin;
                    size_t victim_idx = 0;
                    int64_t oldest_ms = INT64_MAX;
                    bool found_victim = false;
                    for (const auto& kv : h2_sessions) {
                        for (size_t i = 0; i < kv.second.size(); ++i) {
                            const auto& s = kv.second[i];
                            if (s && s.use_count() <= 1 && !s->has_pending_work() && s->last_active_ms() < oldest_ms) {
                                oldest_ms = s->last_active_ms();
                                victim_origin = kv.first;
                                victim_idx = i;
                                found_victim = true;
                            }
                        }
                    }
                    if (!found_victim) break;
                    auto& vec = h2_sessions[victim_origin];
                    evicted.push_back(std::move(vec[victim_idx]));
                    vec.erase(vec.begin() + static_cast<ptrdiff_t>(victim_idx));
                    if (vec.empty()) h2_sessions.erase(victim_origin);
                    --total_sessions;
                }
                h2_sessions[origin].push_back(std::move(sess));
            }
            connecting_h2_origins.erase(origin);
            conn_cv.notify_all();
        }
        // Shut down evicted sessions outside ConnPool::mu!
        for (auto& s : evicted) {
            if (s) s->shutdown();
        }
    }

    void mark_non_h2_and_finish_lead(const std::string& origin, bool is_leader, bool record_non_h2) {
        std::lock_guard<std::mutex> lk(mu);
        if (record_non_h2) {
            if (non_h2_origins.size() > 256) non_h2_origins.clear();
            non_h2_origins[origin] = monotonic_ms() + kNonH2TtlMs;
        }
        if (is_leader) {
            connecting_h2_origins.erase(origin);
            conn_cv.notify_all();
        }
    }
#endif

    bool acquire(const std::string& origin, int& out_fd, std::unique_ptr<TlsStream>& out_tls,
                 std::unique_ptr<H2ConnState>& out_h2) {
#ifndef BRWSR_KRNL
        std::vector<std::shared_ptr<H2Session>> dead_sessions;
        std::vector<Entry> to_close;
        bool found = false;
        for (;;) {
            Entry cand;
            bool has_cand = false;
            {
                std::lock_guard<std::mutex> lk(mu);
                const int64_t now = monotonic_ms();
                sweep_dead_h2_locked(now, dead_sessions);
                for (size_t i = 0; i < conns.size();) {
                    if ((now - conns[i].last_used_ms) > kIdleTtlMs || conns[i].fd < 0) {
                        to_close.push_back(std::move(conns[i]));
                        conns.erase(conns.begin() + static_cast<ptrdiff_t>(i));
                    } else {
                        ++i;
                    }
                }
                for (size_t i = conns.size(); i-- > 0;) {
                    if (conns[i].origin_key != origin) continue;
                    cand = std::move(conns[i]);
                    conns.erase(conns.begin() + static_cast<ptrdiff_t>(i));
                    has_cand = true;
                    break;
                }
            }
            if (!has_cand) break;

            // Run check_idle_alive() / poll() / close_entry() completely OUTSIDE ConnPool::mu!
            bool alive = true;
            if (cand.tls) {
                TlsIdleState st = cand.tls->check_idle_alive();
                if (st == TlsIdleState::Dead || (!cand.h2 && st == TlsIdleState::HasAppData)) {
                    alive = false;
                }
            } else {
                auto pfd = sockets::poll_fd(cand.fd, POLLIN);
                int pr = sockets::poll(&pfd, 1, 0);
                if (pr < 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) ||
                    (pr > 0 && (pfd.revents & POLLIN))) {
                    alive = false;
                }
            }
            if (!alive) {
                to_close.push_back(std::move(cand));
                continue;
            }
            out_fd = cand.fd;
            out_tls = std::move(cand.tls);
            out_h2 = std::move(cand.h2);
            cand.fd = -1;
            found = true;
            break;
        }
        for (auto& e : to_close) close_entry(e);
        dead_sessions.clear();
        return found;
#else
        const int64_t now = monotonic_ms();
        for (size_t i = 0; i < conns.size();) {
            if ((now - conns[i].last_used_ms) > kIdleTtlMs || conns[i].fd < 0) {
                close_entry(conns[i]);
                conns.erase(conns.begin() + static_cast<ptrdiff_t>(i));
            } else {
                ++i;
            }
        }
        for (size_t i = conns.size(); i-- > 0;) {
            if (conns[i].origin_key != origin) continue;
            Entry e = std::move(conns[i]);
            conns.erase(conns.begin() + static_cast<ptrdiff_t>(i));
            out_fd = e.fd;
            out_tls = std::move(e.tls);
            out_h2 = std::move(e.h2);
            e.fd = -1;
            return true;
        }
        return false;
#endif
    }

    void release(const std::string& origin, int fd, std::unique_ptr<TlsStream> tls,
                 std::unique_ptr<H2ConnState> h2 = nullptr) {
        if (fd < 0) {
            if (tls) tls->close();
            return;
        }
        std::vector<Entry> to_close;
        {
#ifndef BRWSR_KRNL
            std::lock_guard<std::mutex> lk(mu);
#endif
            size_t per_origin = 0;
            for (const auto& e : conns) {
                if (e.origin_key == origin) ++per_origin;
            }
            if (per_origin >= kMaxPerOrigin) {
                for (size_t i = 0; i < conns.size(); ++i) {
                    if (conns[i].origin_key == origin) {
                        to_close.push_back(std::move(conns[i]));
                        conns.erase(conns.begin() + static_cast<ptrdiff_t>(i));
                        break;
                    }
                }
            }
            while (conns.size() >= kMaxTotal) {
                to_close.push_back(std::move(conns.front()));
                conns.erase(conns.begin());
            }
            Entry e;
            e.origin_key = origin;
            e.fd = fd;
            e.tls = std::move(tls);
            e.h2 = std::move(h2);
            e.last_used_ms = monotonic_ms();
            conns.push_back(std::move(e));
        }
        for (auto& e : to_close) close_entry(e);
    }
};

// ---------------------------------------------------------------------------
// HTTP-Date Parser
// ---------------------------------------------------------------------------

bool parse_http_date(std::string_view date_str, int64_t& out_epoch) {
    std::string_view s = trim_view(date_str);
    if (s.empty()) return false;

    int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;

    size_t comma = s.find(',');
    if (comma != std::string_view::npos) {
        std::string_view rest = trim_view(s.substr(comma + 1));
        auto toks = split_ws(rest);
        if (toks.size() < 2) return false;

        if (toks[0].find('-') != std::string_view::npos) {
            std::string_view dpart = toks[0];
            size_t d1 = dpart.find('-');
            size_t d2 = (d1 == std::string_view::npos) ? std::string_view::npos : dpart.find('-', d1 + 1);
            if (d1 == std::string_view::npos || d2 == std::string_view::npos) return false;
            if (!parse_int(dpart.substr(0, d1), day)) return false;
            month = parse_month_name(dpart.substr(d1 + 1, d2 - d1 - 1));
            std::string_view ysv = dpart.substr(d2 + 1);
            if (!parse_int(ysv, year)) return false;
            if (ysv.size() == 2) year += (year >= 70) ? 1900 : 2000;
            if (!parse_hms(toks[1], hour, minute, second)) return false;
        } else {
            if (toks.size() < 4) return false;
            if (!parse_int(toks[0], day)) return false;
            month = parse_month_name(toks[1]);
            if (!parse_int(toks[2], year)) return false;
            if (toks[2].size() == 2) year += (year >= 70) ? 1900 : 2000;
            if (!parse_hms(toks[3], hour, minute, second)) return false;
        }
    } else {
        auto toks = split_ws(s);
        if (toks.size() < 5) return false;
        month = parse_month_name(toks[1]);
        if (!parse_int(toks[2], day)) return false;
        if (!parse_hms(toks[3], hour, minute, second)) return false;
        if (!parse_int(toks[4], year)) return false;
    }

    if (year < 1601 || month < 1 || month > 12 || day < 1 || day > 31) return false;
    const int64_t days = days_from_civil(year, static_cast<unsigned>(month), static_cast<unsigned>(day));
    out_epoch = days * 86400LL + static_cast<int64_t>(hour) * 3600LL +
                static_cast<int64_t>(minute) * 60LL + static_cast<int64_t>(second);
    return true;
}

// ---------------------------------------------------------------------------
// HttpClient: Lifecycle, Cancel Token, LRU Cache & Disk Cache (Lock-Free I/O)
// ---------------------------------------------------------------------------

std::string HttpClient::default_cache_dir() {
#ifndef BRWSR_KRNL
#ifdef _WIN32
    if (const char* local = std::getenv("LOCALAPPDATA"); local && *local)
        return std::string(local) + "/" BRWSR_NAME "/cache/http";
#endif
    if (const char* xdg = std::getenv("XDG_CACHE_HOME"); xdg && xdg[0] != '\0') {
        return std::string(xdg) + "/" BRWSR_NAME "/http";
    }
    if (const char* home = std::getenv("HOME"); home && home[0] != '\0') {
        return std::string(home) + "/.cache/" BRWSR_NAME "/http";
    }
#endif
    return {};
}

void HttpClient::set_cache_dir(std::string dir) {
#ifndef BRWSR_KRNL
    if (!dir.empty()) mkdir_p(dir);
    {
        std::lock_guard<std::mutex> lk(_cache_mu);
        _cache_dir = std::move(dir);
    }
    {
        std::lock_guard<std::mutex> lk(_disk_index_mu);
        _disk_index_loaded = false;
        _disk_cache_keys.clear();
        _disk_index_dir.clear();
    }
#else
    _cache_dir = std::move(dir);
#endif
}

void HttpClient::set_cancel_token(CancelToken token) {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_cancel_mu);
#endif
    _client_cancel = token;
}

void HttpClient::clear_cancel_token() {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_cancel_mu);
#endif
    _client_cancel = CancelToken{};
}

void HttpClient::set_user_agent(std::string ua) {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_ua_mu);
#endif
    _user_agent = std::move(ua);
}

std::string HttpClient::user_agent() const {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_ua_mu);
#endif
    return _user_agent;
}

CancelToken HttpClient::effective_cancel(const CancelToken& per_call) const {
    if (per_call.gen != nullptr) return per_call;
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_cancel_mu);
#endif
    return _client_cancel;
}

void HttpClient::cache_put_locked(const std::string& key, CacheEntry entry) {
    if (!entry.response) return;
    const size_t budget = active_memory_profile().http_ram_cache_bytes;
    entry.approx_bytes = estimate_response_bytes(key, *entry.response);

    auto it = _cache.find(key);
    if (it != _cache.end()) {
        if (_cache_bytes >= it->second.approx_bytes) _cache_bytes -= it->second.approx_bytes;
        else _cache_bytes = 0;
        lru_touch(_cache_lru, it->second.lru_it);
        entry.lru_it = it->second.lru_it;
        it->second = std::move(entry);
        _cache_bytes += it->second.approx_bytes;
    } else {
        if (entry.approx_bytes > budget) return;
        _cache_lru.push_front(key);
        entry.lru_it = _cache_lru.begin();
        const size_t add_b = entry.approx_bytes;
        _cache.emplace(key, std::move(entry));
        _cache_bytes += add_b;
    }

    while (_cache_bytes > budget && _cache_lru.size() > 1) {
        const std::string& victim = _cache_lru.back();
        auto vit = _cache.find(victim);
        if (vit != _cache.end()) {
            if (_cache_bytes >= vit->second.approx_bytes) _cache_bytes -= vit->second.approx_bytes;
            else _cache_bytes = 0;
            _cache.erase(vit);
        }
        _cache_lru.pop_back();
    }
}

void HttpClient::set_h3_probe_enabled(bool enabled) {
#ifndef BRWSR_KRNL
    _enable_h3_probe.store(enabled, std::memory_order_release);
#else
    _enable_h3_probe = enabled;
#endif
}

bool HttpClient::h3_probe_enabled() const {
#ifndef BRWSR_KRNL
    return _enable_h3_probe.load(std::memory_order_acquire);
#else
    return _enable_h3_probe;
#endif
}

HttpHeaderList HttpClient::capture_vary_headers(const Hop& hop, const HttpResponse& resp) {
    HttpHeaderList out;
    auto vy = resp.headers.find("vary");
    if (vy == resp.headers.end() || vy->second.empty()) return out;
    const HttpHeaderList sent = build_request_headers(hop);
    for_each_list_item(vy->second, [&](std::string_view name) {
        auto it = std::find_if(sent.begin(), sent.end(), [&](const auto& kv) { return ascii_ieq(kv.first, name); });
        out.emplace_back(ascii_lower(name), it != sent.end() ? it->second : std::string());
    });
    return out;
}

bool HttpClient::cache_entry_matches_vary(const Hop& hop, const CacheEntry& entry) {
    if (!entry.response) return false;
    auto vy = entry.response->headers.find("vary");
    if (vy == entry.response->headers.end() || vy->second.empty()) return true;
    if (vary_contains_wildcard(vy->second)) return false;

    for (const auto& cur : capture_vary_headers(hop, *entry.response)) {
        auto st = std::find_if(entry.vary_headers.begin(), entry.vary_headers.end(),
                               [&](const auto& kv) { return kv.first == cur.first; });
        if (st != entry.vary_headers.end()) {
            if (st->second != cur.second) return false;
        } else if ((cur.first == "cookie" || cur.first == "origin") && !cur.second.empty()) {
            return false; // disk entries do not record the values they were stored for
        }
    }
    return true;
}

// Responses to requests that withheld cookies must not be mixed up with those made with the full jar.
std::string HttpClient::hop_cache_key(const Hop& hop, bool xhr) {
    std::string key = xhr ? "xhr:" : "";
    if (!hop.credentials || !hop.same_site) {
        const bool lax = allows_lax_cookies(hop);
        const std::string sent = hop.credentials ? build_cookie_header(hop.url, false, hop.same_site, lax) : std::string();
        if (sent != build_cookie_header(hop.url)) key += sent.empty() ? "anon:" : (lax ? "lax:" : "cross:");
    }
    return key + hop.url.str(false);
}

// Looks in RAM, then on disk, under the key of `hop` and under that of the other `xhr` flavour.
// Fresh includes stale-while-revalidate hits, whose background refresh is started here.
HttpClient::CacheHit HttpClient::lookup_cache(const Hop& hop, std::string& cache_dir, CacheEntry& out) {
    const bool is_http = is_http_url(hop.url);
    const std::string keys[2] = {hop_cache_key(hop, hop.xhr), hop_cache_key(hop, !hop.xhr)};
    int used = -1;
    auto usable = [&](int k, const CacheEntry& e) {
        return e.response && (k == 0 || is_xhr_cache_shareable(*e.response, hop.xhr));
    };
    {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(_cache_mu);
#endif
        cache_dir = _cache_dir;
        for (int k = 0; k < 2 && used < 0; ++k) {
            auto it = _cache.find(keys[k]);
            if (it == _cache.end() || !usable(k, it->second)) continue;
            lru_touch(_cache_lru, it->second.lru_it);
            out = it->second;
            used = k;
        }
    }
    // Load from disk cache WITHOUT holding _cache_mu!
    for (int k = 0; k < 2 && used < 0 && is_http && !cache_dir.empty(); ++k) {
        CacheEntry disk;
        if (!load_disk_cache(cache_dir, keys[k], disk) || !usable(k, disk)) continue;
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(_cache_mu);
#endif
        cache_put_locked(keys[k], disk);
        out = std::move(disk);
        used = k;
    }
    if (used < 0 || !cache_entry_matches_vary(hop, out)) {
        out = CacheEntry{};
        return CacheHit::Miss;
    }
    const int64_t now = current_epoch_sec();
    if (!out.no_cache && out.expires_epoch > 0 && now < out.expires_epoch) return CacheHit::Fresh;
    if (!out.no_cache && !out.must_revalidate && out.swr_until_epoch > 0 && now < out.swr_until_epoch) {
#ifndef BRWSR_KRNL
        if (is_http) {
            Hop refresh = hop;
            refresh.xhr = used == 0 ? hop.xhr : !hop.xhr;
            trigger_swr_revalidate(refresh, keys[used]);
        }
#endif
        return CacheHit::Fresh;
    }
    return CacheHit::Revalidate;
}

#ifndef BRWSR_KRNL
void HttpClient::ensure_disk_index_locked(const std::string& cache_dir) const {
    if (_disk_index_loaded && _disk_index_dir == cache_dir) return;
    _disk_cache_keys.clear();
    _disk_index_dir = cache_dir;
    _disk_index_loaded = true;
    DIR* dp = ::opendir(cache_dir.c_str());
    if (!dp) return;
    while (struct dirent* de = ::readdir(dp)) {
        std::string_view name(de->d_name);
        if (name.size() > 6 && name.substr(name.size() - 6) == ".cache") {
            _disk_cache_keys.emplace(name.data(), name.size() - 6);
        }
    }
    ::closedir(dp);
}
#endif

bool HttpClient::load_disk_cache(const std::string& cache_dir, const std::string& key, CacheEntry& out) const {
#ifndef BRWSR_KRNL
    if (cache_dir.empty()) return false;
    const std::string hash = sha256_hex(key);
    {
        std::lock_guard<std::mutex> lk(_disk_index_mu);
        ensure_disk_index_locked(cache_dir);
        if (_disk_cache_keys.find(hash) == _disk_cache_keys.end()) return false;
    }

    std::string fpath = cache_dir + "/" + hash + ".cache";
    FILE* fp = std::fopen(fpath.c_str(), "rb");
    if (!fp) {
        std::lock_guard<std::mutex> lk(_disk_index_mu);
        if (_disk_index_loaded && _disk_index_dir == cache_dir) _disk_cache_keys.erase(hash);
        return false;
    }
    std::fseek(fp, 0, SEEK_END);
    long sz = std::ftell(fp);
    std::fseek(fp, 0, SEEK_SET);
    if (sz < 29 || sz > static_cast<long>(16u << 20)) {
        std::fclose(fp);
        return false;
    }
    const size_t file_sz = static_cast<size_t>(sz);

    // Read small initial metadata window (avoids double-allocating multi-MiB bodies);
    // fread() reads the remaining body bytes directly into resp->body!
    std::vector<uint8_t> hdr_buf(std::min<size_t>(file_sz, 4096u));
    size_t hdr_got = std::fread(hdr_buf.data(), 1, hdr_buf.size(), fp);
    if (hdr_got < 29) {
        std::fclose(fp);
        return false;
    }

    // BHC3 has the layout of BHC2 but keeps all response headers, which CORS checks and scripts need
    const bool is_v2 = (std::memcmp(hdr_buf.data(), "BHC3", 4) == 0 || std::memcmp(hdr_buf.data(), "BHC2", 4) == 0);
    const bool is_v1 = (!is_v2 && std::memcmp(hdr_buf.data(), "BHC1", 4) == 0);
    if (!is_v1 && !is_v2) {
        std::fclose(fp);
        return false;
    }

    // Ensure metadata header is completely resident in hdr_buf (handles unusually large header blocks)
    auto ensure_hdr = [&](size_t need_end) -> bool {
        if (need_end <= hdr_got) return true;
        if (need_end > file_sz || need_end > 2u * kMaxResponseHeadBytes) return false;
        const size_t next_sz = std::min<size_t>(file_sz, std::max<size_t>(need_end, hdr_buf.size() * 2u));
        hdr_buf.resize(next_sz);
        size_t more = std::fread(hdr_buf.data() + hdr_got, 1, next_sz - hdr_got, fp);
        hdr_got += more;
        return need_end <= hdr_got;
    };
    auto read_lstr_stream = [&](size_t& pos, std::string& dst) -> bool {
        if (!ensure_hdr(pos + 4)) return false;
        uint32_t slen = 0;
        if (!read_be32(hdr_buf.data(), hdr_got, pos, slen)) return false;
        if (slen > kMaxResponseHeadBytes || !ensure_hdr(pos + slen)) return false;
        dst.assign(reinterpret_cast<const char*>(hdr_buf.data() + pos), slen);
        pos += slen;
        return true;
    };

    size_t pos = 4;
    uint32_t st = 0, hcount = 0;
    uint64_t stored_u = 0, expires_u = 0, swr_u = 0, body_len = 0;
    if (!ensure_hdr(pos + (is_v2 ? 29u : 21u)) ||
        !read_be32(hdr_buf.data(), hdr_got, pos, st) ||
        !read_be64(hdr_buf.data(), hdr_got, pos, stored_u) ||
        !read_be64(hdr_buf.data(), hdr_got, pos, expires_u)) {
        std::fclose(fp);
        return false;
    }
    if (is_v2 && !read_be64(hdr_buf.data(), hdr_got, pos, swr_u)) {
        std::fclose(fp);
        return false;
    }
    if (pos >= hdr_got) {
        std::fclose(fp);
        return false;
    }
    uint8_t flags = hdr_buf[pos++];
    std::string final_url_s, content_type;
    if (!read_lstr_stream(pos, final_url_s) ||
        !read_lstr_stream(pos, content_type) ||
        !ensure_hdr(pos + 4) ||
        !read_be32(hdr_buf.data(), hdr_got, pos, hcount) || hcount > kMaxResponseHeadBytes) {
        std::fclose(fp);
        return false;
    }
    auto resp = std::make_shared<HttpResponse>();
    resp->status = static_cast<int>(st);
    resp->final_url = Url::parse(final_url_s);
    resp->content_type = std::move(content_type);
    for (uint32_t i = 0; i < hcount; ++i) {
        std::string hk, hv;
        if (!read_lstr_stream(pos, hk) || !read_lstr_stream(pos, hv)) {
            std::fclose(fp);
            return false;
        }
        resp->headers[std::move(hk)] = std::move(hv);
    }
    if (auto vy = resp->headers.find("vary"); vy != resp->headers.end() && vary_contains_wildcard(vy->second)) {
        std::fclose(fp);
        return false;
    }
    if (!ensure_hdr(pos + 8) || !read_be64(hdr_buf.data(), hdr_got, pos, body_len) ||
        body_len > static_cast<uint64_t>(file_sz - pos)) {
        std::fclose(fp);
        return false;
    }

    const size_t blen = static_cast<size_t>(body_len);
    resp->body.resize(blen);
    const size_t in_buf = std::min<size_t>(hdr_got - pos, blen);
    if (in_buf > 0) {
        std::memcpy(resp->body.data(), hdr_buf.data() + pos, in_buf);
    }
    if (in_buf < blen) {
        size_t rem_got = std::fread(resp->body.data() + in_buf, 1, blen - in_buf, fp);
        if (rem_got != blen - in_buf) {
            std::fclose(fp);
            return false;
        }
    }
    std::fclose(fp);

    out.response = std::move(resp);
    out.stored_epoch = static_cast<int64_t>(stored_u);
    out.expires_epoch = static_cast<int64_t>(expires_u);
    out.swr_until_epoch = is_v2 ? static_cast<int64_t>(swr_u) : 0;
    out.must_revalidate = (flags & 1u) != 0;
    out.no_cache = is_v2 ? ((flags & 2u) != 0) : out.must_revalidate;
    out.immutable = is_v2 ? ((flags & 4u) != 0) : false;
    return true;
#else
    (void)cache_dir;
    (void)key;
    (void)out;
    return false;
#endif
}

#ifndef BRWSR_KRNL
void HttpClient::disk_writer_loop() {
    for (;;) {
        DiskWriteJob job;
        {
            std::unique_lock<std::mutex> lk(_disk_mu);
            _disk_cv.wait(lk, [this]() { return _disk_stop || !_disk_queue.empty(); });
            if (_disk_stop && _disk_queue.empty()) {
                _disk_writing = false;
                _disk_cv.notify_all();
                return;
            }
            job = std::move(_disk_queue.front());
            _disk_queue.pop_front();
            const size_t jbytes = job.response ? job.response->body.size() : 0;
            _disk_queued_bytes = (_disk_queued_bytes >= jbytes) ? (_disk_queued_bytes - jbytes) : 0;
            _disk_writing = true;
        }

        if (!job.cache_dir.empty() && job.response) {
            const HttpResponse& r = *job.response;
            const size_t disk_budget = active_memory_profile().http_disk_cache_bytes;
            const size_t max_single = std::min<size_t>(8u << 20, std::max<size_t>(1u << 20, disk_budget / 4u));
            if (r.ok() && r.body.size() < max_single) {
                // Serialize ONLY the metadata header (~128-512 bytes) and write r.body directly
                // via two-part atomic write WITHOUT copying r.body into a second buffer!
                std::vector<uint8_t> hdr_buf;
                hdr_buf.reserve(256);
                hdr_buf.insert(hdr_buf.end(), {'B', 'H', 'C', '3'});
                append_be32(hdr_buf, static_cast<uint32_t>(r.status));
                append_be64(hdr_buf, static_cast<uint64_t>(job.stored_epoch));
                append_be64(hdr_buf, static_cast<uint64_t>(job.expires_epoch));
                append_be64(hdr_buf, static_cast<uint64_t>(job.swr_until_epoch));
                uint8_t flags = (job.must_revalidate ? 1u : 0u) |
                                (job.no_cache ? 2u : 0u) |
                                (job.immutable ? 4u : 0u);
                hdr_buf.push_back(flags);
                append_lstr(hdr_buf, r.final_url.str());
                append_lstr(hdr_buf, r.content_type);
                append_be32(hdr_buf, static_cast<uint32_t>(r.headers.size()));
                for (const auto& kv : r.headers) {
                    append_lstr(hdr_buf, kv.first);
                    append_lstr(hdr_buf, kv.second);
                }
                append_be64(hdr_buf, static_cast<uint64_t>(r.body.size()));

                const std::string hash = sha256_hex(job.key);
                std::string fpath = job.cache_dir + "/" + hash + ".cache";
                if (atomic_write_file_parts(fpath, hdr_buf.data(), hdr_buf.size(),
                                            r.body.empty() ? nullptr : r.body.data(), r.body.size(), 0600)) {
                    {
                        std::lock_guard<std::mutex> il(_disk_index_mu);
                        if (_disk_index_loaded && _disk_index_dir == job.cache_dir) {
                            _disk_cache_keys.insert(hash);
                        }
                    }
                    const uint64_t total_sz = hdr_buf.size() + r.body.size();
                    const uint64_t written = _disk_written_since_prune.fetch_add(total_sz, std::memory_order_relaxed) + total_sz;
                    const uint64_t prune_step = std::max<uint64_t>(1u << 20, disk_budget / 8u);
                    if (written >= prune_step) {
                        _disk_written_since_prune.store(0, std::memory_order_relaxed);
                        std::vector<std::string> removed;
                        prune_disk_cache_dir(job.cache_dir, disk_budget, &removed);
                        if (!removed.empty()) {
                            std::lock_guard<std::mutex> il(_disk_index_mu);
                            if (_disk_index_loaded && _disk_index_dir == job.cache_dir) {
                                for (const auto& rh : removed) _disk_cache_keys.erase(rh);
                            }
                        }
                    }
                }
            }
        }

        {
            std::lock_guard<std::mutex> lk(_disk_mu);
            _disk_writing = false;
            if (_disk_queue.empty()) _disk_cv.notify_all();
        }
    }
}
#endif

void HttpClient::flush_disk_cache() {
#ifndef BRWSR_KRNL
    std::unique_lock<std::mutex> lk(_disk_mu);
    _disk_cv.wait(lk, [this]() { return _disk_queue.empty() && !_disk_writing; });
#endif
}

void HttpClient::save_disk_cache(const std::string& cache_dir, const std::string& key, const CacheEntry& entry) {
#ifndef BRWSR_KRNL
    if (cache_dir.empty() || !entry.response) return;
    const HttpResponse& r = *entry.response;
    const size_t disk_budget = active_memory_profile().http_disk_cache_bytes;
    const size_t max_single = std::min<size_t>(8u << 20, std::max<size_t>(1u << 20, disk_budget / 4u));
    if (!r.ok() || r.body.size() >= max_single) return;

    // Skip disk-caching already-stale entries with no ETag/Last-Modified validators.
    const int64_t now = current_epoch_sec();
    const bool already_stale = entry.no_cache || entry.expires_epoch <= 0 || entry.expires_epoch <= now;
    const bool has_swr = entry.swr_until_epoch > now;
    if (already_stale && !has_swr && !response_has_validators(r)) return;

    {
        std::lock_guard<std::mutex> lk(_disk_mu);
        if (_disk_stop) return;
        // Bound pending disk-write backlog so bursts never grow RAM unboundedly
        if (_disk_queue.size() >= 128u || _disk_queued_bytes + r.body.size() > (64u << 20)) {
            return;
        }
        if (!_disk_writer.joinable()) {
            _disk_writer = std::thread([this]() { disk_writer_loop(); });
        }
        _disk_queued_bytes += r.body.size();
        _disk_queue.push_back(DiskWriteJob{
            cache_dir, key, entry.response, entry.stored_epoch, entry.expires_epoch,
            entry.swr_until_epoch, entry.must_revalidate, entry.no_cache, entry.immutable
        });
    }
    _disk_cv.notify_one();
#else
    (void)cache_dir;
    (void)key;
    (void)entry;
#endif
}

void HttpClient::cache_store_response(const Hop& hop, const std::string& key,
                                      const std::string& cdir, std::shared_ptr<const HttpResponse> resp) {
    if (!resp || hop.url.scheme == "about") return;
    const int64_t now = current_epoch_sec();
    const CacheAnalysis ca = analyze_cache_headers(*resp, now);
    if (!ca.cacheable) return;
    const bool is_http = is_http_url(hop.url);
    const bool already_stale = ca.no_cache || ca.expires_epoch <= 0 || ca.expires_epoch <= now;
    const bool has_swr = ca.swr_until_epoch > now;
    if (already_stale && !has_swr && !response_has_validators(*resp)) return;

    CacheEntry entry;
    entry.response = std::move(resp);
    entry.stored_epoch = now;
    entry.expires_epoch = ca.expires_epoch;
    entry.swr_until_epoch = ca.swr_until_epoch;
    entry.must_revalidate = ca.must_revalidate;
    entry.no_cache = ca.no_cache;
    entry.immutable = ca.immutable;
    entry.vary_headers = capture_vary_headers(hop, *entry.response);
    {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(_cache_mu);
#endif
        cache_put_locked(key, entry);
    }
    if (is_http && !cdir.empty()) save_disk_cache(cdir, key, entry);
}

void HttpClient::record_alt_svc(const Url& url, std::string_view alt_svc_hdr) {
    if (!url.valid || (url.scheme != "http" && url.scheme != "https")) return;
    AltSvcEndpoint ep;
    bool ok = parse_alt_svc_h3(alt_svc_hdr, ep);
    std::string origin = url.origin();
    const int64_t now = current_epoch_sec();
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_cache_mu);
#endif
    if (ep.clear || (ok && ep.max_age <= 0)) {
        _alt_svc_h3.erase(origin);
    } else if (ok) {
        if (ep.host.empty()) ep.host = ascii_lower(url.host);
        ep.expires_at = (ep.max_age > INT64_MAX - now) ? INT64_MAX : (now + ep.max_age);
        if (_alt_svc_h3.size() >= 256) {
            for (auto it = _alt_svc_h3.begin(); it != _alt_svc_h3.end(); ) {
                if (it->second.expires_at > 0 && now >= it->second.expires_at) it = _alt_svc_h3.erase(it);
                else ++it;
            }
            if (_alt_svc_h3.size() >= 256) _alt_svc_h3.clear();
        }
        _alt_svc_h3[origin] = std::move(ep);
    }
}

bool HttpClient::get_alt_svc_h3(const Url& url, AltSvcEndpoint& out) const {
    if (!url.valid) return false;
    std::string origin = url.origin();
    const int64_t now = current_epoch_sec();
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_cache_mu);
#endif
    auto it = _alt_svc_h3.find(origin);
    if (it == _alt_svc_h3.end()) return false;
    if (it->second.expires_at > 0 && now >= it->second.expires_at) {
        _alt_svc_h3.erase(it);
        return false;
    }
    out = it->second;
    return true;
}

namespace {

template <class Pred> void drop_headers(HttpHeaderList& headers, Pred pred) {
    headers.erase(std::remove_if(headers.begin(), headers.end(), pred), headers.end());
}

std::shared_ptr<const HttpResponse> failed_response(const Url& url, std::string error) {
    auto resp = std::make_shared<HttpResponse>();
    resp->final_url = url;
    resp->error = std::move(error);
    return resp;
}

HttpHeaderList cache_validators(const HttpResponse& resp) {
    HttpHeaderList out;
    if (auto et = resp.headers.find("etag"); et != resp.headers.end() && !et->second.empty())
        out.emplace_back("If-None-Match", et->second);
    if (auto lm = resp.headers.find("last-modified"); lm != resp.headers.end() && !lm->second.empty())
        out.emplace_back("If-Modified-Since", lm->second);
    return out;
}

// The body as it was sent; a response from the disk tells it by its header, if at all
uint64_t encoded_size_of(const HttpResponse& resp) {
    if (resp.steps) return resp.steps->encoded_size;
    int64_t length = -1;
    if (const auto it = resp.headers.find("content-length"); it != resp.headers.end() && parse_content_length({{"content-length", it->second}}, length) && length >= 0)
        return static_cast<uint64_t>(length);
    return resp.body.size();
}

std::shared_ptr<const HttpResponse> merge_not_modified(const HttpResponse& cached, const HttpResponse& reval) {
    auto merged = std::make_shared<HttpResponse>(cached);
    for (const auto& kv : reval.headers) merged->headers[kv.first] = kv.second;
    if (!reval.content_type.empty()) merged->content_type = reval.content_type;
    if (reval.steps) {
        auto steps = std::make_shared<FetchSteps>(*reval.steps);
        steps->encoded_size = encoded_size_of(cached);
        merged->steps = std::move(steps);
    }
    return merged;
}

bool has_redirect_location(const HttpResponse& resp) {
    auto it = resp.headers.find("location");
    return is_redirect_status(resp.status) && it != resp.headers.end() && !it->second.empty();
}

} // namespace

// The per-request state of the Fetch Standard's main fetch, updated for every URL of the redirect chain.
struct HttpClient::FetchState {
    const HttpClient* client = nullptr;
    RequestPolicy policy;
    HttpHeaderList headers; // as given by the caller
    std::string origin;     // serialized for the Origin header; "null" once a redirect tainted it
    ResponseType tainting = ResponseType::Basic;
    int redirects_left = 0;
    bool follow = true;
    bool redirected = false;
    bool cross_origin = false;
    bool cross_site = false;
    std::string error;
    Hop hop;
    double start = steady_ms(), hop_start = start;
    bool sent = false;          // it got past the checks
    bool timing_hidden = false; // one of the servers did not allow it
    CacheUse cache = CacheUse::None;

    FetchState(const HttpRequest& req, int max_redirects, const HttpClient* http_client = nullptr)
        : client(http_client), policy(req.policy), headers(req.headers), redirects_left(max_redirects),
          follow(max_redirects > 0 && req.policy.redirect != RedirectMode::Manual) {
        origin = policy.origin.empty() || policy.origin.starts_with("http") ? policy.origin : "null";
        hop.url = req.url;
        if (!req.method.empty()) hop.method = req.method;
        for (const char* m : {"DELETE", "GET", "HEAD", "OPTIONS", "POST", "PUT"}) // other methods are case-sensitive
            if (ascii_ieq(hop.method, m)) hop.method = m;
        hop.body = req.body;
        hop.xhr = req.xhr;
        hop.priority = req.priority;
        hop.mode = policy.mode;
        hop.destination = policy.destination;
        if (policy.origin.empty() && req.xhr && policy.mode == RequestMode::Navigate) {
            hop.mode = RequestMode::Cors;
            hop.destination = RequestDestination::Empty;
        }
    }

    bool fail(const char* msg) {
        error = msg;
        return false;
    }

    // Applies the policy to hop.url; false (with `error`) if this URL may not be requested.
    bool enter() {
        if (!hop.url.valid) return fail("Invalid URL");
        // Apply HSTS (RFC 6797) and CSP upgrade-insecure-requests BEFORE Mixed Content / network checks.
        if (hop.url.scheme == "http") {
            if (client && client->hsts_upgrade_url(hop.url)) {
                // upgraded via HSTS
            } else if (policy.csp.policy && policy.csp.policy->upgrade_insecure_requests()) {
                hop.url.scheme = "https";
                if (hop.url.port == 80) hop.url.port = 0;
            }
        }
        const Url& url = hop.url;
        if (is_http_url(url) && is_bad_port(url.effective_port(), url.scheme))
            return fail("Blocked request to restricted port");

        hop.headers = headers;
        if (policy.origin.empty()) {
            if (!policy.referrer.empty()) add_referrer(); // from the session history
            hop.credentials = policy.credentials != CredentialsMode::Omit;
            return true;
        }
        if (url.scheme == "file" && policy.origin != kFileOrigin) return fail("Not allowed to load local resource");
        const bool top_level = policy.mode == RequestMode::Navigate && policy.destination == RequestDestination::Document;
        const Url init_url = Url::parse(policy.origin);
        const Url embedder = Url::parse(policy.embedder);
        if (!top_level && (!is_pna_allowed(init_url, url) || !is_pna_allowed(embedder, url)))
            return fail("Blocked by Private Network Access policy");
        if (!top_level && (is_mixed_content_blocked(init_url, url, policy.destination) || is_mixed_content_blocked(embedder, url, policy.destination)))
            return fail("Blocked active mixed content");

        const bool http = is_http_url(url);
        const bool same_origin = http && url.origin() == policy.origin;
        if (http && policy.mode != RequestMode::Navigate && !(same_origin && tainting == ResponseType::Basic)) {
            if (policy.mode == RequestMode::SameOrigin) return fail("Cross-origin request in same-origin mode");
            if (policy.mode == RequestMode::NoCors && policy.redirect != RedirectMode::Follow)
                return fail("no-cors request with a redirect mode");
            tainting = policy.mode == RequestMode::Cors ? ResponseType::Cors : ResponseType::Opaque;
        }
        hop.credentials = policy.credentials == CredentialsMode::Include ||
                          (policy.credentials == CredentialsMode::SameOrigin && tainting == ResponseType::Basic);
        hop.same_site = policy.site_for_cookies.empty() || urls_same_site(Url::parse(policy.site_for_cookies), url);
        cross_origin = cross_origin || !same_origin;
        cross_site = cross_site || (!same_origin && !urls_same_site(init_url, url));
        hop.fetch_site = cross_site ? "cross-site" : (cross_origin ? "same-site" : "same-origin");

        drop_headers(hop.headers, [](const auto& kv) { return ascii_ieq(kv.first, "origin"); });
        add_referrer();
        if (tainting == ResponseType::Cors) {
            hop.headers.emplace_back("Origin", origin);
        } else if (hop.method != "GET" && hop.method != "HEAD") {
            const bool downgrade = origin.starts_with("https:") && url.scheme != "https";
            hop.headers.emplace_back("Origin", downgrade ? "null" : origin);
        }
        return true;
    }

    // Computes sanitized Referer header per W3C Referrer Policy (default: strict-origin-when-cross-origin).
    void add_referrer() {
        drop_headers(hop.headers, [](const auto& kv) { return ascii_ieq(kv.first, "referer"); });
        std::string ref = compute_referer(policy.referrer, hop.url, policy.referrer_policy);
        if (!ref.empty()) hop.headers.emplace_back("Referer", std::move(ref));
    }

    // Responses are shared, but a document has to know the referrer of its own request
    std::shared_ptr<const HttpResponse> with_referrer(std::shared_ptr<const HttpResponse> resp) const {
        if (policy.mode != RequestMode::Navigate || !resp->error.empty()) return resp;
        std::string ref = compute_referer(policy.referrer, hop.url, policy.referrer_policy);
        if (ref == resp->referrer) return resp;
        auto own = std::make_shared<HttpResponse>(*resp);
        own->referrer = std::move(ref);
        return own;
    }

    bool needs_preflight() const {
        return tainting == ResponseType::Cors && !cors_is_simple_request(hop.method, headers);
    }

    bool cors_ok(const std::unordered_map<std::string, std::string>& response_headers) const {
        return tainting != ResponseType::Cors ||
               cors_check_headers(response_headers, origin, policy.credentials == CredentialsMode::Include);
    }

    // Fetch Standard, TAO check
    void check_timing(const HttpResponse& resp) {
        bool allowed = tainting == ResponseType::Basic && (policy.mode != RequestMode::Navigate || hop.url.origin() == policy.origin);
        if (const auto it = resp.headers.find("timing-allow-origin"); it != resp.headers.end())
            for_each_list_item(it->second, [&](std::string_view v) { allowed = allowed || v == "*" || v == origin; });
        if (!allowed) timing_hidden = true;
    }

    // Fetch Standard, "fetch response handover": only requests over HTTP are reported
    void report(const HttpRequest& req, const HttpResponse& resp, double end = 0) const {
        if (!req.report.log || !sent || !is_http_url(req.url)) return;
        ResourceTiming t;
        t.document = req.report.document, t.initiator = req.report.initiator, t.url = req.url.str();
        t.start = t.fetch_start = start;
        t.end = end > 0 ? end : steady_ms();
        const bool failed = !resp.error.empty(), opaque = tainting == ResponseType::Opaque;
        if (!failed && !timing_hidden) {
            t.detailed = true;
            t.cache = cache;
            if (redirected) t.redirect_end = t.fetch_start = hop_start;
            if (resp.steps) t.steps = *resp.steps;
            if (const auto it = resp.headers.find("server-timing"); it != resp.headers.end()) t.server_timing = it->second;
        }
        if (!failed && !opaque && !(policy.mode == RequestMode::Navigate && redirected && cross_origin)) {
            t.status = resp.status;
            t.encoded_size = encoded_size_of(resp), t.decoded_size = resp.body.size();
        }
        req.report.log->add(std::move(t));
    }

    // Moves on to the target of a redirect; enter() must check it before it is requested.
    bool advance(int status, std::string_view location) {
        if (policy.redirect == RedirectMode::Error) return fail("Redirect refused by the request");
        if (redirects_left-- <= 0) return fail("Too many redirects");
        location = trim_view(location);
        Url next = Url::resolve(hop.url, location);
        if (!next.valid) return fail("Invalid redirect URL");
        if (!is_http_url(next)) return fail("Blocked cross-scheme redirect");
        if (!is_pna_allowed(hop.url, next)) return fail("Blocked redirect to private network");
        if (!policy.csp.allows(next)) return fail("Blocked by Content Security Policy after a redirect");
        if (policy.mode == RequestMode::Cors && location_has_userinfo(location) &&
            (tainting == ResponseType::Cors || next.origin() != policy.origin))
            return fail("CORS blocked: redirect to a URL with credentials");
        if (!next.has_fragment) next.set_fragment(hop.url.fragment);

        const bool leaves_origin = next.origin() != hop.url.origin();
        if (leaves_origin && !origin.empty() && hop.url.origin() != policy.origin) origin = "null";
        const bool to_get = (status == 303 && hop.method != "GET" && hop.method != "HEAD") ||
                            ((status == 301 || status == 302) && hop.method == "POST");
        if (to_get) {
            hop.method = "GET";
            hop.body = {};
        }
        drop_headers(headers, [&](const auto& kv) {
            const std::string k = ascii_lower(kv.first);
            return (to_get && k.starts_with("content-")) || (leaves_origin && (k == "authorization" || k == "cookie"));
        });
        hop.url = std::move(next);
        redirected = true;
        hop_start = steady_ms();
        return true;
    }
};

HttpClient::HttpClient() : _pool(std::make_unique<ConnPool>()) {}

HttpClient::~HttpClient() {
#ifndef BRWSR_KRNL
    _async_cancel_gen.fetch_add(1, std::memory_order_acq_rel);
    _download_cancel_gen.fetch_add(1, std::memory_order_acq_rel);
    {
        std::lock_guard<std::mutex> lk(_async_mu);
        _async_stop = true;
        _async_queue.clear();
    }
    _async_cv.notify_all();
    for (auto& th : _async_workers) {
        if (th.joinable()) th.join();
    }
    _async_workers.clear();

    // Drain and cleanly join the background disk-cache writer thread.
    {
        std::lock_guard<std::mutex> lk(_disk_mu);
        _disk_stop = true;
    }
    _disk_cv.notify_all();
    if (_disk_writer.joinable()) _disk_writer.join();
#endif
    flush_cookies(true);
    _pool.reset();
}

void HttpClient::clear_cache() {
    {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(_cache_mu);
#endif
        _cache.clear();
        _cache_lru.clear();
        _cache_bytes = 0;
    }
    {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(_cors_mu);
#endif
        _cors_preflight_cache.clear();
    }
    if (_pool) _pool->clear_failed();
}

#ifndef BRWSR_KRNL
void HttpClient::ensure_async_workers_locked() {
    if (!_async_workers.empty()) return;
    const size_t prof_w = active_memory_profile().worker_threads;
    const size_t n = std::clamp<size_t>(prof_w > 0 ? prof_w : 4u, 2u, 8u);
    _async_workers.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        _async_workers.emplace_back([this]() { async_worker_loop(); });
    }
}

void HttpClient::do_preconnect(const Url& url, const CancelToken& cancel) {
    if (!url.valid || !_pool || cancel.is_cancelled()) return;
    const bool use_tls = (url.scheme == "https");
    if (!use_tls && url.scheme != "http") return;
    const uint16_t port = url.effective_port();
    const std::string origin_key = url.scheme + "://" + ascii_lower(url.host) + ":" + std::to_string(port);
    if (_pool->is_recently_failed(origin_key)) return;

    if (use_tls) {
        if (_pool->has_usable_h2(origin_key) || _pool->has_idle_conn(origin_key)) return;
        bool is_leader = false;
        auto sess = _pool->acquire_h2_or_lead(origin_key, cancel, is_leader);
        if (sess || !is_leader) return;
        bool settled = false;
        struct Guard {
            ConnPool* pool; std::string key; bool* s;
            ~Guard() { if (!*s && pool) pool->mark_non_h2_and_finish_lead(key, true, false); }
        } g{_pool.get(), origin_key, &settled};

        std::string err;
        int cfd = connect_tcp(url.host, port, err, 4000, cancel);
        if (cfd < 0) return;
        auto ctls = std::make_unique<TlsStream>();
        if (!ctls->connect(cfd, url.host, err, true, port, cancel, 4000)) {
            ctls->close();
            sockets::close(cfd);
            return;
        }
        _pool->mark_succeeded(origin_key);
        if (ctls->negotiated_alpn() == "h2") {
            auto new_sess = H2Session::create(cfd, std::move(ctls));
            if (new_sess) {
                _pool->register_h2_session(origin_key, std::move(new_sess));
                settled = true;
            } else {
                sockets::close(cfd);
            }
        } else {
            _pool->mark_non_h2_and_finish_lead(origin_key, true, true);
            settled = true;
            _pool->release(origin_key, cfd, std::move(ctls));
        }
        return;
    }

    if (_pool->has_idle_conn(origin_key)) return;
    std::string err;
    int cfd = connect_tcp(url.host, port, err, 4000, cancel);
    if (cfd >= 0) {
        _pool->mark_succeeded(origin_key);
        _pool->release(origin_key, cfd, nullptr);
    }
}

void HttpClient::trigger_swr_revalidate(const Hop& hop, const std::string& key) {
    {
        std::lock_guard<std::mutex> lk(_swr_mu);
        if (!_swr_inflight.insert(key).second) return; // Already revalidating
    }
    const uint64_t gen = _async_cancel_gen.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> lk(_async_mu);
        if (_async_stop) {
            std::lock_guard<std::mutex> slk(_swr_mu);
            _swr_inflight.erase(key);
            return;
        }
        ensure_async_workers_locked();
        PendingAsync job;
        job.cancel_gen = gen;
        job.hop = hop;
        job.hop.priority = HttpPriority::Idle;
        job.group = AsyncCancelGroup::Navigation;
        job.kind = AsyncJobKind::Revalidate;
        job.cache_key = key;
        _async_queue.push_back(std::move(job));
    }
    _async_cv.notify_one();
}

void HttpClient::async_worker_loop() {
    for (;;) {
        PendingAsync job;
        {
            std::unique_lock<std::mutex> lk(_async_mu);
            _async_cv.wait(lk, [this]() { return _async_stop || !_async_queue.empty(); });
            if (_async_stop && _async_queue.empty()) return;
            job = std::move(_async_queue.front());
            _async_queue.pop_front();
        }
        const std::atomic<uint64_t>& gen_atom =
            (job.group == AsyncCancelGroup::Download) ? _download_cancel_gen : _async_cancel_gen;
        CancelToken tok{&gen_atom, job.cancel_gen};

        if (job.kind == AsyncJobKind::Preconnect) {
            if (!tok.is_cancelled()) do_preconnect(job.req.url, tok);
            continue;
        }
        if (job.kind == AsyncJobKind::Prefetch) {
            if (!tok.is_cancelled()) {
                FetchState st(job.req, job.max_redirects, this);
                st.hop.prefetch = true;
                (void)run_request(st, tok);
            }
            continue;
        }
        if (job.kind == AsyncJobKind::Revalidate) {
            struct SwrGuard {
                HttpClient* self;
                std::string k;
                ~SwrGuard() {
                    std::lock_guard<std::mutex> slk(self->_swr_mu);
                    self->_swr_inflight.erase(k);
                }
            } swr_guard{this, job.cache_key};

            if (!tok.is_cancelled()) {
                CacheEntry cur;
                std::string cdir;
                {
                    std::lock_guard<std::mutex> clk(_cache_mu);
                    cdir = _cache_dir;
                    auto it = _cache.find(job.cache_key);
                    if (it != _cache.end()) cur = it->second;
                }
                Hop hop = job.hop;
                if (cur.response) {
                    for (auto& kv : cache_validators(*cur.response)) hop.headers.push_back(std::move(kv));
                }
                auto reval = std::make_shared<const HttpResponse>(exchange(hop, tok));
                if (reval->status == 304 && reval->error.empty() && cur.response) {
                    cache_store_response(job.hop, job.cache_key, cdir, merge_not_modified(*cur.response, *reval));
                } else if (reval->ok()) {
                    cache_store_response(job.hop, job.cache_key, cdir, std::move(reval));
                }
            }
            continue;
        }

        std::shared_ptr<const HttpResponse> sp;
        if (!tok.is_cancelled()) {
            sp = fetch_shared(job.req, job.max_redirects, tok);
        }
        std::function<void()> cb;
        {
            std::lock_guard<std::mutex> lk(_async_mu);
            if (!_async_stop && !tok.is_cancelled()) {
                CompletedFetch cf;
                cf.id = job.id;
                cf.request = std::move(job.req);
                cf.shared_response = sp;
                if (!job.shared_only && sp) {
                    cf.response = *sp;
                }
                cf.group = job.group;
                _async_done.push_back(std::move(cf));
                cb = _async_complete_cb;
            }
        }
        _async_inflight.fetch_sub(1, std::memory_order_release);
        if (cb) cb();
    }
}
#endif

void HttpClient::set_async_complete_callback(std::function<void()> cb) {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_async_mu);
#endif
    _async_complete_cb = std::move(cb);
}

void HttpClient::prefetch_dns(const std::string& host) {
#ifndef BRWSR_KRNL
    std::string h = trim(host);
    if (h.empty() || h.size() > 255) return;
    struct in_addr a4{};
    struct in6_addr a6{};
    if (::inet_pton(AF_INET, h.c_str(), &a4) == 1 || ::inet_pton(AF_INET6, h.c_str(), &a6) == 1) return;
    const std::string lhost = ascii_lower(h);
    if (lhost == "localhost") return;

    std::vector<DnsCache::CachedAddr> existing;
    if (g_dns_cache.lookup(lhost, existing)) return;

    std::shared_ptr<DnsQueryState> st;
    {
        std::lock_guard<std::mutex> lk(g_dns_inflight.mu);
        if (g_dns_inflight.inflight.find(lhost) != g_dns_inflight.inflight.end()) return;
        st = std::make_shared<DnsQueryState>();
        g_dns_inflight.inflight.emplace(lhost, st);
    }
    g_dns_pool.start(8);
    g_dns_pool.submit([h, lhost, st]() {
        struct addrinfo hints{}, *res = nullptr;
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
#ifdef AI_ADDRCONFIG
        hints.ai_flags = AI_ADDRCONFIG;
#endif
        int rc = ::getaddrinfo(h.c_str(), nullptr, &hints, &res);
#ifdef AI_ADDRCONFIG
        if (rc != 0 && hints.ai_flags != 0) {
            hints.ai_flags = 0;
            rc = ::getaddrinfo(h.c_str(), nullptr, &hints, &res);
        }
#endif
        std::vector<DnsCache::CachedAddr> resolved;
        if (rc == 0 && res) {
            for (struct addrinfo* p = res; p; p = p->ai_next) {
                if (p->ai_addrlen > sizeof(struct sockaddr_storage)) continue;
                DnsCache::CachedAddr ca;
                ca.family = p->ai_family;
                ca.socktype = p->ai_socktype;
                ca.protocol = p->ai_protocol;
                std::memcpy(&ca.addr, p->ai_addr, p->ai_addrlen);
                ca.addrlen = p->ai_addrlen;
                resolved.push_back(ca);
            }
            ::freeaddrinfo(res);
            if (!resolved.empty()) g_dns_cache.put(lhost, resolved);
        }
        {
            std::lock_guard<std::mutex> lk(st->mu);
            st->addrs = std::move(resolved);
            st->ok = !st->addrs.empty();
            st->done = true;
        }
        {
            std::lock_guard<std::mutex> lk(g_dns_inflight.mu);
            auto it = g_dns_inflight.inflight.find(lhost);
            if (it != g_dns_inflight.inflight.end() && it->second == st) {
                g_dns_inflight.inflight.erase(it);
            }
        }
        st->cv.notify_all();
    });
#else
    (void)host;
#endif
}

void HttpClient::preconnect(const std::string& url) {
#ifndef BRWSR_KRNL
    Url u = Url::parse(url);
    if (!u.valid || (u.scheme != "http" && u.scheme != "https")) return;
    const uint64_t gen = _async_cancel_gen.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> lk(_async_mu);
        if (_async_stop) return;
        ensure_async_workers_locked();
        PendingAsync job;
        job.cancel_gen = gen;
        job.req.url = std::move(u);
        job.group = AsyncCancelGroup::Navigation;
        job.kind = AsyncJobKind::Preconnect;
        _async_queue.push_back(std::move(job));
    }
    _async_cv.notify_one();
#else
    (void)url;
#endif
}

void HttpClient::prefetch(HttpRequest req) {
    req.report = {}; // the one that uses it tells
#ifndef BRWSR_KRNL
    if (!req.url.valid || !is_http_url(req.url)) return;
    const uint64_t gen = _async_cancel_gen.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> lk(_async_mu);
        if (_async_stop) return;
        ensure_async_workers_locked();
        PendingAsync job;
        job.cancel_gen = gen;
        job.req = std::move(req);
        job.req.priority = HttpPriority::Idle;
        job.max_redirects = 6;
        job.group = AsyncCancelGroup::Navigation;
        job.kind = AsyncJobKind::Prefetch;
        _async_queue.push_back(std::move(job));
    }
    _async_cv.notify_one();
#else
    (void)req;
#endif
}

uint64_t HttpClient::enqueue_async(const HttpRequest& req, int max_redirects,
                                   AsyncCancelGroup group, bool shared_only) {
#ifndef BRWSR_KRNL
    const uint64_t id = _next_async_id.fetch_add(1, std::memory_order_relaxed);
    const uint64_t gen = (group == AsyncCancelGroup::Download)
                             ? _download_cancel_gen.load(std::memory_order_acquire)
                             : _async_cancel_gen.load(std::memory_order_acquire);
    _async_inflight.fetch_add(1, std::memory_order_acq_rel);
    {
        std::lock_guard<std::mutex> lk(_async_mu);
        ensure_async_workers_locked();
        PendingAsync job;
        job.id = id;
        job.cancel_gen = gen;
        job.req = req;
        job.max_redirects = max_redirects;
        job.group = group;
        job.shared_only = shared_only;
        job.kind = AsyncJobKind::Normal;
        _async_queue.push_back(std::move(job));
    }
    _async_cv.notify_one();
    return id;
#else
    const uint64_t id = _next_async_id++;
    std::shared_ptr<const HttpResponse> sp = fetch_shared(req, max_redirects);
    CompletedFetch cf;
    cf.id = id;
    cf.request = req;
    cf.shared_response = sp;
    if (!shared_only && sp) cf.response = *sp;
    cf.group = group;
    _async_done.push_back(std::move(cf));
    if (_async_complete_cb) _async_complete_cb();
    return id;
#endif
}

uint64_t HttpClient::fetch_async(const Url& url, int max_redirects, bool xhr, AsyncCancelGroup group) {
    HttpRequest req;
    req.url = url;
    req.method = "GET";
    req.xhr = xhr;
    return enqueue_async(req, max_redirects, group, false);
}

uint64_t HttpClient::fetch_async_shared(const Url& url, int max_redirects, bool xhr, AsyncCancelGroup group) {
    HttpRequest req;
    req.url = url;
    req.method = "GET";
    req.xhr = xhr;
    return enqueue_async(req, max_redirects, group, true);
}

uint64_t HttpClient::fetch_download_async(const Url& url, int max_redirects) {
    HttpRequest req;
    req.url = url;
    req.method = "GET";
    req.xhr = false;
    return enqueue_async(req, max_redirects, AsyncCancelGroup::Download, false);
}

size_t HttpClient::poll_completed(std::vector<CompletedFetch>& out) {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_async_mu);
#endif
    const size_t n = _async_done.size();
    if (n == 0) return 0;
    out.reserve(out.size() + n);
    for (auto& item : _async_done) out.push_back(std::move(item));
    _async_done.clear();
    return n;
}

bool HttpClient::has_pending_async() const {
#ifndef BRWSR_KRNL
    if (_async_inflight.load(std::memory_order_acquire) > 0) return true;
    std::lock_guard<std::mutex> lk(_async_mu);
    return !_async_done.empty();
#else
    return !_async_done.empty();
#endif
}

void HttpClient::cancel_pending_async() {
#ifndef BRWSR_KRNL
    // Increment Navigation cancel generation ONLY (never cancels background Download jobs!).
    _async_cancel_gen.fetch_add(1, std::memory_order_acq_rel);
    std::vector<std::string> dropped_swr;
    {
        std::lock_guard<std::mutex> lk(_async_mu);
        size_t dropped = 0;
        std::deque<PendingAsync> keep;
        while (!_async_queue.empty()) {
            PendingAsync item = std::move(_async_queue.front());
            _async_queue.pop_front();
            if (item.group == AsyncCancelGroup::Navigation) {
                if (item.kind == AsyncJobKind::Normal) ++dropped;
                else if (item.kind == AsyncJobKind::Revalidate) dropped_swr.push_back(std::move(item.cache_key));
            } else {
                keep.push_back(std::move(item));
            }
        }
        _async_queue = std::move(keep);
        _async_done.erase(
            std::remove_if(_async_done.begin(), _async_done.end(),
                           [](const CompletedFetch& cf) { return cf.group == AsyncCancelGroup::Navigation; }),
            _async_done.end());
        if (dropped > 0) _async_inflight.fetch_sub(dropped, std::memory_order_acq_rel);
    }
    if (!dropped_swr.empty()) {
        std::lock_guard<std::mutex> slk(_swr_mu);
        for (const auto& k : dropped_swr) _swr_inflight.erase(k);
    }
    std::lock_guard<std::mutex> ilk(_inflight_mu);
    std::erase_if(_inflight_fetches, [](const auto& f) { return f.second->prefetched; });
#else
    std::deque<PendingAsync> keep;
    while (!_async_queue.empty()) {
        PendingAsync item = std::move(_async_queue.front());
        _async_queue.pop_front();
        if (item.group != AsyncCancelGroup::Navigation) keep.push_back(std::move(item));
    }
    _async_queue = std::move(keep);
    _async_done.erase(
        std::remove_if(_async_done.begin(), _async_done.end(),
                       [](const CompletedFetch& cf) { return cf.group == AsyncCancelGroup::Navigation; }),
        _async_done.end());
#endif
}

void HttpClient::cancel_pending_downloads() {
#ifndef BRWSR_KRNL
    _download_cancel_gen.fetch_add(1, std::memory_order_acq_rel);
    std::lock_guard<std::mutex> lk(_async_mu);
    size_t dropped = 0;
    std::deque<PendingAsync> keep;
    while (!_async_queue.empty()) {
        PendingAsync item = std::move(_async_queue.front());
        _async_queue.pop_front();
        if (item.group == AsyncCancelGroup::Download) {
            if (item.kind == AsyncJobKind::Normal) ++dropped;
        } else {
            keep.push_back(std::move(item));
        }
    }
    _async_queue = std::move(keep);
    _async_done.erase(
        std::remove_if(_async_done.begin(), _async_done.end(),
                       [](const CompletedFetch& cf) { return cf.group == AsyncCancelGroup::Download; }),
        _async_done.end());
    if (dropped > 0) _async_inflight.fetch_sub(dropped, std::memory_order_acq_rel);
#else
    std::deque<PendingAsync> keep;
    while (!_async_queue.empty()) {
        PendingAsync item = std::move(_async_queue.front());
        _async_queue.pop_front();
        if (item.group != AsyncCancelGroup::Download) keep.push_back(std::move(item));
    }
    _async_queue = std::move(keep);
    _async_done.erase(
        std::remove_if(_async_done.begin(), _async_done.end(),
                       [](const CompletedFetch& cf) { return cf.group == AsyncCancelGroup::Download; }),
        _async_done.end());
#endif
}

// ---------------------------------------------------------------------------
// fetch / fetch_shared / send / fetch_for_page / fetch_batch
// ---------------------------------------------------------------------------

std::shared_ptr<const HttpResponse> HttpClient::fetch_shared(std::string_view url_str, int max_redirects,
                                                             CancelToken cancel) {
    return fetch_shared(Url::parse(url_str), max_redirects, false, cancel);
}

std::shared_ptr<const HttpResponse> HttpClient::fetch_shared(const Url& url, int max_redirects,
                                                             bool xhr, CancelToken cancel) {
    HttpRequest req;
    req.url = url;
    req.xhr = xhr;
    return fetch_shared(req, max_redirects, cancel);
}

std::shared_ptr<const HttpResponse> HttpClient::fetch_shared(const HttpRequest& req, int max_redirects,
                                                             CancelToken cancel) {
    FetchState st(req, max_redirects, this);
    const CancelToken token = effective_cancel(cancel);
    auto resp = run_request(st, token);
    if (!token.is_cancelled()) st.report(req, *resp);
    return resp;
}

// Requests that differ in the fragment alone share an answer, which has the address of each
static std::shared_ptr<const HttpResponse> with_fragment(std::shared_ptr<const HttpResponse> resp, const Url& url) {
    if (resp->final_url.same_fragment(url)) return resp;
    auto own = std::make_shared<HttpResponse>(*resp);
    own->final_url.fragment = url.fragment, own->final_url.has_fragment = url.has_fragment;
    return own;
}

std::shared_ptr<const HttpResponse> HttpClient::run_request(FetchState& st, const CancelToken& cancel) {
    const bool cacheable = st.hop.method == "GET" && st.headers.empty() && st.hop.body.empty();
    for (;;) {
        if (!st.enter()) return failed_response(st.hop.url, st.error);
        st.sent = true;
        if (st.needs_preflight() && !preflight(st, cancel))
            return failed_response(st.hop.url, "CORS preflight rejected");
        bool reused = false;
        auto resp = cacheable ? fetch_hop_shared(st.hop, cancel, false, &reused, &st.cache)
                              : std::make_shared<const HttpResponse>(exchange(st.hop, cancel));
        // The response of another request may lack the headers the server sends for this origin
        if (reused && resp->error.empty() && !st.cors_ok(resp->headers))
            resp = fetch_hop_shared(st.hop, cancel, true, &reused, &st.cache);
        if (resp->error.empty()) st.check_timing(*resp);
        if (st.tainting == ResponseType::Cors) {
            if (!resp->error.empty()) return failed_response(st.hop.url, resp->error);
            if (!st.cors_ok(resp->headers))
                return failed_response(st.hop.url, "CORS blocked: Access-Control-Allow-Origin check failed (status " + std::to_string(resp->status) + ")");
        }
        if (resp->error.empty() && !is_corp_allowed(resp->headers, st.policy.origin, st.hop.url, st.policy.mode))
            return failed_response(st.hop.url, "Blocked by Cross-Origin-Resource-Policy");
        if (!st.follow || !has_redirect_location(*resp)) {
            if (resp->error.empty() && !is_redirect_status(resp->status) &&
                resp->status != 204 && resp->status != 304 &&
                is_nosniff_blocked(resp->headers, st.hop.destination)) {
                return failed_response(st.hop.url, "Blocked by X-Content-Type-Options: nosniff");
            }
            resp = st.with_referrer(std::move(resp));
            return resp->final_url.valid ? with_fragment(std::move(resp), st.hop.url) : resp;
        }
        if (auto rpit = resp->headers.find("referrer-policy"); rpit != resp->headers.end()) {
            ReferrerPolicy rp{};
            if (parse_referrer_policy(rpit->second, rp)) st.policy.referrer_policy = rp;
        }
        if (!st.advance(resp->status, resp->headers.at("location"))) return failed_response(st.hop.url, st.error);
    }
}

// One hop through the HTTP cache. `reused` tells that the response was not made for this very request;
// `reload` skips cached and in-flight responses.
std::shared_ptr<const HttpResponse> HttpClient::fetch_hop_shared(const Hop& hop, const CancelToken& cancel,
                                                                 bool reload, bool* reused, CacheUse* cache) {
    const std::string key = hop_cache_key(hop, hop.xhr);
    *reused = false;
    *cache = CacheUse::None;
#ifndef BRWSR_KRNL
    // A response on its way is shared only between requests that send the same Origin
    std::string origin;
    for (const auto& kv : hop.headers)
        if (ascii_ieq(kv.first, "origin")) origin = '\n' + kv.second;
    const std::string flight_key = key + origin, alt_flight_key = hop_cache_key(hop, !hop.xhr) + origin;
#endif
    for (int sf_attempt = 0; sf_attempt < 2; ++sf_attempt) {
        CacheEntry cached;
        std::string cdir;
        const CacheHit hit = lookup_cache(hop, cdir, cached);
        if (hit == CacheHit::Fresh && !reload) {
            *reused = true;
            *cache = CacheUse::Local;
            return cached.response;
        }

#ifndef BRWSR_KRNL
        // In-flight singleflight deduplication for concurrent identical HTTP/HTTPS GET requests:
        // sibling callers share ONE wire fetch and receive the same shared_ptr<const HttpResponse>!
        // Also join an in-flight fetch under the alternate xhr key (e.g. <link rel="modulepreload">
        // prefetched with xhr=false while Vite's polyfill calls fetch() with xhr=true), falling
        // through to a fresh fetch if the completed response is not safely cross-xhr shareable.
        std::shared_ptr<InflightFetch> my_inflight;
        if (is_http_url(hop.url) && !reload) {
            std::shared_ptr<InflightFetch> existing;
            bool joined_alt = false;
            {
                std::lock_guard<std::mutex> lk(_inflight_mu);
                auto it = _inflight_fetches.find(flight_key);
                if (it == _inflight_fetches.end()) {
                    it = _inflight_fetches.find(alt_flight_key);
                    joined_alt = it != _inflight_fetches.end();
                }
                if (it != _inflight_fetches.end()) {
                    existing = it->second;
                    if (existing->prefetched && !hop.prefetch) _inflight_fetches.erase(it);
                    else if (!hop.prefetch) existing->joined = true;
                } else {
                    my_inflight = std::make_shared<InflightFetch>();
                    _inflight_fetches.emplace(flight_key, my_inflight);
                }
            }
            if (existing) {
                std::unique_lock<std::mutex> lk(existing->mu);
                while (!existing->done) {
                    if (cancel.is_cancelled()) {
                        return failed_response(hop.url, "HTTP request cancelled");
                    }
                    existing->cv.wait_for(lk, std::chrono::milliseconds(25), [&]() { return existing->done; });
                }
                if (!existing->cancelled && existing->response) {
                    if (!joined_alt || is_xhr_cache_shareable(*existing->response, hop.xhr)) {
                        *reused = true;
                        return existing->response;
                    }
                }
                // Leader was cancelled or returned a non-shareable response: retry as new leader.
                if (sf_attempt == 0 && !cancel.is_cancelled()) continue;
            }
        }

        struct InflightGuard {
            HttpClient* self = nullptr;
            std::string key;
            std::shared_ptr<InflightFetch> inf;
            std::shared_ptr<const HttpResponse> result;
            bool cancelled = false;
            bool prefetch = false;
            ~InflightGuard() {
                if (!inf) return;
                {
                    std::lock_guard<std::mutex> lk(inf->mu);
                    inf->response = result;
                    inf->cancelled = cancelled;
                    inf->done = true;
                }
                {
                    std::lock_guard<std::mutex> lk(self->_inflight_mu);
                    auto it = self->_inflight_fetches.find(key);
                    if (it != self->_inflight_fetches.end() && it->second == inf) {
                        if (prefetch && !cancelled && !inf->joined && result && result->ok()) inf->prefetched = true;
                        else self->_inflight_fetches.erase(it);
                    }
                }
                inf->cv.notify_all();
            }
        } sf_guard{this, flight_key, my_inflight, nullptr, false, hop.prefetch};
#endif

        Hop req = hop;
        if (hit == CacheHit::Revalidate && !reload) {
            for (auto& kv : cache_validators(*cached.response)) req.headers.push_back(std::move(kv));
        }
        auto resp = std::make_shared<const HttpResponse>(exchange(req, cancel));
        if (resp->status == 304 && resp->error.empty() && req.headers.size() > hop.headers.size()) {
            resp = merge_not_modified(*cached.response, *resp);
            *reused = true;
            *cache = CacheUse::Validated;
        }
        cache_store_response(hop, key, cdir, resp);
#ifndef BRWSR_KRNL
        sf_guard.result = resp;
        sf_guard.cancelled = cancel.is_cancelled();
#endif
        return resp;
    }
    return failed_response(hop.url, "HTTP request cancelled");
}

HttpResponse HttpClient::fetch(std::string_view url_str, int max_redirects, CancelToken cancel) {
    return fetch(Url::parse(url_str), max_redirects, false, cancel);
}

HttpResponse HttpClient::fetch(const Url& url, int max_redirects, bool xhr, CancelToken cancel) {
    return *fetch_shared(url, max_redirects, xhr, cancel);
}

HttpResponse HttpClient::send(const HttpRequest& req, int max_redirects, CancelToken cancel) {
    return *fetch_shared(req, max_redirects, cancel);
}

// Fetch Standard §4.8: OPTIONS request with a Max-Age cache for cross-origin requests that are not simple.
bool HttpClient::preflight(const FetchState& st, const CancelToken& cancel) {
    const std::vector<std::string> unsafe = cors_unsafe_header_names(st.headers);
    const std::string url = st.hop.url.str(false);
    const bool credentials = st.policy.credentials == CredentialsMode::Include;
    {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(_cors_mu);
#endif
        if (_cors_preflight_cache.lookup(st.origin, url, st.hop.method, unsafe, credentials, current_epoch_sec()))
            return true;
    }
    Hop h = st.hop;
    h.method = "OPTIONS";
    h.body = {};
    h.credentials = false;
    h.headers = {{"Origin", st.origin}, {"Access-Control-Request-Method", st.hop.method}};
    if (!unsafe.empty()) {
        std::string joined;
        for (const auto& name : unsafe) joined += (joined.empty() ? "" : ",") + name;
        h.headers.emplace_back("Access-Control-Request-Headers", std::move(joined));
    }
    const HttpResponse resp = exchange(h, cancel);
    if (!cors_check_preflight(resp, st.origin, st.hop.method, unsafe, credentials)) return false;
    int64_t max_age = 0;
    if (cors_parse_max_age(resp, max_age) && max_age > 0) {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(_cors_mu);
#endif
        _cors_preflight_cache.store(st.origin, url, st.hop.method, unsafe, credentials, max_age, current_epoch_sec());
    }
    return true;
}

HttpResponse HttpClient::fetch_for_page(const HttpRequest& page_req, int max_redirects, CancelToken cancel) {
    HttpResponse out;
    HttpRequest req = page_req;
    if (req.policy.origin.empty()) req.policy.origin = "null";
    if (req.policy.site_for_cookies.empty()) req.policy.site_for_cookies = "null";
    if (req.method.empty()) req.method = "GET";
    const bool no_cors = req.policy.mode == RequestMode::NoCors;
    if (req.policy.mode == RequestMode::Navigate || !is_valid_http_token(req.method) ||
        is_forbidden_method(req.method) || (no_cors && !cors_is_simple_method(req.method))) {
        out.error = "Request method or mode not allowed";
        return out;
    }
    drop_headers(req.headers, [&](const auto& kv) {
        return is_fetch_forbidden_header(kv.first, kv.second) || (no_cors && !cors_is_simple_header(kv.first, kv.second));
    });

    FetchState st(req, max_redirects, this);
    const CancelToken token = effective_cancel(cancel);
    const auto resp = run_request(st, token);
    if (!token.is_cancelled()) st.report(page_req, *resp);
    if (!resp->error.empty()) {
        out.error = resp->error;
        return out;
    }
    if (req.policy.redirect == RedirectMode::Manual && has_redirect_location(*resp)) {
        out.type = ResponseType::OpaqueRedirect;
        out.final_url = st.hop.url;
        return out;
    }
    out.redirected = st.redirected;
    if (st.tainting == ResponseType::Opaque) {
        out.type = ResponseType::Opaque;
        out.redirected = false;
        return out;
    }
    out = *resp;
    out.type = st.tainting;
    out.redirected = st.redirected;
    out.final_url = st.hop.url;
    out.set_cookies.clear();
    if (st.tainting == ResponseType::Cors)
        cors_filter_headers(out.headers, req.policy.credentials == CredentialsMode::Include);
    return out;
}

HttpResponse HttpClient::exchange(const Hop& hop, const CancelToken& cancel) {
    if (cancel.is_cancelled()) return *failed_response(hop.url, "Request cancelled");
    if (hop.url.scheme == "about") return fetch_about(hop.url);
    if (hop.url.scheme == "data") return fetch_data(hop.url);
    if (hop.url.scheme == "file") return fetch_file(hop.url);
    if (is_http_url(hop.url)) {
        auto steps = std::make_shared<FetchSteps>();
        const NotedSteps noted(*steps);
        HttpResponse resp = fetch_http(hop, cancel);
        resp.steps = std::move(steps);
        return resp;
    }
    return *failed_response(hop.url, "Unsupported URL scheme: " + hop.url.scheme);
}

std::unordered_map<std::string, std::shared_ptr<const HttpResponse>> HttpClient::fetch_batch_shared(
    const std::vector<Url>& urls,
    int max_concurrent,
    CancelToken cancel,
    int max_total_ms,
    bool xhr) {
    std::vector<HttpRequest> reqs;
    reqs.reserve(urls.size());
    for (const auto& u : urls) {
        if (!u.valid) continue;
        reqs.emplace_back();
        reqs.back().url = u;
        reqs.back().xhr = xhr;
    }
    auto results = fetch_batch_shared(reqs, max_concurrent, cancel, max_total_ms);
    std::unordered_map<std::string, std::shared_ptr<const HttpResponse>> out;
    for (size_t i = 0; i < reqs.size(); ++i) out[reqs[i].url.str()] = std::move(results[i]);
    return out;
}

std::vector<std::shared_ptr<const HttpResponse>> HttpClient::fetch_batch_shared(const std::vector<HttpRequest>& reqs,
                                                                                int max_concurrent,
                                                                                CancelToken cancel,
                                                                                int max_total_ms) {
    const CancelToken eff_cancel = effective_cancel(cancel);
    constexpr int kBatchRedirects = 6;
    struct Item {
        FetchState st;
        size_t same_as;
        std::string key;
        CacheEntry stale; // needs revalidation
        FetchSteps steps;
    };
    std::vector<std::shared_ptr<const HttpResponse>> results(reqs.size());
    std::vector<Item> items;
    items.reserve(reqs.size());
    std::vector<size_t> todo; // indices of requests that need the network
    std::unordered_map<std::string, size_t> seen;
    std::string cdir;

    // Takes a first-hop response as the result; false if the request has to go through fetch_shared() instead.
    auto settle = [&](size_t i, std::shared_ptr<const HttpResponse> resp, bool from_cache, double end) {
        FetchState& st = items[i].st;
        if (has_redirect_location(*resp)) return false;
        if (from_cache) st.cache = CacheUse::Local;
        if (st.tainting == ResponseType::Cors && !resp->error.empty()) {
            resp = failed_response(st.hop.url, resp->error);
        } else if (!st.cors_ok(resp->headers)) {
            if (from_cache) return false;
            resp = failed_response(st.hop.url, "CORS blocked: Access-Control-Allow-Origin check failed (status " + std::to_string(resp->status) + ")");
        } else if (resp->error.empty() && !is_corp_allowed(resp->headers, st.policy.origin, st.hop.url, st.policy.mode)) {
            resp = failed_response(st.hop.url, "Blocked by Cross-Origin-Resource-Policy");
        } else if (resp->error.empty() && !is_redirect_status(resp->status) &&
                   resp->status != 204 && resp->status != 304 &&
                   is_nosniff_blocked(resp->headers, st.hop.destination)) {
            resp = failed_response(st.hop.url, "Blocked by X-Content-Type-Options: nosniff");
        }
        if (resp->error.empty()) st.check_timing(*resp);
        st.report(reqs[i], *resp, end);
        results[i] = st.with_referrer(std::move(resp));
        return true;
    };

    for (size_t i = 0; i < reqs.size(); ++i) {
        items.push_back(Item{FetchState(reqs[i], kBatchRedirects, this), i, {}, {}, {}});
        Item& it = items.back();
        if (!it.st.enter()) {
            results[i] = failed_response(reqs[i].url, it.st.error);
            continue;
        }
        it.st.sent = true;
        const Hop& hop = it.st.hop;
        if (hop.method != "GET" || !it.st.headers.empty() || !hop.body.empty()) {
            todo.push_back(i);
            continue;
        }
        it.key = hop_cache_key(hop, hop.xhr);
        const RequestPolicy& pol = reqs[i].policy;
        const std::string signature = it.key + '\n' + pol.origin + '\n' + fetch_mode_name(pol.mode) + '\n' +
                                      fetch_destination_name(pol.destination) + '\n' +
                                      std::to_string(static_cast<int>(pol.credentials)) +
                                      std::to_string(static_cast<int>(pol.redirect)) +
                                      std::to_string(static_cast<int>(pol.referrer_policy)) + '\n' + pol.embedder;
        auto first = seen.emplace(signature, i);
        if (!first.second) {
            it.same_as = first.first->second;
            continue;
        }
        CacheEntry cached;
        const CacheHit hit = lookup_cache(hop, cdir, cached);
        if (hit == CacheHit::Fresh && settle(i, cached.response, true, 0.0)) continue;
        if (hit == CacheHit::Revalidate && response_has_validators(*cached.response)) it.stale = std::move(cached);
        todo.push_back(i);
    }
    auto finish = [&]() {
        for (size_t i = 0; i < items.size(); ++i) {
            const size_t first = items[i].same_as;
            if (first != i) results[i] = results[first];
            // One that a redirect brought stays
            const auto& r = results[i];
            if (r && r->final_url.valid && (r->final_url.same_fragment(reqs[first].url) || r->final_url.str(false) == reqs[i].url.str(false)))
                results[i] = with_fragment(std::move(results[i]), reqs[i].url);
        }
        return std::move(results);
    };

    if (todo.empty() || eff_cancel.is_cancelled()) return finish();

    const int64_t batch_deadline_ms = (max_total_ms > 0) ? (monotonic_ms() + max_total_ms) : 0;
#ifndef BRWSR_KRNL
    // Single-item fast path
    if (todo.size() == 1) {
        const int64_t now_ms = monotonic_ms();
        if (batch_deadline_ms == 0 || now_ms < batch_deadline_ms) {
            const int64_t req_dl = (batch_deadline_ms > 0) ? std::min(now_ms + 7000, batch_deadline_ms) : (now_ms + 7000);
            ScopedRequestDeadline dg(req_dl);
            results[todo[0]] = fetch_shared(reqs[todo[0]], kBatchRedirects, eff_cancel);
        }
        return finish();
    }

    // Group HTTPS URLs by origin for unthrottled HTTP/2 batch multiplexing (up to peer_max_concurrent
    // streams simultaneously in 1 RTT wave without tying up a worker thread per stream!).
    std::unordered_map<std::string, std::vector<size_t>> h2_groups;
    std::vector<size_t> fallback_indices;
    for (const size_t i : todo) {
        const Url& u = reqs[i].url;
        if (u.scheme == "https" && _pool && !items[i].key.empty()) {
            const std::string origin_key = "https://" + ascii_lower(u.host) + ":" + std::to_string(u.effective_port());
            if (!_pool->is_known_non_h2(origin_key) && !_pool->is_recently_failed(origin_key)) {
                h2_groups[origin_key].push_back(i);
                continue;
            }
        }
        fallback_indices.push_back(i);
    }

    struct OriginSession {
        std::string origin_key;
        std::vector<size_t> indices;
        std::shared_ptr<H2Session> sess;
        FetchSteps steps; // of a new connection
    };
    std::vector<OriginSession> origin_sessions;
    origin_sessions.reserve(h2_groups.size());
    for (auto& kv : h2_groups) {
        origin_sessions.push_back(OriginSession{kv.first, std::move(kv.second), nullptr, {}});
    }

    // Acquire or establish 1 H2Session per unique HTTPS origin in parallel via global_io_pool()
    if (!origin_sessions.empty()) {
        global_io_pool().parallel_for(origin_sessions.size(), [&](size_t oi) {
            if (eff_cancel.is_cancelled()) return;
            const int64_t now_ms = monotonic_ms();
            if (batch_deadline_ms > 0 && now_ms >= batch_deadline_ms) return;
            auto& os = origin_sessions[oi];
            const NotedSteps noted(os.steps);
            const Url& sample_u = reqs[os.indices[0]].url;
            const uint16_t port = sample_u.effective_port();

            bool is_leader = false;
            auto sess = _pool->acquire_h2_or_lead(os.origin_key, eff_cancel, is_leader);
            if (sess) {
                os.sess = std::move(sess);
                return;
            }
            if (!is_leader) {
                // Another thread finished connecting: check if an H2Session is now available
                bool dummy = false;
                os.sess = _pool->acquire_h2_or_lead(os.origin_key, eff_cancel, dummy);
                if (dummy) _pool->mark_non_h2_and_finish_lead(os.origin_key, true, false);
                return;
            }

            bool settled = false;
            struct Guard {
                ConnPool* p; std::string k; bool* s;
                ~Guard() { if (!*s && p) p->mark_non_h2_and_finish_lead(k, true, false); }
            } g{_pool.get(), os.origin_key, &settled};

            auto eff_to = [&](int cap_ms) -> int {
                int want = cap_ms;
                if (batch_deadline_ms > 0) {
                    int rem = static_cast<int>(batch_deadline_ms - monotonic_ms());
                    if (rem <= 0) return 0;
                    if (rem < want) want = rem;
                }
                return want;
            };
            int conn_to = eff_to(5000);
            if (conn_to <= 0) return;
            std::string err;
            int cfd = connect_tcp(sample_u.host, port, err, conn_to, eff_cancel);
            if (cfd < 0) {
                if (!eff_cancel.is_cancelled() && (conn_to >= 2000 || err.find("DNS") != std::string::npos))
                    _pool->mark_failed(os.origin_key, sample_u.host);
                return;
            }
            int tls_to = eff_to(4500);
            if (tls_to <= 0) { sockets::close(cfd); return; }
            auto ctls = std::make_unique<TlsStream>();
            note_step(&FetchSteps::secure_start);
            if (!ctls->connect(cfd, sample_u.host, err, true, port, eff_cancel, tls_to)) {
                if (!eff_cancel.is_cancelled() && tls_to >= 2000) _pool->mark_failed(os.origin_key, sample_u.host);
                ctls->close();
                sockets::close(cfd);
                return;
            }
            note_step(&FetchSteps::connect_end);
            _pool->mark_succeeded(os.origin_key);
            if (ctls->negotiated_alpn() == "h2") {
                auto new_sess = H2Session::create(cfd, std::move(ctls));
                if (new_sess) {
                    _pool->register_h2_session(os.origin_key, new_sess);
                    settled = true;
                    os.sess = std::move(new_sess);
                } else {
                    sockets::close(cfd);
                }
            } else {
                _pool->mark_non_h2_and_finish_lead(os.origin_key, true, true);
                settled = true;
                _pool->release(os.origin_key, cfd, std::move(ctls));
            }
        });
    }

    // Submit ALL streams on ready H2Sessions simultaneously (1 multiplexed RTT wave!)
    struct ActiveH2Item {
        size_t todo_idx = 0;
        std::shared_ptr<H2StreamHandle> handle;
    };
    std::vector<ActiveH2Item> active_h2;
    struct PendingWave {
        std::shared_ptr<H2Session> sess;
        std::vector<size_t> indices;
        size_t next_pos = 0;
        uint32_t max_conc = 100;
    };
    std::vector<PendingWave> waves;

    auto make_batch_h2_headers = [&](size_t i) {
        Hop hop = items[i].st.hop;
        if (items[i].stale.response) {
            for (auto& kv : cache_validators(*items[i].stale.response)) hop.headers.push_back(std::move(kv));
        }
        return to_h2_headers(build_request_headers(hop), hop);
    };

    for (auto& os : origin_sessions) {
        if (!os.sess || !os.sess->is_usable()) {
            for (size_t idx : os.indices) fallback_indices.push_back(idx);
            continue;
        }
        items[os.indices[0]].steps = std::move(os.steps);
        const uint32_t max_c = std::max<uint32_t>(1u, os.sess->max_concurrent_streams());
        size_t submitted = 0;
        for (; submitted < os.indices.size() && submitted < max_c; ++submitted) {
            const size_t idx = os.indices[submitted];
            auto h = os.sess->submit(make_batch_h2_headers(idx), nullptr, 0, eff_cancel);
            if (h) {
                active_h2.push_back(ActiveH2Item{idx, std::move(h)});
            } else {
                fallback_indices.push_back(idx);
            }
        }
        if (submitted < os.indices.size()) {
            waves.push_back(PendingWave{std::move(os.sess), std::move(os.indices), submitted, max_c});
        }
    }

    // Concurrently fetch non-H2 / HTTP/1.1 / fallback items on global_io_pool() while H2 waves fly!
    if (!fallback_indices.empty() && !eff_cancel.is_cancelled()) {
        const size_t nthreads = static_cast<size_t>(std::min(std::max(1, max_concurrent),
                                                             static_cast<int>(fallback_indices.size())));
        global_io_pool().parallel_for(fallback_indices.size(), [&](size_t k) {
            if (eff_cancel.is_cancelled()) return;
            const int64_t now_ms = monotonic_ms();
            if (batch_deadline_ms > 0 && now_ms >= batch_deadline_ms) return;
            const int64_t req_dl = (batch_deadline_ms > 0) ? std::min(now_ms + 7000, batch_deadline_ms) : (now_ms + 7000);
            ScopedRequestDeadline dg(req_dl);
            const size_t idx = fallback_indices[k];
            results[idx] = fetch_shared(reqs[idx], kBatchRedirects, eff_cancel);
        }, nthreads);
    }

    // Collect multiplexed H2 responses & launch any >max_concurrent overflow waves
    std::vector<size_t> retry_indices;
    auto collect_h2_wave = [&](std::vector<ActiveH2Item>& batch) {
        for (auto& item : batch) {
            Item& it = items[item.todo_idx];
            const int64_t now_ms = monotonic_ms();
            const int64_t req_dl = (batch_deadline_ms > 0) ? std::min(now_ms + 7000, batch_deadline_ms) : (now_ms + 7000);
            H2ExchangeResult h2res = item.handle->wait(eff_cancel, 7000, req_dl);

            if (h2res.retryable && !eff_cancel.is_cancelled()) {
                retry_indices.push_back(item.todo_idx);
                continue;
            }
            auto fresh = std::make_shared<HttpResponse>();
            {
                const NotedSteps noted(it.steps);
                *fresh = finish_h2_response(it.st.hop, h2res);
            }
            fresh->steps = std::make_shared<const FetchSteps>(std::move(it.steps));
            std::shared_ptr<const HttpResponse> resp = std::move(fresh);
            if (resp->status == 304 && it.stale.response) {
                resp = merge_not_modified(*it.stale.response, *resp);
                it.st.cache = CacheUse::Validated;
            }
            cache_store_response(it.st.hop, it.key, cdir, resp);
            // A redirect is followed by the standard fetch_shared()
            if (!settle(item.todo_idx, std::move(resp), false, h2res.end_ms)) retry_indices.push_back(item.todo_idx);
        }
        batch.clear();
    };

    collect_h2_wave(active_h2);

    // Handle any >max_concurrent overflow waves (only if an origin had >100 URLs in a single batch)
    while (!waves.empty() && !eff_cancel.is_cancelled()) {
        if (batch_deadline_ms > 0 && monotonic_ms() >= batch_deadline_ms) break;
        std::vector<PendingWave> next_waves;
        for (auto& w : waves) {
            if (!w.sess || !w.sess->is_usable()) {
                for (size_t p = w.next_pos; p < w.indices.size(); ++p) retry_indices.push_back(w.indices[p]);
                continue;
            }
            size_t cnt = 0;
            while (w.next_pos < w.indices.size() && cnt < w.max_conc) {
                const size_t idx = w.indices[w.next_pos++];
                auto h = w.sess->submit(make_batch_h2_headers(idx), nullptr, 0, eff_cancel);
                if (h) active_h2.push_back(ActiveH2Item{idx, std::move(h)});
                else retry_indices.push_back(idx);
                ++cnt;
            }
            if (w.next_pos < w.indices.size()) next_waves.push_back(std::move(w));
        }
        collect_h2_wave(active_h2);
        waves = std::move(next_waves);
    }

    if (!retry_indices.empty() && !eff_cancel.is_cancelled()) {
        const size_t nthreads = static_cast<size_t>(std::min(std::max(1, max_concurrent),
                                                             static_cast<int>(retry_indices.size())));
        global_io_pool().parallel_for(retry_indices.size(), [&](size_t k) {
            if (eff_cancel.is_cancelled()) return;
            const int64_t now_ms = monotonic_ms();
            if (batch_deadline_ms > 0 && now_ms >= batch_deadline_ms) return;
            const int64_t req_dl = (batch_deadline_ms > 0) ? std::min(now_ms + 7000, batch_deadline_ms) : (now_ms + 7000);
            ScopedRequestDeadline dg(req_dl);
            const size_t idx = retry_indices[k];
            results[idx] = fetch_shared(reqs[idx], kBatchRedirects, eff_cancel);
        }, nthreads);
    }

    return finish();
#else
    (void)max_concurrent;
    for (const size_t i : todo) {
        if (eff_cancel.is_cancelled()) break;
        const int64_t now_ms = monotonic_ms();
        if (batch_deadline_ms > 0 && now_ms >= batch_deadline_ms) break;
        const int64_t req_dl = (batch_deadline_ms > 0) ? std::min(now_ms + 7000, batch_deadline_ms) : (now_ms + 7000);
        ScopedRequestDeadline dg(req_dl);
        results[i] = fetch_shared(reqs[i], kBatchRedirects, eff_cancel);
    }
    return finish();
#endif
}

std::unordered_map<std::string, HttpResponse> HttpClient::fetch_batch(const std::vector<Url>& urls,
                                                                      int max_concurrency,
                                                                      bool xhr,
                                                                      CancelToken cancel) {
    auto shared_map = fetch_batch_shared(urls, max_concurrency, cancel, 8000, xhr);
    std::unordered_map<std::string, HttpResponse> out;
    out.reserve(shared_map.size());
    for (const auto& kv : shared_map) {
        out.emplace(kv.first, kv.second ? *kv.second : HttpResponse{});
    }
    return out;
}

// ---------------------------------------------------------------------------
// Non-HTTP Schemes: about:, data:, file://
// ---------------------------------------------------------------------------

HttpResponse HttpClient::fetch_about(const Url& url) {
    HttpResponse r;
    r.status = 200;
    r.final_url = url;
    r.content_type = "text/html; charset=utf-8";
    std::string html;
    if (url.path == "blank") {
        html = "<!doctype html><html><head><title>about:blank</title></head><body></body></html>";
    } else {
        html =
            "<!doctype html><html><head><title>" BRWSR_NAME "</title><style>"
            "body{margin:0;padding:32px;font-family:sans-serif;background:#0f172a;color:#e2e8f0;}"
            ".hero{max-width:760px;margin:0 auto;padding:28px;background:#1e293b;border-radius:14px;border:1px solid #334155;}"
            "h1{margin:0 0 8px 0;font-size:32px;color:#38bdf8;}"
            "p{line-height:1.5;color:#cbd5e1;}"
            ".grid{display:grid;grid-template-columns:1fr 1fr 1fr;gap:14px;margin-top:20px;}"
            ".card{padding:16px;background:#0f172a;border:1px solid #334155;border-radius:10px;}"
            ".card h3{margin:0 0 6px 0;color:#7dd3fc;font-size:16px;}"
            ".badge{display:inline-block;padding:4px 10px;border-radius:999px;background:#0369a1;color:#fff;font-size:12px;}"
            "#js-status{margin-top:16px;padding:10px 14px;background:#064e3b;border-radius:8px;color:#a7f3d0;}"
            "</style></head><body>"
            "<div class=\"hero\">"
            "<span class=\"badge\">" BRWSR_NAME " " BRWSR_VERSION "</span>"
            "<h1>brwsr — Minimal Modern Web Browser</h1>"
            "<p>Built in C++20 for Linux and krnl with HTML5, CSS3 Flexbox &amp; Grid, GPU OpenGL + Software rendering, and embedded rivr ES6+ SSA JIT.</p>"
            "<div class=\"grid\">"
            "<div class=\"card\"><h3>Layout</h3><p>Block, Inline, Flexbox, Grid, Tables, and Positioning.</p></div>"
            "<div class=\"card\"><h3>Graphics</h3><p>OpenGL batched compositor with deterministic software fallback.</p></div>"
            "<div class=\"card\"><h3>Scripting</h3><p>rivr SSA JIT engine with live DOM bindings.</p></div>"
            "</div>"
            "<div id=\"js-status\">JavaScript initializing...</div>"
            "</div>"
            "<script>"
            "var el = document.getElementById('js-status');"
            "if (el) { el.textContent = 'rivr ES6+ JIT active — DOM ready (2 + 2 = ' + (2 + 2) + ')'; }"
            "</script>"
            "</body></html>";
    }
    r.body.assign(html.begin(), html.end());
    return r;
}

HttpResponse HttpClient::fetch_data(const Url& url) {
    HttpResponse r;
    r.final_url = url;
    if (!decode_data_url(url.path, r.content_type, r.body)) {
        r.error = "Malformed data: URL";
        return r;
    }
    r.status = 200;
    return r;
}

HttpResponse HttpClient::fetch_file(const Url& url) {
    HttpResponse r;
    r.final_url = url;
    std::string fpath = Url::percent_decode(url.path);
#ifdef _WIN32
    // A local drive URL such as file:///C:/page.html has a leading slash.
    if (fpath.size() >= 4 && fpath[0] == '/' && is_ascii_alpha(fpath[1]) &&
        fpath[2] == ':' && fpath[3] == '/') fpath.erase(0, 1);
#endif
    FILE* fp = std::fopen(fpath.c_str(), "rb");
    if (!fp) {
        r.status = 404;
        r.error = "Cannot open file: " + fpath;
        return r;
    }
    struct stat st{};
    const int fd = ::fileno(fp);
    if (fd < 0 || ::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        std::fclose(fp);
        r.status = 403;
        r.error = "Refusing to read non-regular file: " + fpath;
        return r;
    }
    static constexpr uint64_t kMaxFileReadBytes = 256ULL * 1024ULL * 1024ULL;
    if (st.st_size < 0 || static_cast<uint64_t>(st.st_size) > kMaxFileReadBytes ||
        static_cast<uint64_t>(st.st_size) > static_cast<uint64_t>(SIZE_MAX)) {
        std::fclose(fp);
        r.status = 413;
        r.error = "File exceeds maximum allowed size: " + fpath;
        return r;
    }
    const size_t sz = static_cast<size_t>(st.st_size);
    if (sz > 0) {
        r.body.resize(sz);
        size_t total = 0;
        while (total < sz) {
            size_t got = std::fread(r.body.data() + total, 1, sz - total, fp);
            if (got == 0) break;
            total += got;
        }
        r.body.resize(total);
    }
    std::fclose(fp);
    r.status = 200;
    r.content_type = guess_mime(fpath);
    return r;
}

// ---------------------------------------------------------------------------
// RFC 6265bis Cookie Jar (Domain-Suffix Indexed + Debounced Persistence)
// ---------------------------------------------------------------------------

void HttpClient::store_set_cookie(const Url& url, std::string_view set_cookie_header, bool cross_site) {
    store_set_cookie_impl(url, set_cookie_header, false, cross_site);
}

void HttpClient::set_cookie_from_js(const Url& url, std::string_view set_cookie_str) {
    store_set_cookie_impl(url, set_cookie_str, true, false);
}

void HttpClient::store_set_cookie_impl(const Url& url, std::string_view set_cookie_header, bool from_js,
                                       bool cross_site) {
    size_t semi = set_cookie_header.find(';');
    std::string_view pair = trim_view(semi == std::string_view::npos ? set_cookie_header
                                                                      : set_cookie_header.substr(0, semi));
    size_t eq = pair.find('=');
    if (eq == std::string_view::npos || eq == 0) return;

    StoredCookie c;
    c.name = trim(pair.substr(0, eq));
    c.value = trim(pair.substr(eq + 1));
    if (c.name.empty() || has_ctl_chars(c.name) || has_ctl_chars(c.value)) return;
    if (c.name.size() + c.value.size() > kMaxCookieBytes) return;

    std::string req_host = ascii_lower(url.host);
    const bool req_secure = (url.scheme == "https" || url.scheme == "wss");
    c.domain = req_host;
    c.host_only = true;
    if (!url.path.empty() && url.path[0] == '/') {
        size_t last_sl = url.path.rfind('/');
        c.path = (last_sl > 0) ? url.path.substr(0, last_sl) : "/";
    } else {
        c.path = "/";
    }

    bool has_domain_attr = false;
    bool has_path_attr = false;
    bool has_max_age = false;
    int64_t max_age_val = 0;
    bool has_expires = false;
    int64_t expires_val = 0;

    size_t pos = (semi == std::string_view::npos) ? set_cookie_header.size() : semi + 1;
    while (pos < set_cookie_header.size()) {
        size_t next = set_cookie_header.find(';', pos);
        std::string_view attr = trim_view(next == std::string_view::npos
                                              ? set_cookie_header.substr(pos)
                                              : set_cookie_header.substr(pos, next - pos));
        pos = (next == std::string_view::npos) ? set_cookie_header.size() : next + 1;
        if (attr.empty()) continue;

        size_t aeq = attr.find('=');
        std::string_view aname = trim_view(aeq == std::string_view::npos ? attr : attr.substr(0, aeq));
        std::string_view aval = (aeq == std::string_view::npos) ? std::string_view{} : trim_view(attr.substr(aeq + 1));

        if (ascii_ieq(aname, "domain") && !aval.empty()) {
            has_domain_attr = true;
            if (aval.front() == '.') aval.remove_prefix(1);
            std::string d = host_to_ascii(aval);
            if (d.empty()) d = ascii_lower(aval);
            if (!d.empty()) {
                c.domain = req_host;
                c.host_only = true;
                if (host_is_ip_literal(req_host) || is_public_suffix(d)) {
                    // RFC 6265bis 5.7: an IP or public suffix only ever names the host itself
                    if (d != req_host) return;
                } else {
                    if (d != req_host && !(req_host.size() > d.size() && req_host.ends_with(d) &&
                                           req_host[req_host.size() - d.size() - 1] == '.')) return;
                    c.domain = std::move(d);
                    c.host_only = false;
                }
            }
        } else if (aval.size() > kMaxCookieAttrBytes) {
            continue; // RFC 6265bis 5.6: oversized attribute values are ignored
        } else if (ascii_ieq(aname, "path") && !aval.empty() && aval.front() == '/') {
            has_path_attr = true;
            c.path = std::string(aval);
        } else if (ascii_ieq(aname, "max-age") && !aval.empty()) {
            int64_t ma = 0;
            if (parse_i64(aval, ma)) {
                has_max_age = true;
                max_age_val = ma;
            }
        } else if (ascii_ieq(aname, "expires") && !aval.empty()) {
            int64_t ep = 0;
            if (parse_http_date(aval, ep)) {
                has_expires = true;
                expires_val = ep;
            }
        } else if (ascii_ieq(aname, "secure")) {
            c.secure = true;
        } else if (ascii_ieq(aname, "httponly")) {
            c.http_only = true;
        } else if (ascii_ieq(aname, "samesite") && !aval.empty()) {
            if (ascii_ieq(aval, "strict")) c.same_site = CookieSameSite::Strict;
            else if (ascii_ieq(aval, "lax")) c.same_site = CookieSameSite::Lax;
            else if (ascii_ieq(aval, "none")) c.same_site = CookieSameSite::None;
        }
    }

    if (from_js && c.http_only) return;
    if (cross_site && c.same_site != CookieSameSite::None) return;
    if (c.secure && !req_secure) return;
    if (c.same_site == CookieSameSite::None && !c.secure) return;
    if (ascii_istarts_with(c.name, "__secure-")) {
        if (!c.secure || !req_secure) return;
    }
    if (ascii_istarts_with(c.name, "__host-")) {
        if (!c.secure || !req_secure || has_domain_attr || !has_path_attr || c.path != "/") return;
    }

    const int64_t now = current_epoch_sec();
    bool expired = false;
    if (has_max_age) {
        if (max_age_val <= 0) {
            expired = true;
        } else {
            c.persistent = true;
            c.expires_epoch = (max_age_val > INT64_MAX - now) ? INT64_MAX : (now + max_age_val);
        }
    } else if (has_expires) {
        if (expires_val <= now) {
            expired = true;
        } else {
            c.persistent = true;
            c.expires_epoch = expires_val;
        }
    }

#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_cookie_mu);
#endif
    c.last_access = ++_cookie_clock;
    const std::string domain = c.domain;
    auto& bucket = _cookies_by_domain[domain];
    for (auto it = bucket.begin(); it != bucket.end(); ++it) {
        if (it->name == c.name && it->path == c.path) {
            if (from_js && it->http_only) return;
            if (it->secure && !req_secure) return;
            if (expired) {
                bucket.erase(it);
                adjust_cookie_count_locked(domain, -1);
                if (bucket.empty()) _cookies_by_domain.erase(domain);
            } else {
                *it = std::move(c);
            }
            _cookies_dirty = true;
            return;
        }
    }
    if (!expired) {
        bucket.push_back(std::move(c));
        _cookies_dirty = true;
        enforce_cookie_limits_locked(domain, adjust_cookie_count_locked(domain, 1));
    } else if (bucket.empty()) {
        _cookies_by_domain.erase(c.domain);
    }
}

// Site key of the per-site cookie limit: a public suffix or IP host counts on its own.
static std::string cookie_site(const std::string& domain) {
    std::string site = registrable_domain(domain);
    return site.empty() ? domain : site;
}

// Returns the new number of cookies of the site `domain` belongs to.
size_t HttpClient::adjust_cookie_count_locked(const std::string& domain, ptrdiff_t delta) {
    _cookie_total += static_cast<size_t>(delta);
    const std::string site = cookie_site(domain);
    const size_t n = _cookies_per_site[site] += static_cast<size_t>(delta);
    if (n == 0) _cookies_per_site.erase(site);
    return n;
}

// RFC 6265bis 5.7: expired cookies go first, then non-secure ones, then the least recently used.
// Evicts below the limit, so a full jar is not scanned again for every new cookie.
void HttpClient::evict_cookies_locked(const std::string& site, size_t keep) {
    const int64_t now = current_epoch_sec();
    struct Rank {
        bool live = false;
        bool secure = false;
        uint64_t last_access = 0;
        bool operator<(const Rank& o) const {
            if (live != o.live) return live < o.live;
            if (secure != o.secure) return secure < o.secure;
            return last_access < o.last_access;
        }
        bool operator<=(const Rank& o) const { return !(o < *this); }
    };
    auto rank = [now](const StoredCookie& c) {
        return Rank{!c.persistent || c.expires_epoch > now, c.secure, c.last_access};
    };
    std::vector<std::string> domains;
    std::vector<Rank> order;
    for (const auto& kv : _cookies_by_domain) {
        if (!site.empty() && (!kv.first.ends_with(site) || cookie_site(kv.first) != site)) continue;
        domains.push_back(kv.first);
        for (const auto& c : kv.second) order.push_back(rank(c));
    }
    if (order.size() <= keep) return;
    const size_t excess = order.size() - keep;
    std::nth_element(order.begin(), order.begin() + static_cast<ptrdiff_t>(excess - 1), order.end());
    const Rank last = order[excess - 1];
    for (const auto& d : domains) {
        auto it = _cookies_by_domain.find(d);
        auto& bucket = it->second;
        const size_t before = bucket.size();
        bucket.erase(std::remove_if(bucket.begin(), bucket.end(),
                                    [&](const StoredCookie& c) { return rank(c) <= last; }), bucket.end());
        if (bucket.size() != before)
            adjust_cookie_count_locked(d, static_cast<ptrdiff_t>(bucket.size()) - static_cast<ptrdiff_t>(before));
        if (bucket.empty()) _cookies_by_domain.erase(it);
    }
    _cookies_dirty = true;
}

void HttpClient::enforce_cookie_limits_locked(const std::string& domain, size_t site_count) {
    if (site_count > kMaxCookiesPerSite) evict_cookies_locked(cookie_site(domain), kKeepCookiesPerSite);
    if (_cookie_total > kMaxCookiesTotal) evict_cookies_locked({}, kKeepCookiesTotal);
}

std::string HttpClient::cookie_header_for_js(const Url& url) const {
    std::string req_host = ascii_lower(url.host);
    std::string_view req_path = url.path.empty() ? std::string_view("/") : std::string_view(url.path);
    const bool is_secure = (url.scheme == "https" || url.scheme == "wss");
    const int64_t now = current_epoch_sec();

    std::string cookie_hdr;
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_cookie_mu);
#endif
    if (_cookies_by_domain.empty() || req_host.empty()) return cookie_hdr;

    std::vector<const StoredCookie*> matched;
    std::string suffix = req_host;
    bool exact_host = true;
    for (;;) {
        auto bit = _cookies_by_domain.find(suffix);
        if (bit != _cookies_by_domain.end()) {
            for (const auto& c : bit->second) {
                if (c.persistent && c.expires_epoch <= now) continue;
                if (c.host_only && !exact_host) continue;
                if (c.http_only) continue;
                if (c.secure && !is_secure) continue;
                bool path_ok = (req_path == c.path) ||
                               (req_path.size() > c.path.size() &&
                                req_path.substr(0, c.path.size()) == c.path &&
                                (c.path.back() == '/' || req_path[c.path.size()] == '/'));
                if (!path_ok) continue;
                matched.push_back(&c);
            }
        }
        size_t dot = suffix.find('.');
        if (dot == std::string::npos || dot + 1 >= suffix.size()) break;
        suffix.erase(0, dot + 1);
        exact_host = false;
    }
    // RFC 6265bis §5.4: more-specific (longer) cookie paths precede shorter paths.
    std::stable_sort(matched.begin(), matched.end(), [](const StoredCookie* a, const StoredCookie* b) {
        return a->path.size() > b->path.size();
    });
    for (const StoredCookie* c : matched) {
        if (!cookie_hdr.empty()) cookie_hdr += "; ";
        cookie_hdr += c->name + "=" + c->value;
    }
    return cookie_hdr;
}

std::string HttpClient::build_cookie_header(const Url& url, bool for_js,
                                            bool is_same_site, bool is_top_level_nav) {
    std::string req_host = ascii_lower(url.host);
    std::string_view req_path = url.path.empty() ? std::string_view("/") : std::string_view(url.path);
    const bool is_secure = (url.scheme == "https" || url.scheme == "wss");
    const int64_t now = current_epoch_sec();

    std::string cookie_hdr;
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_cookie_mu);
#endif
    if (_cookies_by_domain.empty() || req_host.empty()) return cookie_hdr;

    // Walk domain suffixes: e.g. "a.b.example.com" -> "b.example.com" -> "example.com"
    std::string suffix = req_host;
    bool exact_host = true;
    for (;;) {
        auto bit = _cookies_by_domain.find(suffix);
        if (bit != _cookies_by_domain.end()) {
            auto& bucket = bit->second;
            for (size_t i = 0; i < bucket.size(); ) {
                auto& c = bucket[i];
                if (c.persistent && c.expires_epoch <= now) {
                    bucket.erase(bucket.begin() + static_cast<ptrdiff_t>(i));
                    adjust_cookie_count_locked(suffix, -1);
                    _cookies_dirty = true;
                    continue;
                }
                ++i;
                if (c.host_only && !exact_host) continue;
                if (for_js && c.http_only) continue;
                if (c.secure && !is_secure) continue;
                if (!for_js && !is_same_site) {
                    if (c.same_site == CookieSameSite::Strict) continue;
                    if (c.same_site == CookieSameSite::Lax && !is_top_level_nav) continue;
                }
                bool path_ok = (req_path == c.path) ||
                               (req_path.size() > c.path.size() &&
                                req_path.substr(0, c.path.size()) == c.path &&
                                (c.path.back() == '/' || req_path[c.path.size()] == '/'));
                if (!path_ok) continue;
                c.last_access = ++_cookie_clock;
                if (!cookie_hdr.empty()) cookie_hdr += "; ";
                cookie_hdr += c.name + "=" + c.value;
            }
            if (bucket.empty()) _cookies_by_domain.erase(bit);
        }
        size_t dot = suffix.find('.');
        if (dot == std::string::npos || dot + 1 >= suffix.size()) break;
        suffix.erase(0, dot + 1);
        exact_host = false;
    }
    return cookie_hdr;
}

void HttpClient::set_cookies_path(std::string path) {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_cookie_mu);
#endif
    _cookies_path = std::move(path);
}

bool HttpClient::flush_cookies(bool force) {
    std::string path;
    {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(_cookie_mu);
#endif
        if (!_cookies_dirty || _cookies_path.empty()) return false;
        const int64_t now_ms = monotonic_ms();
        if (!force && (now_ms - _last_cookie_flush_ms) < 5000) return false;
        path = _cookies_path;
    }
    return save_cookies(path);
}

bool HttpClient::save_cookies(const std::string& path) const {
#ifndef BRWSR_KRNL
    if (path.empty()) return false;
    const int64_t now = current_epoch_sec();
    std::string out = "# brwsr-cookies-v1\n";
    {
        std::lock_guard<std::mutex> lk(_cookie_mu);
        // Least recently used first, so load order restores the eviction order.
        std::vector<const StoredCookie*> order;
        for (const auto& kv : _cookies_by_domain) {
            for (const auto& c : kv.second) {
                if (c.persistent && c.expires_epoch > now) order.push_back(&c);
            }
        }
        std::sort(order.begin(), order.end(), [](const StoredCookie* a, const StoredCookie* b) {
            return a->last_access < b->last_access;
        });
        for (const StoredCookie* cp : order) {
            const StoredCookie& c = *cp;
            out += escape_cookie_field(c.domain);
            out.push_back('\t');
            out.push_back(c.host_only ? '1' : '0');
            out.push_back('\t');
            out += escape_cookie_field(c.path);
            out.push_back('\t');
            out.push_back(c.secure ? '1' : '0');
            out.push_back('\t');
            out.push_back(c.http_only ? '1' : '0');
            out.push_back('\t');
            out += std::to_string(static_cast<unsigned>(c.same_site));
            out.push_back('\t');
            out += std::to_string(c.expires_epoch);
            out.push_back('\t');
            out += escape_cookie_field(c.name);
            out.push_back('\t');
            out += escape_cookie_field(c.value);
            out.push_back('\n');
        }
        _cookies_dirty = false;
        _last_cookie_flush_ms = monotonic_ms();
    }
    size_t sl = path.rfind('/');
    if (sl != std::string::npos && sl > 0) mkdir_p(path.substr(0, sl));
    return atomic_write_file(path, reinterpret_cast<const uint8_t*>(out.data()), out.size(), 0600);
#else
    (void)path;
    return false;
#endif
}

bool HttpClient::load_cookies(const std::string& path) {
#ifndef BRWSR_KRNL
    if (path.empty()) return false;
    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;

    const int64_t now = current_epoch_sec();
    std::vector<StoredCookie> loaded;
    std::string row;
    // Read line by line so an oversized jar still yields its cookies; limits are applied below.
    for (int ch = 0; ch != EOF;) {
        row.clear();
        bool too_long = false;
        while ((ch = std::fgetc(fp)) != EOF && ch != '\n') {
            if (row.size() < kMaxCookieRowBytes) row.push_back(static_cast<char>(ch));
            else too_long = true;
        }
        if (too_long) continue;
        std::string_view line(row);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty() || line[0] == '#') continue;

        std::vector<std::string_view> cols;
        size_t fpos = 0;
        while (fpos <= line.size()) {
            size_t tab = line.find('\t', fpos);
            if (tab == std::string_view::npos) {
                cols.push_back(line.substr(fpos));
                break;
            }
            cols.push_back(line.substr(fpos, tab - fpos));
            fpos = tab + 1;
        }
        if (cols.size() != 9) continue;

        int64_t exp = 0;
        int ss_int = 0;
        if (!parse_i64(cols[6], exp) || exp <= now) continue;
        if (!parse_int(cols[5], ss_int) || ss_int < 0 || ss_int > 2) ss_int = 0;

        StoredCookie c;
        c.domain = ascii_lower(unescape_cookie_field(cols[0]));
        c.host_only = (cols[1] == "1");
        c.path = unescape_cookie_field(cols[2]);
        c.secure = (cols[3] == "1");
        c.http_only = (cols[4] == "1");
        c.same_site = static_cast<CookieSameSite>(ss_int);
        c.expires_epoch = exp;
        c.persistent = true;
        c.name = unescape_cookie_field(cols[7]);
        c.value = unescape_cookie_field(cols[8]);
        if (c.name.empty() || c.domain.empty() || c.path.empty()) continue;
        if (!c.host_only && (host_is_ip_literal(c.domain) || is_public_suffix(c.domain))) continue;
        loaded.push_back(std::move(c));
    }
    std::fclose(fp);

    std::lock_guard<std::mutex> lk(_cookie_mu);
    _cookies_path = path;
    _cookies_dirty = false;
    for (auto& c : loaded) {
        c.last_access = ++_cookie_clock;
        auto& bucket = _cookies_by_domain[c.domain];
        bool updated = false;
        for (auto& ex : bucket) {
            if (ex.name == c.name && ex.path == c.path) {
                ex = std::move(c);
                updated = true;
                break;
            }
        }
        if (!updated) {
            const std::string domain = c.domain;
            bucket.push_back(std::move(c));
            enforce_cookie_limits_locked(domain, adjust_cookie_count_locked(domain, 1));
        }
    }
    _last_cookie_flush_ms = monotonic_ms();
    return true;
#else
    (void)path;
    return false;
#endif
}

void HttpClient::clear_cookies() {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_cookie_mu);
#endif
    _cookies_by_domain.clear();
    _cookies_per_site.clear();
    _cookie_total = 0;
    _cookies_dirty = true;
}

size_t HttpClient::cookie_count() const {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_cookie_mu);
#endif
    size_t n = 0;
    for (const auto& kv : _cookies_by_domain) n += kv.second.size();
    return n;
}

// ---------------------------------------------------------------------------
// RFC 6797 HSTS Store wrappers on HttpClient
// ---------------------------------------------------------------------------

bool HttpClient::record_hsts(const Url& url, std::string_view header) {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_hsts_mu);
#endif
    return _hsts.process_header(url, header, current_epoch_sec());
}

bool HttpClient::hsts_should_upgrade(std::string_view host) const {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_hsts_mu);
#endif
    return _hsts.should_upgrade(host, current_epoch_sec());
}

bool HttpClient::hsts_upgrade_url(Url& url) const {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_hsts_mu);
#endif
    return _hsts.upgrade_url(url, current_epoch_sec());
}

void HttpClient::clear_hsts() {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_hsts_mu);
#endif
    _hsts.clear();
}

size_t HttpClient::hsts_count() const {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_hsts_mu);
#endif
    return _hsts.size();
}

std::string HttpClient::serialize_hsts() const {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_hsts_mu);
#endif
    return _hsts.serialize(current_epoch_sec());
}

size_t HttpClient::deserialize_hsts(std::string_view data) {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_hsts_mu);
#endif
    return _hsts.deserialize(data, current_epoch_sec());
}

bool HttpClient::save_hsts(const std::string& path) const {
#ifndef BRWSR_KRNL
    if (path.empty()) return false;
    const std::string data = serialize_hsts();
    const std::string tmp = path + ".tmp";
    FILE* fp = std::fopen(tmp.c_str(), "wb");
    if (!fp) return false;
    const bool ok = (data.empty() || std::fwrite(data.data(), 1, data.size(), fp) == data.size()) &&
                    std::fflush(fp) == 0;
    const int closed = std::fclose(fp);
    if (!ok || closed != 0) {
        std::remove(tmp.c_str());
        return false;
    }
    return std::rename(tmp.c_str(), path.c_str()) == 0;
#else
    (void)path;
    return false;
#endif
}

bool HttpClient::load_hsts(const std::string& path) {
#ifndef BRWSR_KRNL
    if (path.empty()) return false;
    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;
    std::string data;
    char buf[4096];
    constexpr size_t kMaxHstsFileBytes = 1u << 20;
    while (data.size() < kMaxHstsFileBytes) {
        const size_t n = std::fread(buf, 1, sizeof(buf), fp);
        if (n == 0) break;
        const size_t keep = std::min(n, kMaxHstsFileBytes - data.size());
        data.append(buf, keep);
    }
    std::fclose(fp);
    deserialize_hsts(data);
    return true;
#else
    (void)path;
    return false;
#endif
}

// ---------------------------------------------------------------------------
// Core HTTP/1.1 + Multiplexed HTTP/2 + HTTP/3 Fetch Implementation
// ---------------------------------------------------------------------------

// The one builder of request headers, in HTTP/1 spelling; to_h2_headers() adapts the result.
HttpHeaderList HttpClient::build_request_headers(const Hop& hop) {
    static constexpr std::string_view kManaged[] = {"host", "content-length", "connection", "keep-alive",
                                                    "transfer-encoding", "upgrade", "te"};
    HttpHeaderList custom, out;
    for (const auto& kv : hop.headers) {
        if (!is_valid_http_token(kv.first) || has_ctl_chars(kv.second)) continue;
        const std::string lk = ascii_lower(kv.first);
        if (std::find(std::begin(kManaged), std::end(kManaged), lk) != std::end(kManaged) ||
            ascii_istarts_with(lk, "proxy-") || (lk == "accept-encoding" && !hop.stream)) continue;
        custom.push_back(kv);
    }
    auto given = [&](std::string_view name) {
        return std::any_of(custom.begin(), custom.end(), [&](const auto& kv) { return ascii_ieq(kv.first, name); });
    };
    auto add = [&](const char* name, std::string value) {
        if (!given(name)) out.emplace_back(name, std::move(value));
    };
    add("User-Agent", user_agent());
    if (hop.stream) {
        add("Accept", "*/*");
        add("Accept-Encoding", "identity");
    } else {
        add("Accept", hop.xhr ? kAcceptXhr : kAcceptDocument);
        add("Accept-Language", accept_language());
        add("Accept-Encoding", kAcceptEncodingHeader);
        if (hop.mode == RequestMode::Navigate) add("Upgrade-Insecure-Requests", "1");
    }
    if (is_trustworthy_url(hop.url)) {
        out.emplace_back("Sec-Fetch-Dest", fetch_destination_name(hop.destination));
        out.emplace_back("Sec-Fetch-Mode", fetch_mode_name(hop.mode));
        out.emplace_back("Sec-Fetch-Site", hop.fetch_site);
    }
    if (hop.credentials && !given("cookie")) {
        std::string cookies = build_cookie_header(hop.url, false, hop.same_site, allows_lax_cookies(hop));
        if (!cookies.empty()) add("Cookie", std::move(cookies));
    }
    if (!hop.body.empty()) add("Content-Type", hop.stream ? "application/octet-stream" : "text/plain;charset=UTF-8");
    out.insert(out.end(), std::make_move_iterator(custom.begin()), std::make_move_iterator(custom.end()));
    if (!hop.body.empty() || hop.method == "POST" || hop.method == "PUT" || hop.method == "PATCH")
        out.emplace_back("Content-Length", std::to_string(hop.body.size()));
    return out;
}

static std::string url_authority(const Url& url) {
    const uint16_t port = url.effective_port();
    if (port == (url.scheme == "https" ? 443 : 80)) return url.bracketed_host();
    return url.bracketed_host() + ":" + std::to_string(port);
}

HttpHeaderList HttpClient::to_h2_headers(HttpHeaderList headers, const Hop& hop) {
    HttpHeaderList out;
    out.reserve(headers.size() + 5);
    out.emplace_back(":method", hop.method);
    out.emplace_back(":scheme", hop.url.scheme);
    out.emplace_back(":authority", url_authority(hop.url));
    out.emplace_back(":path", hop.url.request_target());
    bool has_priority = false;
    for (auto& kv : headers) {
        if (kv.first.empty() || kv.first[0] == ':') continue; // reject pseudo-header injection
        if (!is_valid_http_token(kv.first) || has_ctl_chars(kv.second)) continue;
        std::string name = ascii_lower(kv.first);
        // RFC 9113 §8.2.2: strip connection-specific headers, host, and content-length
        if (name == "content-length" || name == "host" || name == "connection" ||
            name == "keep-alive" || name == "proxy-connection" ||
            name == "transfer-encoding" || name == "upgrade") {
            continue;
        }
        if (name == "te" && !ascii_ieq(trim_view(kv.second), "trailers")) continue;
        has_priority = has_priority || name == "priority";
        out.emplace_back(std::move(name), std::move(kv.second));
    }
    if (!has_priority) out.emplace_back("priority", resolve_h2_priority_header(hop.url, hop.xhr, hop.priority));
    return out;
}

static std::string serialize_h1_request(const HttpHeaderList& headers, const HttpClient::Hop& hop) {
    std::string req = hop.method + " " + hop.url.request_target() + " HTTP/1.1\r\nHost: " + url_authority(hop.url) + "\r\n";
    for (const auto& kv : headers) req += kv.first + ": " + kv.second + "\r\n";
    req += "Connection: keep-alive\r\n\r\n";
    req.append(hop.body.data(), hop.body.size());
    return req;
}

// Stores cookies and Alt-Svc, and combines the remaining fields; false if they contradict each other.
bool HttpClient::absorb_response_headers(const Hop& hop, const HttpHeaderList& fields,
                                         std::unordered_map<std::string, std::string>& headers,
                                         std::vector<std::string>* set_cookies) {
    headers.clear();
    for (const auto& kv : fields) {
        const std::string name = ascii_lower(kv.first);
        if (name.empty() || name[0] == ':') continue;
        if (name == "set-cookie") {
            if (hop.credentials) store_set_cookie(hop.url, kv.second, !hop.same_site && !is_top_level_navigation(hop));
            if (set_cookies) set_cookies->push_back(kv.second);
            continue;
        }
        if (name == "alt-svc") record_alt_svc(hop.url, kv.second);
        if (!add_response_header(headers, name, kv.second)) {
            headers.clear();
            return false;
        }
    }
    // RFC 6797 §8.1: process only the first Strict-Transport-Security header on HTTPS responses.
    if (hop.url.scheme == "https") {
        if (auto sts = headers.find("strict-transport-security"); sts != headers.end()) {
            record_hsts(hop.url, sts->second);
        }
    }
    return true;
}

// The one conversion from a finished exchange to HttpResponse. With `error` set the body is incomplete:
// an unencoded part is kept for documents, but the response is never ok() and so never cached.
HttpResponse HttpClient::finish_response(const Hop& hop, int status, const HttpHeaderList& fields,
                                         std::vector<uint8_t> body, std::string error) {
    HttpResponse r;
    r.final_url = hop.url;
    r.status = status;
    r.error = std::move(error);
    if (!absorb_response_headers(hop, fields, r.headers, &r.set_cookies)) {
        r.error = "Conflicting Location headers";
        return r;
    }
    if (auto ct = r.headers.find("content-type"); ct != r.headers.end()) r.content_type = ct->second;
    r.body = std::move(body);
    if (g_steps) g_steps->encoded_size = r.body.size();
    if (auto ce = r.headers.find("content-encoding"); ce != r.headers.end()) {
        if (!r.error.empty()) {
            r.body.clear();
        } else if (!decompress_body(ce->second, r.body)) {
            r.body.clear();
            r.error = "Content decoding failed";
        }
    }
    return r;
}

// RFC 9113 §8.1.1: a Content-Length that differs from the DATA received makes the response malformed.
static bool h2_length_matches(const HttpHeaderList& fields, int status, std::string_view method, uint64_t received) {
    if (ascii_ieq(method, "HEAD") || status == 204 || status == 304) return true;
    int64_t length = -1;
    return parse_content_length(fields, length) && (length < 0 || static_cast<uint64_t>(length) == received);
}

HttpResponse HttpClient::finish_h2_response(const Hop& hop, H2ExchangeResult& x) {
    if (x.error.empty() && x.status < 200) x.error = "Malformed HTTP response"; // ended after an interim response
    if (!x.error.empty()) return *failed_response(hop.url, std::move(x.error));
    if (g_steps) g_steps->request_start = x.sent_ms, g_steps->response_start = x.head_ms, g_steps->protocol = "h2";
    const bool complete = h2_length_matches(x.headers, x.status, hop.method, x.body.size());
    return finish_response(hop, x.status, x.headers, std::move(x.body),
                           complete ? std::string() : "Truncated HTTP response");
}

HttpResponse HttpClient::fetch_http(const Hop& hop, const CancelToken& cancel) {
    const Url& url = hop.url;
    const std::string& meth = hop.method;
    const std::string_view req_body = hop.body;
    HttpResponse r;
    r.final_url = url;
    if (cancel.is_cancelled()) {
        r.error = "HTTP request cancelled";
        return r;
    }

    constexpr int kIdleStallMs = 10000;
    const int64_t total_deadline_ms = g_active_request_deadline_ms; // 0 = no total cap (idle-stall only)
    auto effective_timeout_ms = [&](int cap_ms) -> int {
        int want = cap_ms;
        if (total_deadline_ms > 0) {
            int rem = static_cast<int>(total_deadline_ms - monotonic_ms());
            if (rem <= 0) return 0;
            if (rem < want) want = rem;
        }
        return want;
    };

    const bool use_tls = (url.scheme == "https");
    const uint16_t port = url.effective_port();
    const std::string origin_key = url.scheme + "://" + ascii_lower(url.host) + ":" + std::to_string(port);
    const bool idempotent = ascii_ieq(meth, "GET") || ascii_ieq(meth, "HEAD");

    if (!is_valid_http_token(meth) || has_ctl_chars(url.request_target()) || has_ctl_chars(url.host)) {
        r.error = "Invalid HTTP request";
        return r;
    }

    auto build_h2_headers = [&]() { return to_h2_headers(build_request_headers(hop), hop); };
    auto finalize_h2_response = [&](H2ExchangeResult& h2res) { return finish_h2_response(hop, h2res); };

#ifndef BRWSR_KRNL
    // -----------------------------------------------------------------------
    // 1. True Multiplexed HTTP/2 Path (Linux/POSIX): share ONE TLS+H2 session
    //    across all concurrent requests to the same https://origin:port!
    // -----------------------------------------------------------------------
    if (use_tls && _pool) {
        const auto may_repeat = [&](const H2ExchangeResult& e) { return (e.unprocessed || (e.retryable && idempotent)) && !cancel.is_cancelled(); };
        for (int h2_try = 0; h2_try < 2; ++h2_try) {
            bool is_leader = false;
            auto sess = _pool->acquire_h2_or_lead(origin_key, cancel, is_leader);
            if (sess) {
                H2HeaderList h2hdrs = build_h2_headers();
                H2ExchangeResult h2res = sess->request(
                    h2hdrs,
                    reinterpret_cast<const uint8_t*>(req_body.data()), req_body.size(),
                    cancel, kIdleStallMs, total_deadline_ms);
                if (may_repeat(h2res) && h2_try == 0) {
                    continue;
                }
                return finalize_h2_response(h2res);
            }

            if (is_leader) {
                // Ensure we always release connecting_h2_origins even on early exit!
                bool settled = false;
                struct LeaderGuard {
                    ConnPool* pool;
                    std::string key;
                    bool* settled_ptr;
                    ~LeaderGuard() {
                        if (!*settled_ptr && pool) pool->mark_non_h2_and_finish_lead(key, true, false);
                    }
                } lead_guard{_pool.get(), origin_key, &settled};

                // Explicit opt-in experimental HTTP/3 (QUIC UDP) probe: disabled by default so
                // Alt-Svc origins never suffer a 350 ms probe stall before falling back to H2/H1.
                AltSvcEndpoint alt_ep;
                if (_enable_h3_probe.load(std::memory_order_acquire) &&
                    get_alt_svc_h3(url, alt_ep) && !_pool->is_h3_backed_off(origin_key) &&
                    !ConnPool::is_local_host(url.host)) {
                    const std::string h3_host = alt_ep.host.empty() ? url.host : alt_ep.host;
                    const uint16_t h3_port = alt_ep.port ? alt_ep.port : port;
                    H2HeaderList h3_hdrs = build_h2_headers();
                    H3FetchResult h3r = h3_fetch(h3_host, h3_port, h3_hdrs,
                                                 reinterpret_cast<const uint8_t*>(req_body.data()),
                                                 req_body.size(), cancel, 350);
                    if (h3r.error.empty() && h3r.status > 0) {
                        H2ExchangeResult conv;
                        conv.status = h3r.status;
                        conv.headers = std::move(h3r.headers);
                        conv.body = std::move(h3r.body);
                        r = finalize_h2_response(conv);
                        if (g_steps) g_steps->protocol = "h3";
                        return r;
                    }
                    if (!cancel.is_cancelled()) {
                        _pool->mark_h3_failed(origin_key);
                    }
                }

                if (_pool->is_recently_failed(origin_key)) {
                    r.error = "Origin recently unreachable: " + origin_key;
                    return r;
                }
                int conn_to = effective_timeout_ms(5000);
                if (conn_to <= 0) { r.error = "HTTP request timed out"; return r; }

                int cfd = connect_tcp(url.host, port, r.error, conn_to, cancel);
                if (cfd < 0) {
                    if (!cancel.is_cancelled() && (conn_to >= 2000 || r.error.find("DNS") != std::string::npos))
                        _pool->mark_failed(origin_key, url.host);
                    return r;
                }
                int tls_to = effective_timeout_ms(4500);
                if (tls_to <= 0) { sockets::close(cfd); r.error = "HTTP request timed out"; return r; }

                auto ctls = std::make_unique<TlsStream>();
                note_step(&FetchSteps::secure_start);
                if (!ctls->connect(cfd, url.host, r.error, true, port, cancel, tls_to)) {
                    if (!cancel.is_cancelled() && tls_to >= 2000) _pool->mark_failed(origin_key, url.host);
                    ctls->close();
                    sockets::close(cfd);
                    return r;
                }
                note_step(&FetchSteps::connect_end);
                _pool->mark_succeeded(origin_key);

                if (ctls->negotiated_alpn() == "h2") {
                    auto new_sess = H2Session::create(cfd, std::move(ctls));
                    if (new_sess) {
                        _pool->register_h2_session(origin_key, new_sess);
                        settled = true;
                        H2HeaderList h2hdrs = build_h2_headers();
                        H2ExchangeResult h2res = new_sess->request(
                            h2hdrs,
                            reinterpret_cast<const uint8_t*>(req_body.data()), req_body.size(),
                            cancel, kIdleStallMs, total_deadline_ms);
                        if (may_repeat(h2res) && h2_try == 0) continue;
                        return finalize_h2_response(h2res);
                    }
                    sockets::close(cfd);
                    r.error = "Failed to initialize HTTP/2 session";
                    return r;
                }

                // Server negotiated HTTP/1.1: release H2 lead & reuse this TLS socket on the H1 path!
                _pool->mark_non_h2_and_finish_lead(origin_key, true, true);
                settled = true;
                _pool->release(origin_key, cfd, std::move(ctls));
            }
            break;
        }
    }
#endif // !BRWSR_KRNL

    // -----------------------------------------------------------------------
    // 2. HTTP/1.1 Keep-Alive Path (and BRWSR_KRNL single-stream H2 fallback)
    // -----------------------------------------------------------------------
    int fd = -1;
    std::unique_ptr<TlsStream> tls;
    std::unique_ptr<H2ConnState> h2;
    bool reused_conn = false;

    auto close_conn = [&]() {
        if (fd >= 0) set_sock_timeout_ms(fd, 100);
        if (tls) { tls->close(); tls.reset(); }
        h2.reset();
        if (fd >= 0) { sockets::close(fd); fd = -1; }
    };

    auto open_fresh = [&](bool allow_h2 = false) -> bool {
        close_conn();
        reused_conn = false;
        r.error.clear();
        if (cancel.is_cancelled()) { r.error = "HTTP request cancelled"; return false; }
        if (_pool && _pool->is_recently_failed(origin_key)) {
            r.error = "Origin recently unreachable: " + origin_key;
            return false;
        }
        for (int attempt = 0; ; ++attempt) {
            const int conn_to = effective_timeout_ms(5000);
            if (conn_to <= 0) { r.error = "HTTP request timed out"; return false; }
            bool connect_timeout = false;
            fd = connect_tcp(url.host, port, r.error, conn_to, cancel, &connect_timeout);
            if (fd < 0) {
                if (use_tls && attempt == 0 && connect_timeout && !cancel.is_cancelled() &&
                    effective_timeout_ms(5000) > 0) {
                    r.error.clear();
                    continue;
                }
                if (_pool && !cancel.is_cancelled() && (conn_to >= 2000 || r.error.find("DNS") != std::string::npos))
                    _pool->mark_failed(origin_key, url.host);
                return false;
            }
            if (use_tls) {
                const int tls_to = effective_timeout_ms(4500);
                if (tls_to <= 0) { r.error = "HTTP request timed out"; close_conn(); return false; }
                set_sock_timeout_ms(fd, tls_to);
                tls = std::make_unique<TlsStream>();
                note_step(&FetchSteps::secure_start);
                if (!tls->connect(fd, url.host, r.error, allow_h2, port, cancel, tls_to)) {
                    if (attempt == 0 && tls->first_byte_timed_out() && !cancel.is_cancelled() &&
                        effective_timeout_ms(5000) > 0) {
                        close_conn();
                        r.error.clear();
                        continue;
                    }
                    if (_pool && !cancel.is_cancelled() && tls_to >= 2000) _pool->mark_failed(origin_key, url.host);
                    close_conn();
                    return false;
                }
                if (tls->negotiated_alpn() == "h2") {
                    h2 = std::make_unique<H2ConnState>();
                }
            }
            break;
        }
        note_step(&FetchSteps::connect_end);
        if (_pool) _pool->mark_succeeded(origin_key);
        return true;
    };

    if (_pool && _pool->acquire(origin_key, fd, tls, h2)) {
        reused_conn = true;
        if (_on_reuse) _on_reuse();
        if (effective_timeout_ms(5000) <= 0) {
            close_conn();
            r.error = "HTTP request timed out";
            return r;
        }
    } else if (!open_fresh(
#ifdef BRWSR_KRNL
                   true
#else
                   false
#endif
                   )) {
        return r;
    }

#ifdef BRWSR_KRNL
    if (use_tls && tls && tls->negotiated_alpn() == "h2") {
        H2HeaderList h2hdrs = build_h2_headers();
        H2ExchangeResult h2res;
        bool can_reuse_h2 = false;
        bool completed_as_h2 = false;
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (!h2) h2 = std::make_unique<H2ConnState>();
            can_reuse_h2 = false;
            h2res = h2_perform_stream(
                *h2, h2hdrs,
                reinterpret_cast<const uint8_t*>(req_body.data()), req_body.size(),
                [&](uint8_t* dst, size_t n) -> ssize_t { return tls->read(dst, n); },
                [&](const uint8_t* src, size_t n) -> bool {
                    size_t sent = 0;
                    while (sent < n) {
                        ssize_t w = tls->write(src + sent, n - sent);
                        if (w <= 0) return false;
                        sent += static_cast<size_t>(w);
                    }
                    return true;
                },
                can_reuse_h2);
            if (!h2res.error.empty() && h2res.status == 0 && reused_conn && idempotent && attempt == 0 && open_fresh(true)) {
                if (use_tls && tls && tls->negotiated_alpn() == "h2") continue;
                break;
            }
            completed_as_h2 = true;
            break;
        }
        if (completed_as_h2) {
            if (can_reuse_h2 && _pool) {
                _pool->release(origin_key, fd, std::move(tls), std::move(h2));
                fd = -1;
            } else {
                close_conn();
            }
            return finalize_h2_response(h2res);
        }
    }
#endif

    if (g_steps) g_steps->protocol = "http/1.1";
    const std::string req = serialize_h1_request(build_request_headers(hop), hop);
    const size_t body_budget = max_buffered_body_bytes();
    std::vector<uint8_t> body;
    bool cancelled = false, timed_out = false, too_large = false;
    H1Exchange x;
    bool unclear = false; // no regular end of the connection, which confirms what had arrived before
    const auto confirmed = reused_conn && !idempotent ? confirmed_bytes(fd) : std::nullopt;
    // RFC 9110 9.2.2: other requests than GET go out again only if the server had closed before they arrived
    auto may_repeat = [&](bool nothing_sent) {
        return reused_conn && (idempotent || nothing_sent || (confirmed && !unclear && confirmed_bytes(fd) == confirmed));
    };

    auto read_some = [&](uint8_t* buf, size_t len, bool* out_cancelled, bool* out_timed_out) -> ssize_t {
        const int to_ms = effective_timeout_ms(kIdleStallMs);
        if (to_ms <= 0) { *out_timed_out = true; return -1; }
        errno = 0;
        const ssize_t n = sock_read_cancelable(fd, use_tls ? tls.get() : nullptr, buf, len, cancel, to_ms,
                                               out_cancelled, out_timed_out);
        unclear = n < 0 && (errno == ECONNRESET || *out_timed_out);
        // Many TLS servers close without close_notify; framing decides whether the response was complete
        return (n < 0 && use_tls && !*out_cancelled && !*out_timed_out) ? 0 : n;
    };

    for (int attempt = 0; attempt < 2; ++attempt) {
        size_t sent = 0;
        bool send_ok = true;
        cancelled = false;
        timed_out = false;
        note_step(&FetchSteps::request_start);
        while (sent < req.size()) {
            const int to_ms = effective_timeout_ms(kIdleStallMs);
            if (to_ms <= 0) { timed_out = true; send_ok = false; break; }
            errno = 0;
            ssize_t w = sock_write_cancelable(
                fd, use_tls ? tls.get() : nullptr,
                reinterpret_cast<const uint8_t*>(req.data() + sent), req.size() - sent,
                cancel, to_ms, &cancelled, &timed_out);
            if (w <= 0) {
                send_ok = false;
                unclear = errno == ECONNRESET || timed_out;
                break;
            }
            sent += static_cast<size_t>(w);
        }
        if (!send_ok) {
            if (!cancelled && attempt == 0 && may_repeat(sent == 0 && !use_tls) && open_fresh(false)) continue;
            r.error = cancelled ? "HTTP request cancelled"
                                : (timed_out ? "HTTP request timed out" : "HTTP send failed");
            if (!cancelled && reused_conn) r.error += kOnUsedConnection;
            close_conn();
            return r;
        }

        body.clear();
        too_large = false;
        x = read_h1_response(read_some, ascii_ieq(meth, "HEAD"),
            [&](const H1Head& h) {
                note_step(&FetchSteps::response_start);
                if (h.length <= 0) return true;
                too_large = static_cast<uint64_t>(h.length) > body_budget;
                if (!too_large) body.reserve(static_cast<size_t>(std::min<int64_t>(h.length, 64 << 20)));
                return !too_large;
            },
            [&](const uint8_t* p, size_t n) {
                too_large = n > body_budget - body.size();
                if (!too_large) body.insert(body.end(), p, p + n);
                return !too_large;
            });
        if (!x.got_data && !x.cancelled && attempt == 0 && may_repeat(false) && open_fresh(false)) continue;
        break;
    }

    if (x.reusable && _pool) {
        _pool->release(origin_key, fd, std::move(tls));
        fd = -1;
    } else {
        close_conn();
    }
    if (too_large) {
        std::vector<uint8_t>().swap(body);
        x.error = "HTTP response body too large";
    }
    if (x.head.status == 0 || x.cancelled) {
        r.error = std::move(x.error);
        if (!x.cancelled && reused_conn) r.error += kOnUsedConnection;
        return r;
    }
    return finish_response(hop, x.head.status, x.head.fields, std::move(body), std::move(x.error));
}

// ---------------------------------------------------------------------------
// 64-bit Streaming Downloads & Range: Streaming (`fetch_stream`)
// ---------------------------------------------------------------------------

HttpStreamResult HttpClient::fetch_stream(const Url& url,
                                          const HttpHeadersCallback& on_headers,
                                          const HttpChunkCallback& on_chunk,
                                          int max_redirects,
                                          CancelToken cancel,
                                          int idle_timeout_ms) {
    HttpRequest req;
    req.url = url;
    req.method = "GET";
    return fetch_stream(req, on_headers, on_chunk, max_redirects, cancel, idle_timeout_ms);
}

HttpStreamResult HttpClient::fetch_stream(const HttpRequest& req,
                                          const HttpHeadersCallback& on_headers,
                                          const HttpChunkCallback& on_chunk,
                                          int max_redirects,
                                          CancelToken cancel,
                                          int idle_timeout_ms) {
    HttpStreamResult sr;
    sr.final_url = req.url;
    if (!req.url.valid) {
        sr.error = "Invalid URL";
        return sr;
    }
    const CancelToken eff_cancel = effective_cancel(cancel);
    if (eff_cancel.is_cancelled()) {
        sr.error = "Stream cancelled";
        sr.aborted = true;
        return sr;
    }

    FetchState st(req, max_redirects, this);
    st.hop.stream = true;
    for (;;) {
        std::string location;
        if (!st.enter()) {
            sr.error = st.error;
        } else if (!is_http_url(st.hop.url)) {
            break;
        } else if (st.needs_preflight() && !preflight(st, eff_cancel)) {
            sr.error = "CORS preflight rejected";
        } else {
            sr = fetch_stream_http(st, on_headers, on_chunk, eff_cancel, idle_timeout_ms > 0 ? idle_timeout_ms : 10000, location);
            if (location.empty()) return sr;
            if (auto rpit = sr.headers.find("referrer-policy"); rpit != sr.headers.end()) {
                ReferrerPolicy rp{};
                if (parse_referrer_policy(rpit->second, rp)) st.policy.referrer_policy = rp;
            }
            if (st.advance(sr.status, location)) continue;
            sr.error = st.error;
        }
        sr.final_url = st.hop.url;
        return sr;
    }

    if (req.url.scheme == "file") {
        std::string fpath = Url::percent_decode(req.url.path);
        FILE* fp = std::fopen(fpath.c_str(), "rb");
        if (!fp) {
            sr.status = 404;
            sr.error = "Cannot open file: " + fpath;
            return sr;
        }
        std::fseek(fp, 0, SEEK_END);
        long sz = std::ftell(fp);
        std::fseek(fp, 0, SEEK_SET);
        sr.status = 200;
        sr.content_type = guess_mime(fpath);
        sr.content_length = (sz >= 0) ? static_cast<int64_t>(sz) : -1;
        HttpStreamHead head{sr.status, sr.final_url, sr.headers, sr.content_type, sr.content_length, true};
        if (on_headers && !on_headers(head)) {
            std::fclose(fp);
            sr.aborted = true;
            return sr;
        }
        uint8_t buf[65536];
        while (!eff_cancel.is_cancelled()) {
            size_t got = std::fread(buf, 1, sizeof(buf), fp);
            if (got == 0) break;
            if (on_chunk && !on_chunk(buf, got)) {
                sr.aborted = true;
                break;
            }
            sr.bytes_received += got;
        }
        if (eff_cancel.is_cancelled()) {
            sr.aborted = true;
            sr.error = "Stream cancelled";
        }
        std::fclose(fp);
        return sr;
    }

    HttpResponse full = (req.url.scheme == "data") ? fetch_data(req.url)
                                                   : (req.url.scheme == "about" ? fetch_about(req.url) : HttpResponse{});
    sr.status = full.status;
    sr.final_url = full.final_url.valid ? full.final_url : req.url;
    sr.headers = std::move(full.headers);
    sr.content_type = std::move(full.content_type);
    sr.content_length = static_cast<int64_t>(full.body.size());
    sr.error = std::move(full.error);
    if (!sr.error.empty()) return sr;
    HttpStreamHead head{sr.status, sr.final_url, sr.headers, sr.content_type, sr.content_length, false};
    if (on_headers && !on_headers(head)) {
        sr.aborted = true;
        return sr;
    }
    if (!full.body.empty()) {
        if (on_chunk && !on_chunk(full.body.data(), full.body.size())) {
            sr.aborted = true;
            return sr;
        }
        sr.bytes_received = full.body.size();
    }
    return sr;
}

HttpStreamResult HttpClient::fetch_stream_http(const FetchState& st, const HttpHeadersCallback& on_headers,
                                               const HttpChunkCallback& on_chunk, const CancelToken& cancel,
                                               int idle_timeout_ms, std::string& location) {
    const Url& url = st.hop.url;
    const std::string& meth = st.hop.method;
    [[maybe_unused]] const std::string_view req_body = st.hop.body;
    HttpStreamResult sr;
    sr.final_url = url;
    if (cancel.is_cancelled()) {
        sr.error = "Stream cancelled";
        sr.aborted = true;
        return sr;
    }

    const bool use_tls = (url.scheme == "https");
    const uint16_t port = url.effective_port();
    const std::string origin_key = url.scheme + "://" + ascii_lower(url.host) + ":" + std::to_string(port);
    const bool idempotent = ascii_ieq(meth, "GET") || ascii_ieq(meth, "HEAD");
    if (!is_valid_http_token(meth) || has_ctl_chars(url.request_target()) || has_ctl_chars(url.host)) {
        sr.error = "Invalid HTTP request";
        return sr;
    }

    const HttpHeaderList headers = build_request_headers(st.hop);
    auto accept_head = [&](int status, const HttpHeaderList& fields) -> bool {
        sr.status = status;
        if (!absorb_response_headers(st.hop, fields, sr.headers, nullptr)) {
            sr.error = "Conflicting Location headers";
            return false;
        }
        if (!st.cors_ok(sr.headers)) {
            sr.error = "CORS blocked: Access-Control-Allow-Origin check failed";
            return false;
        }
        if (!is_corp_allowed(sr.headers, st.policy.origin, st.hop.url, st.policy.mode)) {
            sr.error = "Blocked by Cross-Origin-Resource-Policy";
            return false;
        }
        if (is_redirect_status(status) && st.follow) {
            if (auto lit = sr.headers.find("location"); lit != sr.headers.end()) location = lit->second;
            if (!location.empty()) return false; // Abort redirect body immediately
        }
        if (!is_redirect_status(status) && status != 204 && status != 304 &&
            is_nosniff_blocked(sr.headers, st.hop.destination)) {
            sr.error = "Blocked by X-Content-Type-Options: nosniff";
            return false;
        }
        if (auto ct = sr.headers.find("content-type"); ct != sr.headers.end()) sr.content_type = ct->second;
        parse_content_length(fields, sr.content_length);
        auto ar = sr.headers.find("accept-ranges");
        const bool ranges = ar != sr.headers.end() && ascii_lower(ar->second).find("bytes") != std::string::npos;
        const HttpStreamHead head{sr.status, sr.final_url, sr.headers, sr.content_type, sr.content_length, ranges};
        sr.aborted = on_headers && !on_headers(head);
        return !sr.aborted;
    };
    auto accept_body = [&](const uint8_t* data, size_t len) -> bool {
        sr.aborted = on_chunk && !on_chunk(data, len);
        if (!sr.aborted) sr.bytes_received += len;
        return !sr.aborted;
    };

#ifndef BRWSR_KRNL
    // 1. Streaming over Multiplexed HTTP/2 Session (zero body buffering + GOAWAY/EOF retry!)
    if (use_tls && _pool) {
        for (int h2_try = 0; h2_try < 2; ++h2_try) {
            bool is_leader = false;
            auto sess = _pool->acquire_h2_or_lead(origin_key, cancel, is_leader);
            if (!sess && is_leader) {
                bool settled = false;
                struct Guard {
                    ConnPool* p; std::string k; bool* s;
                    ~Guard() { if (!*s && p) p->mark_non_h2_and_finish_lead(k, true, false); }
                } g{_pool.get(), origin_key, &settled};

                int cfd = connect_tcp(url.host, port, sr.error, 5000, cancel);
                if (cfd < 0) return sr;
                auto ctls = std::make_unique<TlsStream>();
                note_step(&FetchSteps::secure_start);
                if (!ctls->connect(cfd, url.host, sr.error, true, port, cancel, 4500)) {
                    ctls->close();
                    sockets::close(cfd);
                    return sr;
                }
                _pool->mark_succeeded(origin_key);
                if (ctls->negotiated_alpn() == "h2") {
                    sess = H2Session::create(cfd, std::move(ctls));
                    if (sess) {
                        _pool->register_h2_session(origin_key, sess);
                        settled = true;
                    } else {
                        sockets::close(cfd);
                    }
                } else {
                    _pool->mark_non_h2_and_finish_lead(origin_key, true, true);
                    settled = true;
                    _pool->release(origin_key, cfd, std::move(ctls));
                }
            }
            if (!sess) break;

            const HttpHeaderList h2hdrs = to_h2_headers(headers, st.hop);

            sr.status = 0;
            sr.headers.clear();
            sr.content_type.clear();
            sr.content_length = -1;
            sr.bytes_received = 0;
            sr.error.clear();
            sr.aborted = false;

            H2ExchangeResult h2res = sess->request(
                h2hdrs,
                reinterpret_cast<const uint8_t*>(req_body.data()), req_body.size(),
                cancel, idle_timeout_ms, 0, accept_head, accept_body);

            if (!location.empty()) return sr;
            if ((h2res.unprocessed || (h2res.retryable && idempotent)) && sr.status == 0 && !sr.aborted && h2_try == 0 && !cancel.is_cancelled())
                continue;
            if (sr.aborted || !sr.error.empty()) return sr;
            sr.aborted = h2res.aborted;
            sr.error = std::move(h2res.error);
            if (sr.error.empty() && sr.status < 200) sr.error = "Malformed HTTP response";
            if (sr.error.empty() && !h2_length_matches(h2res.headers, sr.status, meth, sr.bytes_received))
                sr.error = "Truncated HTTP response";
            return sr;
        }
    }
#endif

    // 2. Streaming over HTTP/1.1 (64-bit Content-Length, incremental chunked, Range: support)
    int fd = -1;
    std::unique_ptr<TlsStream> tls;
    std::unique_ptr<H2ConnState> h2_unused;
    auto close_conn = [&]() {
        if (fd >= 0) set_sock_timeout_ms(fd, 100);
        if (tls) { tls->close(); tls.reset(); }
        if (fd >= 0) { sockets::close(fd); fd = -1; }
    };

    bool reused = false;
    if (_pool && _pool->acquire(origin_key, fd, tls, h2_unused)) {
        reused = true;
        h2_unused.reset();
    } else {
        fd = connect_tcp(url.host, port, sr.error, 5000, cancel);
        if (fd < 0) return sr;
        if (use_tls) {
            set_sock_timeout_ms(fd, 4500);
            tls = std::make_unique<TlsStream>();
            if (!tls->connect(fd, url.host, sr.error, false, port, cancel, 4500)) {
                close_conn();
                return sr;
            }
        }
        if (_pool) _pool->mark_succeeded(origin_key);
    }

    const std::string req = serialize_h1_request(headers, st.hop);
    auto read_some = [&](uint8_t* buf, size_t len, bool* out_cancelled, bool* out_timed_out) -> ssize_t {
        const ssize_t n = sock_read_cancelable(fd, use_tls ? tls.get() : nullptr, buf, len, cancel, idle_timeout_ms,
                                               out_cancelled, out_timed_out);
        return (n < 0 && use_tls && !*out_cancelled && !*out_timed_out) ? 0 : n;
    };

    // Retry a stale keep-alive connection (send failure or immediate EOF) once on a fresh one.
    H1Exchange x;
    for (int attempt = 0; attempt < 2; ++attempt) {
        x = {};
        size_t sent = 0;
        while (sent < req.size()) {
            ssize_t w = sock_write_cancelable(
                fd, use_tls ? tls.get() : nullptr,
                reinterpret_cast<const uint8_t*>(req.data() + sent), req.size() - sent,
                cancel, idle_timeout_ms, &x.cancelled, &x.timed_out);
            if (w <= 0) break;
            sent += static_cast<size_t>(w);
        }
        if (sent == req.size()) {
            x = read_h1_response(read_some, ascii_ieq(meth, "HEAD"),
                                 [&](const H1Head& h) { return accept_head(h.status, h.fields); }, accept_body);
        } else {
            x.error = x.cancelled ? "HTTP request cancelled" : (x.timed_out ? "HTTP request timed out" : "HTTP send failed");
        }
        if (x.got_data || x.cancelled || !reused || !idempotent || attempt > 0) break;

        close_conn();
        reused = false;
        fd = connect_tcp(url.host, port, sr.error, 5000, cancel);
        if (fd < 0) return sr;
        if (use_tls) {
            set_sock_timeout_ms(fd, 4500);
            tls = std::make_unique<TlsStream>();
            if (!tls->connect(fd, url.host, sr.error, false, port, cancel, 4500)) {
                close_conn();
                return sr;
            }
        }
    }

    if (x.reusable && _pool) {
        _pool->release(origin_key, fd, std::move(tls));
        fd = -1;
    } else {
        close_conn();
    }
    if (!location.empty()) return sr;
    if (!x.error.empty()) sr.error = std::move(x.error);
    sr.aborted = sr.aborted || x.cancelled;
    return sr;
}

} // namespace brwsr
