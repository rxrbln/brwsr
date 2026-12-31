// Font engine with FreeType2 host backend and built-in dependency-free bitmap fallback
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/font.h"
#include "gfx/woff2.h"
#include "abi/endian.h"
#include "abi/utf8.h"
#include "common/decompress.h"
#include "common/ttf_font.h"
#include "core/memory_profile.h"
#include "core/thread_pool.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <unordered_map>
#include <utility>

#ifndef BRWSR_KRNL
#include <mutex>
#include <shared_mutex>
#endif

#ifdef BRWSR_HAS_FREETYPE
#include <ft2build.h>
#include FT_FREETYPE_H
#endif

namespace brwsr {

namespace {

// Compact 5x7 crisp pixel glyphs for ASCII 32..126 + bullet/replacement fallback (zero external deps)
struct MiniGlyph { uint8_t rows[7]; };
static constexpr MiniGlyph kFont5x7[96] = {
    {{0x00,0x00,0x00,0x00,0x00,0x00,0x00}}, // ' '
    {{0x04,0x04,0x04,0x04,0x04,0x00,0x04}}, // '!'
    {{0x0A,0x0A,0x00,0x00,0x00,0x00,0x00}}, // '"'
    {{0x0A,0x1F,0x0A,0x0A,0x1F,0x0A,0x00}}, // '#'
    {{0x04,0x0F,0x14,0x0E,0x05,0x1E,0x04}}, // '$'
    {{0x18,0x19,0x02,0x04,0x08,0x13,0x03}}, // '%'
    {{0x0C,0x12,0x14,0x08,0x15,0x12,0x0D}}, // '&'
    {{0x04,0x04,0x08,0x00,0x00,0x00,0x00}}, // '\''
    {{0x02,0x04,0x08,0x08,0x08,0x04,0x02}}, // '('
    {{0x08,0x04,0x02,0x02,0x02,0x04,0x08}}, // ')'
    {{0x00,0x04,0x15,0x0E,0x15,0x04,0x00}}, // '*'
    {{0x00,0x04,0x04,0x1F,0x04,0x04,0x00}}, // '+'
    {{0x00,0x00,0x00,0x00,0x04,0x04,0x08}}, // ','
    {{0x00,0x00,0x00,0x1F,0x00,0x00,0x00}}, // '-'
    {{0x00,0x00,0x00,0x00,0x00,0x0C,0x0C}}, // '.'
    {{0x01,0x02,0x02,0x04,0x08,0x08,0x10}}, // '/'
    {{0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}}, // '0'
    {{0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}}, // '1'
    {{0x0E,0x11,0x01,0x06,0x08,0x10,0x1F}}, // '2'
    {{0x1E,0x01,0x01,0x0E,0x01,0x01,0x1E}}, // '3'
    {{0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}}, // '4'
    {{0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}}, // '5'
    {{0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}}, // '6'
    {{0x1F,0x01,0x02,0x04,0x08,0x08,0x08}}, // '7'
    {{0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}}, // '8'
    {{0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}}, // '9'
    {{0x00,0x0C,0x0C,0x00,0x0C,0x0C,0x00}}, // ':'
    {{0x00,0x04,0x04,0x00,0x04,0x04,0x08}}, // ';'
    {{0x02,0x04,0x08,0x10,0x08,0x04,0x02}}, // '<'
    {{0x00,0x00,0x1F,0x00,0x1F,0x00,0x00}}, // '='
    {{0x08,0x04,0x02,0x01,0x02,0x04,0x08}}, // '>'
    {{0x0E,0x11,0x01,0x02,0x04,0x00,0x04}}, // '?'
    {{0x0E,0x11,0x17,0x15,0x17,0x10,0x0E}}, // '@'
    {{0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}}, // 'A'
    {{0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}}, // 'B'
    {{0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}}, // 'C'
    {{0x1C,0x12,0x11,0x11,0x11,0x12,0x1C}}, // 'D'
    {{0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}}, // 'E'
    {{0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}}, // 'F'
    {{0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}}, // 'G'
    {{0x11,0x11,0x11,0x1F,0x11,0x11,0x11}}, // 'H'
    {{0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}}, // 'I'
    {{0x07,0x02,0x02,0x02,0x02,0x12,0x0C}}, // 'J'
    {{0x11,0x12,0x14,0x18,0x14,0x12,0x11}}, // 'K'
    {{0x10,0x10,0x10,0x10,0x10,0x10,0x1F}}, // 'L'
    {{0x11,0x1B,0x15,0x15,0x11,0x11,0x11}}, // 'M'
    {{0x11,0x19,0x15,0x13,0x11,0x11,0x11}}, // 'N'
    {{0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}}, // 'O'
    {{0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}}, // 'P'
    {{0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}}, // 'Q'
    {{0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}}, // 'R'
    {{0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}}, // 'S'
    {{0x1F,0x04,0x04,0x04,0x04,0x04,0x04}}, // 'T'
    {{0x11,0x11,0x11,0x11,0x11,0x11,0x0E}}, // 'U'
    {{0x11,0x11,0x11,0x11,0x11,0x0A,0x04}}, // 'V'
    {{0x11,0x11,0x11,0x15,0x15,0x1B,0x11}}, // 'W'
    {{0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}}, // 'X'
    {{0x11,0x11,0x0A,0x04,0x04,0x04,0x04}}, // 'Y'
    {{0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}}, // 'Z'
    {{0x0E,0x08,0x08,0x08,0x08,0x08,0x0E}}, // '['
    {{0x10,0x08,0x08,0x04,0x02,0x02,0x01}}, // '\\'
    {{0x0E,0x02,0x02,0x02,0x02,0x02,0x0E}}, // ']'
    {{0x04,0x0A,0x11,0x00,0x00,0x00,0x00}}, // '^'
    {{0x00,0x00,0x00,0x00,0x00,0x00,0x1F}}, // '_'
    {{0x08,0x04,0x02,0x00,0x00,0x00,0x00}}, // '`'
    {{0x00,0x00,0x0E,0x01,0x0F,0x11,0x0F}}, // 'a'
    {{0x10,0x10,0x1E,0x11,0x11,0x11,0x1E}}, // 'b'
    {{0x00,0x00,0x0E,0x10,0x10,0x11,0x0E}}, // 'c'
    {{0x01,0x01,0x0F,0x11,0x11,0x11,0x0F}}, // 'd'
    {{0x00,0x00,0x0E,0x11,0x1F,0x10,0x0E}}, // 'e'
    {{0x06,0x08,0x1E,0x08,0x08,0x08,0x08}}, // 'f'
    {{0x00,0x00,0x0F,0x11,0x0F,0x01,0x0E}}, // 'g'
    {{0x10,0x10,0x1E,0x11,0x11,0x11,0x11}}, // 'h'
    {{0x04,0x00,0x0C,0x04,0x04,0x04,0x0E}}, // 'i'
    {{0x02,0x00,0x06,0x02,0x02,0x12,0x0C}}, // 'j'
    {{0x10,0x10,0x12,0x14,0x18,0x14,0x12}}, // 'k'
    {{0x0C,0x04,0x04,0x04,0x04,0x04,0x0E}}, // 'l'
    {{0x00,0x00,0x1A,0x15,0x15,0x15,0x15}}, // 'm'
    {{0x00,0x00,0x1E,0x11,0x11,0x11,0x11}}, // 'n'
    {{0x00,0x00,0x0E,0x11,0x11,0x11,0x0E}}, // 'o'
    {{0x00,0x00,0x1E,0x11,0x1E,0x10,0x10}}, // 'p'
    {{0x00,0x00,0x0F,0x11,0x0F,0x01,0x01}}, // 'q'
    {{0x00,0x00,0x16,0x19,0x10,0x10,0x10}}, // 'r'
    {{0x00,0x00,0x0F,0x10,0x0E,0x01,0x1E}}, // 's'
    {{0x08,0x08,0x1E,0x08,0x08,0x09,0x06}}, // 't'
    {{0x00,0x00,0x11,0x11,0x11,0x13,0x0D}}, // 'u'
    {{0x00,0x00,0x11,0x11,0x11,0x0A,0x04}}, // 'v'
    {{0x00,0x00,0x11,0x11,0x15,0x15,0x0A}}, // 'w'
    {{0x00,0x00,0x11,0x0A,0x04,0x0A,0x11}}, // 'x'
    {{0x00,0x00,0x11,0x11,0x0F,0x01,0x0E}}, // 'y'
    {{0x00,0x00,0x1F,0x02,0x04,0x08,0x1F}}, // 'z'
    {{0x02,0x04,0x04,0x08,0x04,0x04,0x02}}, // '{'
    {{0x04,0x04,0x04,0x04,0x04,0x04,0x04}}, // '|'
    {{0x08,0x04,0x04,0x02,0x04,0x04,0x08}}, // '}'
    {{0x00,0x00,0x08,0x15,0x02,0x00,0x00}}, // '~'
    {{0x0E,0x1F,0x1F,0x1F,0x1F,0x0E,0x00}}, // bullet / fallback
};

float fallback_advance(float size_px) {
    int px = std::clamp(static_cast<int>(std::round(size_px)), 8, 96);
    float scale = static_cast<float>(px) / 9.0f;
    return std::round(6.0f * scale);
}

GlyphBitmap rasterize_fallback(uint32_t cp, float size_px, bool bold) {
    GlyphBitmap g;
    int px = std::clamp(static_cast<int>(std::round(size_px)), 8, 96);
    float scale = static_cast<float>(px) / 9.0f;
    int gw = std::max(1, static_cast<int>(std::ceil(5.0f * scale)) + (bold ? 1 : 0));
    int gh = std::max(1, static_cast<int>(std::ceil(7.0f * scale)));
    g.width = gw;
    g.height = gh;
    g.bearing_x = 1;
    g.bearing_y = gh;
    g.advance = std::round(6.0f * scale);

    if (cp == ' ' || cp == 0x00A0) {
        g.width = 0; g.height = 0;
        return g;
    }

    int idx = 95;
    if (cp >= 32 && cp <= 126) idx = static_cast<int>(cp - 32);
    else if (cp == 0x2022) idx = 95; // bullet
    else if (cp == 0x2014 || cp == 0x2013) idx = '-' - 32;
    const auto& src = kFont5x7[idx];

    g.alpha.assign(static_cast<size_t>(gw) * gh, 0);
    for (int y = 0; y < gh; ++y) {
        int sy = std::min(6, static_cast<int>(y / scale));
        uint8_t row = src.rows[sy];
        for (int x = 0; x < gw; ++x) {
            int sx = std::min(4, static_cast<int>(x / scale));
            bool on = (row & (1u << (4 - sx))) != 0;
            if (!on && bold && x > 0) {
                int sx2 = std::min(4, static_cast<int>((x - 1) / scale));
                on = (row & (1u << (4 - sx2))) != 0;
            }
            if (on) g.alpha[static_cast<size_t>(y) * gw + x] = 255;
        }
    }
    return g;
}

// Big-endian-safe OpenType format-0 horizontal kerning table (supports multi-subtable v0 & AAT v1.0)
struct KernPair {
    uint32_t key = 0;   // (left_gid << 16) | right_gid
    int16_t  value = 0; // FUnits
};

struct KernTable {
    std::vector<KernPair> pairs;

    bool empty() const { return pairs.empty(); }

    int16_t lookup(uint32_t left_gid, uint32_t right_gid) const {
        if (pairs.empty() || left_gid > 0xFFFFu || right_gid > 0xFFFFu) return 0;
        uint32_t k = (left_gid << 16) | right_gid;
        auto it = std::lower_bound(pairs.begin(), pairs.end(), k,
                                   [](const KernPair& p, uint32_t val) { return p.key < val; });
        return (it != pairs.end() && it->key == k) ? it->value : 0;
    }
};

// Precomputed per-face O(1) ASCII glyph-index & kerning lookup (size-independent FUnits)
struct FaceKernFast {
    KernTable table;
    uint32_t  ascii_gid[128]{};
    bool      has_ascii_kern = false;
    std::shared_ptr<const std::vector<int16_t>> ascii_kern_fu; // 96 * 96 when has_ascii_kern == true (18 KiB)

    void clear() {
        table.pairs.clear();
        std::memset(ascii_gid, 0, sizeof(ascii_gid));
        has_ascii_kern = false;
        ascii_kern_fu.reset();
    }

    void build(const usr::TtfFont& tf, KernTable&& kt) {
        clear();
        table = std::move(kt);
        if (!tf.loaded()) return;
        for (uint32_t c = 0; c < 128u; ++c) {
            ascii_gid[c] = tf.glyph_index(c);
        }
        if (table.empty()) return;

        // Build reverse map GID -> printable ASCII index [0..95] for O(|pairs|) table construction
        std::unordered_map<uint32_t, uint8_t> gid_to_ascii;
        gid_to_ascii.reserve(128);
        for (uint32_t c = 32u; c < 128u; ++c) {
            if (ascii_gid[c] != 0u) gid_to_ascii.emplace(ascii_gid[c], static_cast<uint8_t>(c - 32u));
        }
        std::shared_ptr<std::vector<int16_t>> tbl;
        for (const auto& p : table.pairs) {
            if (p.value == 0) continue;
            uint32_t lg = p.key >> 16;
            uint32_t rg = p.key & 0xFFFFu;
            auto itl = gid_to_ascii.find(lg);
            if (itl == gid_to_ascii.end()) continue;
            auto itr = gid_to_ascii.find(rg);
            if (itr == gid_to_ascii.end()) continue;
            if (!tbl) {
                tbl = std::make_shared<std::vector<int16_t>>(96u * 96u, 0);
            }
            (*tbl)[static_cast<size_t>(itl->second) * 96u + static_cast<size_t>(itr->second)] = p.value;
        }
        if (tbl) {
            ascii_kern_fu = std::move(tbl);
            has_ascii_kern = true;
        }
    }

    int16_t lookup_ascii_fu(uint32_t left_cp, uint32_t right_cp) const {
        if (!has_ascii_kern || !ascii_kern_fu || left_cp < 32u || left_cp >= 128u || right_cp < 32u || right_cp >= 128u)
            return 0;
        return (*ascii_kern_fu)[static_cast<size_t>(left_cp - 32u) * 96u + static_cast<size_t>(right_cp - 32u)];
    }
};

#ifndef BRWSR_KRNL
// Per-thread pin ring keeps const GlyphBitmap& returned by FontEngine::glyph() alive
// even if another thread concurrently evicts entries from the LRU cache or loads a web font.
struct GlyphTlsPinRing {
    static constexpr size_t kSlots = 8;
    std::array<std::shared_ptr<const GlyphBitmap>, kSlots> slots{};
    size_t cursor = 0;
    uint32_t hit_stride = 0;

    const GlyphBitmap& pin(std::shared_ptr<const GlyphBitmap> sp) {
        auto& dst = slots[cursor];
        dst = std::move(sp);
        cursor = (cursor + 1u) & (kSlots - 1u);
        return *dst;
    }
};

thread_local GlyphTlsPinRing g_glyph_tls_pins;
#endif

void parse_sfnt_kern(const uint8_t* data, size_t len, KernTable& out) {
    out.pairs.clear();
    if (!data || len < 12) return;
    uint16_t num_tables = abi::rd_be16(data + 4);
    size_t kern_off = 0, kern_len = 0;
    for (uint16_t i = 0; i < num_tables; ++i) {
        size_t rec = 12u + static_cast<size_t>(i) * 16u;
        if (rec + 16u > len) break;
        if (std::memcmp(data + rec, "kern", 4) == 0) {
            kern_off = abi::rd_be32(data + rec + 8);
            kern_len = abi::rd_be32(data + rec + 12);
            break;
        }
    }
    if (kern_off == 0 || kern_len < 4 || kern_off > len || kern_len > len - kern_off) return;

    const uint8_t* base = data + kern_off;
    const size_t end = kern_len;

    auto read_format0 = [&](size_t pair_hdr_off, size_t sub_end, bool is_override) {
        if (pair_hdr_off + 8u > sub_end) return;
        uint16_t npairs = abi::rd_be16(base + pair_hdr_off);
        size_t p = pair_hdr_off + 8u;
        if (p + static_cast<size_t>(npairs) * 6u > sub_end) {
            npairs = static_cast<uint16_t>((sub_end - p) / 6u);
        }
        if (is_override) out.pairs.clear();
        out.pairs.reserve(out.pairs.size() + npairs);
        for (uint16_t i = 0; i < npairs; ++i) {
            uint32_t key = abi::rd_be32(base + p + static_cast<size_t>(i) * 6u);
            int16_t val = static_cast<int16_t>(abi::rd_be16(base + p + static_cast<size_t>(i) * 6u + 4u));
            out.pairs.push_back({key, val});
        }
    };

    uint16_t ver16 = abi::rd_be16(base);
    if (ver16 == 0) {
        // Standard OpenType 'kern' table (version 0)
        uint16_t nsub = abi::rd_be16(base + 2);
        size_t pos = 4;
        for (uint16_t t = 0; t < nsub && pos + 6 <= end; ++t) {
            uint16_t sub_len = abi::rd_be16(base + pos + 2);
            uint16_t cov = abi::rd_be16(base + pos + 4);
            size_t actual_len = sub_len;
            if (actual_len < 6) {
                if (nsub == 1) actual_len = end - pos;
                else break;
            }
            size_t sub_end = std::min(end, pos + actual_len);
            uint8_t fmt = static_cast<uint8_t>(cov >> 8);
            bool horiz = (cov & 0x0001u) != 0;
            bool minimum = (cov & 0x0002u) != 0;
            bool cross_stream = (cov & 0x0004u) != 0;
            bool is_override = (cov & 0x0008u) != 0;
            if (fmt == 0 && horiz && !minimum && !cross_stream) {
                read_format0(pos + 6u, sub_end, is_override);
            }
            pos = sub_end;
        }
    } else if (end >= 8 && abi::rd_be32(base) == 0x00010000u) {
        // Apple AAT 'kern' table (version 1.0)
        uint32_t nsub = abi::rd_be32(base + 4);
        size_t pos = 8;
        for (uint32_t t = 0; t < nsub && pos + 8 <= end; ++t) {
            uint32_t sub_len = abi::rd_be32(base + pos);
            uint16_t cov = abi::rd_be16(base + pos + 4);
            if (sub_len < 8 || sub_len > end - pos) break;
            size_t sub_end = pos + sub_len;
            uint8_t fmt = static_cast<uint8_t>(cov & 0xFFu);
            bool vertical = (cov & 0x8000u) != 0;
            bool cross_stream = (cov & 0x4000u) != 0;
            if (fmt == 0 && !vertical && !cross_stream) {
                read_format0(pos + 8u, sub_end, false);
            }
            pos = sub_end;
        }
    }

    if (!out.pairs.empty()) {
        std::sort(out.pairs.begin(), out.pairs.end(),
                  [](const KernPair& a, const KernPair& b) { return a.key < b.key; });
        // Coalesce duplicate keys (sum values across additive subtables)
        size_t w = 0;
        for (size_t r = 0; r < out.pairs.size(); ++r) {
            if (w > 0 && out.pairs[w - 1].key == out.pairs[r].key) {
                int32_t sum = static_cast<int32_t>(out.pairs[w - 1].value) + out.pairs[r].value;
                out.pairs[w - 1].value = static_cast<int16_t>(std::clamp(sum, -32768, 32767));
            } else {
                out.pairs[w++] = out.pairs[r];
            }
        }
        out.pairs.resize(w);
    }
}

// Lightweight UAX #9 Unicode BiDi classification and visual reordering
enum class BidiType : uint8_t { L = 0, R, AL, EN, AN, ES, CS, ET, WS, N };

BidiType classify_bidi(uint32_t cp) {
    // Explicit directional marks
    if (cp == 0x200Eu) return BidiType::L;  // LRM
    if (cp == 0x200Fu) return BidiType::R;  // RLM
    if (cp == 0x061Cu) return BidiType::AL; // ALM

    // Digits & numeric separators
    if (cp >= '0' && cp <= '9') return BidiType::EN;
    if (cp >= 0x0660u && cp <= 0x0669u) return BidiType::AN; // Arabic-Indic digits
    if (cp >= 0x06F0u && cp <= 0x06F9u) return BidiType::EN; // Extended Arabic-Indic digits
    if (cp == '+' || cp == '-') return BidiType::ES;
    if (cp == '.' || cp == ',' || cp == ':' || cp == 0x060Cu) return BidiType::CS;
    if (cp == '%' || cp == '$' || cp == '#') return BidiType::ET;

    // Whitespace
    if (cp == ' ' || cp == '\t' || cp == 0x00A0u) return BidiType::WS;

    // Hebrew (U+0590..05FF) & Hebrew Presentation Forms (U+FB1D..FB4F)
    if ((cp >= 0x0590u && cp <= 0x05FFu) || (cp >= 0xFB1Du && cp <= 0xFB4Fu)) return BidiType::R;

    // Arabic (U+0600..06FF), Syriac (U+0700..074F), Arabic Supplement (U+0750..077F),
    // Thaana (U+0780..07BF), Arabic Extended-A/B (U+0860..08FF),
    // Arabic Presentation Forms A/B (U+FB50..FDFF, U+FE70..FEFE)
    if ((cp >= 0x0600u && cp <= 0x06FFu) ||
        (cp >= 0x0700u && cp <= 0x07BFu) ||
        (cp >= 0x0860u && cp <= 0x08FFu) ||
        (cp >= 0xFB50u && cp <= 0xFDFFu) ||
        (cp >= 0xFE70u && cp <= 0xFEFEu))
        return BidiType::AL;

    // NKo, Samaritan, Mandaic (U+07C0..085F) & RTL SMP scripts (Cypriot, Phoenician, etc.)
    if ((cp >= 0x07C0u && cp <= 0x085Fu) || (cp >= 0x10800u && cp <= 0x10FFFu))
        return BidiType::R;

    // ASCII punctuation & common neutrals
    if ((cp >= 0x21u && cp <= 0x2Fu) || (cp >= 0x3Au && cp <= 0x40u) ||
        (cp >= 0x5Bu && cp <= 0x60u) || (cp >= 0x7Bu && cp <= 0x7Eu) ||
        (cp >= 0x00A1u && cp <= 0x00BFu) || (cp >= 0x2000u && cp <= 0x206Fu))
        return BidiType::N;

    return BidiType::L;
}

uint32_t bidi_mirror(uint32_t cp) {
    switch (cp) {
    case '(': return ')';
    case ')': return '(';
    case '[': return ']';
    case ']': return '[';
    case '{': return '}';
    case '}': return '{';
    case '<': return '>';
    case '>': return '<';
    case 0x00ABu: return 0x00BBu; // « -> »
    case 0x00BBu: return 0x00ABu; // » -> «
    default: return cp;
    }
}

struct BidiVisualItem {
    uint32_t cp = 0;
    uint8_t  level = 0;
};

void bidi_resolve_visual(const std::vector<uint32_t>& logical, TextDirection base_dir,
                         std::vector<BidiVisualItem>& out) {
    const size_t n = logical.size();
    out.resize(n);
    if (n == 0) return;

    std::vector<BidiType> orig(n);
    bool any_rtl = false;
    uint8_t base_level = (base_dir == TextDirection::Rtl) ? 1u : 0u;
    bool found_strong = (base_dir != TextDirection::Auto);

    for (size_t i = 0; i < n; ++i) {
        BidiType t = classify_bidi(logical[i]);
        orig[i] = t;
        if (t == BidiType::R || t == BidiType::AL) {
            any_rtl = true;
            if (!found_strong) { base_level = 1u; found_strong = true; }
        } else if (t == BidiType::L) {
            if (!found_strong) { base_level = 0u; found_strong = true; }
        }
    }

    // Fast path: pure LTR text requires zero reordering
    if (base_level == 0u && !any_rtl) {
        for (size_t i = 0; i < n; ++i) out[i] = {logical[i], 0u};
        return;
    }

    std::vector<BidiType> types = orig;
    const BidiType sos = (base_level & 1u) ? BidiType::R : BidiType::L;

    // W2: EN following AL becomes AN
    BidiType last_strong = sos;
    for (size_t i = 0; i < n; ++i) {
        if (types[i] == BidiType::L || types[i] == BidiType::R || types[i] == BidiType::AL) {
            last_strong = types[i];
        } else if (types[i] == BidiType::EN && last_strong == BidiType::AL) {
            types[i] = BidiType::AN;
        }
    }

    // W3: AL -> R
    for (size_t i = 0; i < n; ++i) {
        if (types[i] == BidiType::AL) types[i] = BidiType::R;
    }

    // W4: Single ES between EN..EN -> EN; single CS between EN..EN -> EN or AN..AN -> AN
    for (size_t i = 1; i + 1 < n; ++i) {
        if (types[i] == BidiType::ES && types[i - 1] == BidiType::EN && types[i + 1] == BidiType::EN) {
            types[i] = BidiType::EN;
        } else if (types[i] == BidiType::CS) {
            if (types[i - 1] == BidiType::EN && types[i + 1] == BidiType::EN) types[i] = BidiType::EN;
            else if (types[i - 1] == BidiType::AN && types[i + 1] == BidiType::AN) types[i] = BidiType::AN;
        }
    }

    // W5/W6: ET adjacent to EN becomes EN; remaining ES/CS/ET become N
    for (size_t i = 0; i < n; ++i) {
        if (types[i] == BidiType::ET) {
            bool adj_en = (i > 0 && types[i - 1] == BidiType::EN) ||
                          (i + 1 < n && types[i + 1] == BidiType::EN);
            types[i] = adj_en ? BidiType::EN : BidiType::N;
        } else if (types[i] == BidiType::ES || types[i] == BidiType::CS) {
            types[i] = BidiType::N;
        }
    }

    // W7: EN following strong L becomes L
    last_strong = sos;
    for (size_t i = 0; i < n; ++i) {
        if (types[i] == BidiType::L || types[i] == BidiType::R) last_strong = types[i];
        else if (types[i] == BidiType::EN && last_strong == BidiType::L) types[i] = BidiType::L;
    }

    // N1 / N2: Resolve neutrals and whitespace
    auto strong_for_neutral = [](BidiType t) -> BidiType {
        if (t == BidiType::L) return BidiType::L;
        if (t == BidiType::R || t == BidiType::EN || t == BidiType::AN) return BidiType::R;
        return BidiType::N;
    };
    for (size_t i = 0; i < n; ) {
        if (types[i] != BidiType::N && types[i] != BidiType::WS) { ++i; continue; }
        size_t j = i;
        while (j < n && (types[j] == BidiType::N || types[j] == BidiType::WS)) ++j;
        BidiType prev_s = (i > 0) ? strong_for_neutral(types[i - 1]) : sos;
        BidiType next_s = (j < n) ? strong_for_neutral(types[j]) : sos;
        BidiType resolved = (prev_s == next_s && prev_s != BidiType::N) ? prev_s : sos;
        for (size_t k = i; k < j; ++k) types[k] = resolved;
        i = j;
    }

    // I1 / I2: Implicit embedding levels
    uint8_t max_level = base_level;
    for (size_t i = 0; i < n; ++i) {
        uint8_t lvl = base_level;
        if (base_level == 0u) {
            if (types[i] == BidiType::R) lvl = 1u;
            else if (types[i] == BidiType::EN || types[i] == BidiType::AN) lvl = 2u;
        } else {
            if (types[i] == BidiType::L || types[i] == BidiType::EN || types[i] == BidiType::AN) lvl = 2u;
        }
        if (lvl > max_level) max_level = lvl;
        uint32_t cp = (lvl & 1u) ? bidi_mirror(logical[i]) : logical[i];
        out[i] = {cp, lvl};
    }

    // L1: Reset trailing whitespace to paragraph base level
    for (size_t i = n; i > 0; --i) {
        if (orig[i - 1] == BidiType::WS) out[i - 1].level = base_level;
        else break;
    }

    // L2: Reverse contiguous runs at each level from max_level down to 1
    for (uint8_t lvl = max_level; lvl >= 1u; --lvl) {
        size_t i = 0;
        while (i < n) {
            while (i < n && out[i].level < lvl) ++i;
            size_t start = i;
            while (i < n && out[i].level >= lvl) ++i;
            if (i > start + 1u) {
                std::reverse(out.begin() + static_cast<ptrdiff_t>(start),
                             out.begin() + static_cast<ptrdiff_t>(i));
            }
        }
    }
}

void append_utf8_cp(std::string& out, uint32_t cp) {
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

} // namespace

bool is_rtl_codepoint(uint32_t cp) {
    BidiType t = classify_bidi(cp);
    return t == BidiType::R || t == BidiType::AL;
}

std::vector<uint32_t> bidi_reorder_visual(const std::vector<uint32_t>& logical, TextDirection base_dir) {
    std::vector<BidiVisualItem> items;
    bidi_resolve_visual(logical, base_dir, items);
    std::vector<uint32_t> result;
    result.reserve(items.size());
    for (const auto& it : items) result.push_back(it.cp);
    return result;
}

std::string bidi_reorder_utf8(std::string_view utf8_text, TextDirection base_dir) {
    std::vector<uint32_t> logical;
    utf8::decode(utf8_text.data(), utf8_text.size(), [&](uint32_t cp) {
        if (cp == utf8::kInvalid) cp = utf8::kReplacement;
        logical.push_back(cp);
    });
    std::vector<BidiVisualItem> items;
    bidi_resolve_visual(logical, base_dir, items);
    std::string out;
    out.reserve(utf8_text.size());
    for (const auto& it : items) append_utf8_cp(out, it.cp);
    return out;
}

// Process-wide immutable system TTF byte + parsed face cache (no static destructors for krnl safety).
struct CachedSysFontSlot {
    bool                 bytes_attempted = false;
    std::vector<uint8_t> bytes;
    bool                 ttf_attempted = false;
    usr::TtfFont         ttf;
    FaceKernFast         kern;
};

struct ProcessSysFontCache {
    CachedSysFontSlot slots[3][4];
};

#ifndef BRWSR_KRNL
std::mutex g_sys_font_mu;
#endif
ProcessSysFontCache* g_sys_font_cache = nullptr;

const char* const* sys_font_paths(int fam, int style) {
    static const char* const kSansR[] = {"/usr/share/fonts/DejaVuSans.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", "/boot/fonts/DejaVuSans.ttf", nullptr};
    static const char* const kSansB[] = {"/usr/share/fonts/DejaVuSans-Bold.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf", "/boot/fonts/DejaVuSans-Bold.ttf", nullptr};
    static const char* const kSansI[] = {"/usr/share/fonts/DejaVuSans-Oblique.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans-Oblique.ttf", nullptr};
    static const char* const kSansBI[] = {"/usr/share/fonts/DejaVuSans-BoldOblique.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans-BoldOblique.ttf", nullptr};
    static const char* const kSerR[] = {"/usr/share/fonts/DejaVuSerif.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSerif.ttf", nullptr};
    static const char* const kSerB[] = {"/usr/share/fonts/DejaVuSerif-Bold.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSerif-Bold.ttf", nullptr};
    static const char* const kSerI[] = {"/usr/share/fonts/DejaVuSerif-Italic.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSerif-Italic.ttf", nullptr};
    static const char* const kSerBI[] = {"/usr/share/fonts/DejaVuSerif-BoldItalic.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSerif-BoldItalic.ttf", nullptr};
    static const char* const kMonR[] = {"/usr/share/fonts/DejaVuSansMono.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf", nullptr};
    static const char* const kMonB[] = {"/usr/share/fonts/DejaVuSansMono-Bold.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSansMono-Bold.ttf", nullptr};
    static const char* const kMonI[] = {"/usr/share/fonts/DejaVuSansMono-Oblique.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSansMono-Oblique.ttf", nullptr};
    static const char* const kMonBI[] = {"/usr/share/fonts/DejaVuSansMono-BoldOblique.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSansMono-BoldOblique.ttf", nullptr};
    static const char* const* const kTable[3][4] = {
        {kSansR, kSansB, kSansI, kSansBI},
        {kSerR,  kSerB,  kSerI,  kSerBI},
        {kMonR,  kMonB,  kMonI,  kMonBI},
    };
    return kTable[std::clamp(fam, 0, 2)][std::clamp(style, 0, 3)];
}

void load_sys_font_bytes_locked(CachedSysFontSlot& slot, int fam, int style) {
    if (slot.bytes_attempted) return;
    slot.bytes_attempted = true;
    const char* const* paths = sys_font_paths(fam, style);
#ifdef _WIN32
    static constexpr const wchar_t* names[3][4] = {
        {L"arial.ttf", L"arialbd.ttf", L"ariali.ttf", L"arialbi.ttf"},
        {L"times.ttf", L"timesbd.ttf", L"timesi.ttf", L"timesbi.ttf"},
        {L"cour.ttf", L"courbd.ttf", L"couri.ttf", L"courbi.ttf"},
    };
    wchar_t dir[MAX_PATH];
    const UINT len = GetWindowsDirectoryW(dir, MAX_PATH);
    FILE* native = nullptr;
    if (len && len < MAX_PATH) {
        const auto path = std::wstring(dir, len) + L"/Fonts/" +
                          names[std::clamp(fam, 0, 2)][std::clamp(style, 0, 3)];
        native = _wfopen(path.c_str(), L"rb");
    }
#else
    FILE* native = nullptr;
#endif
    for (int i = 0; native || paths[i];) {
        FILE* fp = native ? std::exchange(native, nullptr) : std::fopen(paths[i++], "rb");
        if (!fp) continue;
        std::fseek(fp, 0, SEEK_END);
        long sz = std::ftell(fp);
        std::fseek(fp, 0, SEEK_SET);
        if (sz > 12 && sz <= (32L << 20)) {
            std::vector<uint8_t> buf(static_cast<size_t>(sz));
            size_t got = std::fread(buf.data(), 1, buf.size(), fp);
            std::fclose(fp);
            if (got == buf.size()) {
                slot.bytes = std::move(buf);
                return;
            }
        } else {
            std::fclose(fp);
        }
    }
}

const std::vector<uint8_t>* get_cached_sys_font_bytes(int fam, int style) {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(g_sys_font_mu);
#endif
    if (!g_sys_font_cache) g_sys_font_cache = new ProcessSysFontCache();
    auto& slot = g_sys_font_cache->slots[fam][style];
    load_sys_font_bytes_locked(slot, fam, style);
    return slot.bytes.empty() ? nullptr : &slot.bytes;
}

const CachedSysFontSlot* get_cached_sys_ttf(int fam, int style) {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(g_sys_font_mu);
#endif
    if (!g_sys_font_cache) g_sys_font_cache = new ProcessSysFontCache();
    auto& slot = g_sys_font_cache->slots[fam][style];
    if (!slot.ttf_attempted) {
        slot.ttf_attempted = true;
        load_sys_font_bytes_locked(slot, fam, style);
        if (!slot.bytes.empty()) {
            KernTable kt;
            parse_sfnt_kern(slot.bytes.data(), slot.bytes.size(), kt);
            std::vector<uint8_t> copy = slot.bytes;
            if (slot.ttf.load_memory(std::move(copy))) {
                slot.kern.build(slot.ttf, std::move(kt));
            }
        }
    }
    return slot.ttf.loaded() ? &slot : nullptr;
}

struct PreparedFontData {
    static constexpr uint32_t kMagic = 0x50464E54u;
    uint32_t     magic = kMagic;
    std::string  family_key;
    int          weight = 400;
    bool         italic = false;
    bool         has_latin = false;
    usr::TtfFont ttf;
    FaceKernFast kern;
};

struct FontEngine::Impl {
#ifndef BRWSR_KRNL
    mutable std::shared_mutex mu;
#else
    std::array<std::shared_ptr<const GlyphBitmap>, 8> krnl_pins{};
    size_t krnl_pin_cursor = 0;
#endif
#ifdef BRWSR_HAS_FREETYPE
    FT_Library ft = nullptr;
    bool       ft_init_attempted = false;
    FT_Face    faces[3][4]{}; // [Sans, Serif, Mono][0=reg, 1=bold, 2=italic, 3=bold-italic]
    bool       ft_attempted[3][4]{};
#endif
    const usr::TtfFont* sys_ttf[3][4]{};
    const FaceKernFast* sys_kern[3][4]{};
    bool                sys_ttf_attempted[3][4]{};

    // Case-insensitive per-family @font-face registry (no static family or face limits)
    struct WebFontFace {
        int          weight = 400;
        bool         italic = false;
        bool         has_latin = false;
        usr::TtfFont ttf;
        FaceKernFast kern;
    };

    struct WebFontFamilyEntry {
        uint32_t id = 0;
        uint32_t version = 1;
        std::vector<std::shared_ptr<WebFontFace>> faces;
    };

    std::unordered_map<std::string, WebFontFamilyEntry> web_families;
    // Non-null ONLY if an @font-face explicitly targeted "sans-serif", "serif", or "monospace"
    WebFontFamilyEntry* generic_web_family[3]{};
    // PUA-only icon fonts retained for last-resort PUA (U+E000+) lookup
    std::vector<std::shared_ptr<WebFontFace>> pua_icon_faces;
    uint32_t next_family_id = 1;
    std::atomic<uint64_t> web_font_gen{0};
    std::atomic<size_t> web_font_count{0};

    struct FaceSizeKey {
        uint64_t stack_sig = 0;
        uint32_t face_px = 0;
        bool operator==(const FaceSizeKey& o) const noexcept {
            return face_px == o.face_px && stack_sig == o.stack_sig;
        }
    };
    struct FaceSizeKeyHash {
        size_t operator()(const FaceSizeKey& k) const noexcept {
            uint64_t h = k.stack_sig ^ (static_cast<uint64_t>(k.face_px) * 0x9E3779B97F4A7C15ULL);
            h ^= h >> 33;
            h *= 0xFF51AFD7ED558CCDULL;
            h ^= h >> 33;
            return static_cast<size_t>(h);
        }
    };

    struct GlyphCacheKey {
        uint64_t stack_sig = 0;
        uint32_t cp = 0;
        uint32_t face_px = 0;
        bool operator==(const GlyphCacheKey& o) const noexcept {
            return cp == o.cp && face_px == o.face_px && stack_sig == o.stack_sig;
        }
    };
    struct GlyphCacheKeyHash {
        size_t operator()(const GlyphCacheKey& k) const noexcept {
            uint64_t h = k.stack_sig ^ (static_cast<uint64_t>(k.cp) << 24) ^ k.face_px;
            h ^= h >> 33;
            h *= 0xFF51AFD7ED558CCDULL;
            h ^= h >> 33;
            return static_cast<size_t>(h);
        }
    };

    // Lock-free-hit LRU-bounded glyph bitmap cache (immutable shared_ptr values + atomic recency ticks)
    struct CacheEntry {
        std::shared_ptr<const GlyphBitmap> bmp;
        mutable std::atomic<uint64_t>      last_used_tick{0};
    };
    mutable std::atomic<uint64_t> lru_clock{1};
    std::unordered_map<GlyphCacheKey, CacheEntry, GlyphCacheKeyHash> cache;

    // Read-mostly FontMetrics cache keyed by FaceSizeKey
    std::unordered_map<FaceSizeKey, FontMetrics, FaceSizeKeyHash> metrics_cache;

    // Per-(stack_sig, family, px, weight, italic) fast ASCII advance + kerning table
    struct AsciiMetricsTable {
        float advance[128];
        bool  all_ascii_ready = false;
        bool  has_kern = false;
        bool  use_ft_kern = false;
        const usr::TtfFont* tf = nullptr;
        const FaceKernFast* fk = nullptr;
        float tf_scale = 0.0f;
#ifdef BRWSR_HAS_FREETYPE
        FT_Face ft_face = nullptr;
        FT_UInt ft_gid[128]{};
        bool    ft_gid_ready = false;
        std::vector<int16_t> ft_kern_26_6; // 96*96 lazy cache, INT16_MIN = uncached
#endif
        AsciiMetricsTable() {
            for (int i = 0; i < 128; ++i) advance[i] = -1.0f;
        }
    };
    std::unordered_map<FaceSizeKey, AsciiMetricsTable, FaceSizeKeyHash> ascii_tables;

    static uint32_t make_face_px(FontFamily fam, int px, int weight, bool italic, uint64_t stack_sig) {
        // Collapse weight to 400/700 for generic system fonts (stack_sig == 0) to maximize cache hits;
        // preserve exact weight (100..900) when web fonts are active in the stack.
        const uint32_t w = (stack_sig == 0)
            ? static_cast<uint32_t>(weight >= 600 ? 700 : 400)
            : static_cast<uint32_t>(std::clamp(weight, 100, 900));
        return (static_cast<uint32_t>(static_cast<uint8_t>(fam)) << 20) |
               (w << 9) |
               (static_cast<uint32_t>(italic ? 1u : 0u) << 8) |
               static_cast<uint32_t>(px & 0xFF);
    }

    uint64_t compute_stack_sig_locked(FontFamily fam, const FontFamilyList* families) const {
        if (web_families.empty()) return 0;
        const int fi = std::clamp(static_cast<int>(fam), 0, 2);
        uint64_t sig = 0;
        auto mix_entry = [&](const WebFontFamilyEntry& ent) {
            uint64_t tag = (static_cast<uint64_t>(ent.id) << 32) | static_cast<uint64_t>(ent.version);
            if (sig == 0) {
                sig = tag;
            } else {
                sig ^= tag + 0x9E3779B97F4A7C15ULL + (sig << 6) + (sig >> 2);
                if (sig == 0) sig = 1;
            }
        };
        if (families) {
            for (const auto& name : families->names) {
                auto it = web_families.find(name);
                if (it != web_families.end() && !it->second.faces.empty()) {
                    mix_entry(it->second);
                }
            }
        }
        if (generic_web_family[fi] && !generic_web_family[fi]->faces.empty()) {
            mix_entry(*generic_web_family[fi]);
        }
        return sig;
    }

    Impl() = default;

    ~Impl() {
#ifdef BRWSR_HAS_FREETYPE
        for (int f = 0; f < 3; ++f)
            for (int s = 0; s < 4; ++s)
                if (faces[f][s]) FT_Done_Face(faces[f][s]);
        if (ft) FT_Done_FreeType(ft);
#endif
    }

#ifdef BRWSR_HAS_FREETYPE
    FT_Face ensure_ft_face_locked(int f, int s) {
        if (ft_attempted[f][s]) return faces[f][s];
        ft_attempted[f][s] = true;
        if (!ft_init_attempted) {
            ft_init_attempted = true;
            if (FT_Init_FreeType(&ft) != 0) ft = nullptr;
        }
        if (!ft) return nullptr;
        if (const std::vector<uint8_t>* bytes = get_cached_sys_font_bytes(f, s)) {
            if (FT_New_Memory_Face(ft, bytes->data(), static_cast<FT_Long>(bytes->size()), 0, &faces[f][s]) == 0) {
                return faces[f][s];
            }
            faces[f][s] = nullptr;
        }
        return nullptr;
    }

    FT_Face pick_face(FontFamily fam, bool bold, bool italic) {
        int f = static_cast<int>(fam);
        int s = (bold ? 1 : 0) | (italic ? 2 : 0);
        if (FT_Face fc = ensure_ft_face_locked(f, s)) return fc;
        if (s != 0) {
            if (FT_Face fc = ensure_ft_face_locked(f, 0)) return fc;
        }
        if (f != 0 || s != 0) {
            if (FT_Face fc = ensure_ft_face_locked(0, 0)) return fc;
        }
        return nullptr;
    }
#endif

    void ensure_sys_ttf_locked(int f, int s) {
        if (sys_ttf_attempted[f][s]) return;
        sys_ttf_attempted[f][s] = true;
        if (const CachedSysFontSlot* slot = get_cached_sys_ttf(f, s)) {
            sys_ttf[f][s] = &slot->ttf;
            sys_kern[f][s] = &slot->kern;
        }
    }

    static bool web_face_has_cp(const WebFontFace& f, uint32_t cp) {
        if (!f.ttf.loaded()) return false;
        if (cp == 0u) return true;
        if (cp < 128u) return f.kern.ascii_gid[cp] != 0u;
        return f.ttf.glyph_index(cp) != 0u;
    }

    static const WebFontFace* pick_face_in_entry(const WebFontFamilyEntry& ent,
                                                 int weight, bool italic, uint32_t cp) {
        const int req_w = std::clamp(weight, 100, 900);
        const WebFontFace* best = nullptr;
        int best_score = std::numeric_limits<int>::max();
        for (const auto& sp : ent.faces) {
            if (!sp || !web_face_has_cp(*sp, cp)) continue;
            int italic_pen = (sp->italic == italic) ? 0 : 10000;
            int wdiff = std::abs(sp->weight - req_w);
            int dir_pen = 0;
            if (wdiff > 0) {
                if (req_w >= 500 && sp->weight < req_w) dir_pen = 1;
                else if (req_w <= 400 && sp->weight > req_w) dir_pen = 1;
            }
            int score = italic_pen + wdiff * 2 + dir_pen;
            if (score < best_score) {
                best_score = score;
                best = sp.get();
                if (score == 0) break;
            }
        }
        return best;
    }

    const usr::TtfFont* pick_web_ttf(FontFamily fam, const FontFamilyList* families,
                                     int weight, bool italic, uint32_t cp = 0,
                                     const FaceKernFast** out_kern = nullptr) const {
        if (out_kern) *out_kern = nullptr;
        if (web_families.empty()) return nullptr;
        // CSS Fonts L3 §5.2: walk author font-family stack in priority order
        if (families) {
            for (const auto& name : families->names) {
                auto it = web_families.find(name);
                if (it == web_families.end()) continue;
                if (const WebFontFace* f = pick_face_in_entry(it->second, weight, italic, cp)) {
                    if (out_kern) *out_kern = &f->kern;
                    return &f->ttf;
                }
            }
        }
        // Only check generic web slot if an @font-face explicitly targeted "sans-serif"/"serif"/"monospace"
        const int fi = std::clamp(static_cast<int>(fam), 0, 2);
        if (generic_web_family[fi]) {
            if (const WebFontFace* f = pick_face_in_entry(*generic_web_family[fi], weight, italic, cp)) {
                if (out_kern) *out_kern = &f->kern;
                return &f->ttf;
            }
        }
        // Last-resort PUA icon codepoint fallback (e.g. FontAwesome / icon fonts)
        if (cp >= 0xE000u) {
            for (const auto& ic : pua_icon_faces) {
                if (ic && ic->ttf.loaded() && ic->ttf.glyph_index(cp) != 0u) {
                    if (out_kern) *out_kern = &ic->kern;
                    return &ic->ttf;
                }
            }
        }
        return nullptr;
    }

    const usr::TtfFont* pick_sys_ttf(FontFamily fam, bool bold, bool italic,
                                     const FaceKernFast** out_kern = nullptr) {
        if (out_kern) *out_kern = nullptr;
        int f = static_cast<int>(fam);
        int s = (bold ? 1 : 0) | (italic ? 2 : 0);
        ensure_sys_ttf_locked(f, s);
        if (sys_ttf[f][s]) {
            if (out_kern) *out_kern = sys_kern[f][s];
            return sys_ttf[f][s];
        }
        if (s != 0) {
            ensure_sys_ttf_locked(f, 0);
            if (sys_ttf[f][0]) {
                if (out_kern) *out_kern = sys_kern[f][0];
                return sys_ttf[f][0];
            }
        }
        if (f != 0 || s != 0) {
            ensure_sys_ttf_locked(0, 0);
            if (sys_ttf[0][0]) {
                if (out_kern) *out_kern = sys_kern[0][0];
                return sys_ttf[0][0];
            }
        }
        return nullptr;
    }

    const usr::TtfFont* pick_ttf(FontFamily fam, const FontFamilyList* families,
                                 int weight, bool italic, uint32_t cp = 0,
                                 const FaceKernFast** out_kern = nullptr) {
        if (const usr::TtfFont* wf = pick_web_ttf(fam, families, weight, italic, cp, out_kern)) {
            return wf;
        }
        return pick_sys_ttf(fam, weight >= 600, italic, out_kern);
    }

    // Const-safe lookup for already-loaded faces (used during parallel glyph prewarm under shared_lock)
    const usr::TtfFont* pick_ttf_loaded_only(FontFamily fam, const FontFamilyList* families,
                                             int weight, bool italic, uint32_t cp) const {
        if (const usr::TtfFont* wf = pick_web_ttf(fam, families, weight, italic, cp)) {
            return wf;
        }
        int f = static_cast<int>(fam);
        int s = ((weight >= 600) ? 1 : 0) | (italic ? 2 : 0);
        if (sys_ttf[f][s]) return sys_ttf[f][s];
        if (sys_ttf[f][0]) return sys_ttf[f][0];
        if (sys_ttf[0][0]) return sys_ttf[0][0];
        return nullptr;
    }

    void evict_lru_if_needed() {
        const size_t max_entries = std::max<size_t>(256u, active_memory_profile().glyph_cache_max);
        if (cache.size() <= max_entries) return;
        const size_t headroom = std::min<size_t>(max_entries / 8u, max_entries - 1u);
        const size_t target_size = max_entries - headroom;
        const size_t evict_count = (cache.size() > target_size) ? (cache.size() - target_size) : 1u;
        std::vector<std::pair<uint64_t, GlyphCacheKey>> entries;
        entries.reserve(cache.size());
        for (const auto& kv : cache) {
            entries.emplace_back(kv.second.last_used_tick.load(std::memory_order_relaxed), kv.first);
        }
        if (evict_count < entries.size()) {
            std::nth_element(entries.begin(),
                             entries.begin() + static_cast<ptrdiff_t>(evict_count),
                             entries.end(),
                             [](const auto& a, const auto& b) { return a.first < b.first; });
        }
        const size_t n = std::min(evict_count, entries.size());
        for (size_t i = 0; i < n; ++i) {
            cache.erase(entries[i].second);
        }
    }

    void touch_entry(const CacheEntry& e) const {
#ifndef BRWSR_KRNL
        uint64_t tick = lru_clock.load(std::memory_order_relaxed);
        if ((++g_glyph_tls_pins.hit_stride & 63u) == 0u) {
            tick = lru_clock.fetch_add(1u, std::memory_order_relaxed) + 1u;
        }
        if (e.last_used_tick.load(std::memory_order_relaxed) != tick) {
            e.last_used_tick.store(tick, std::memory_order_relaxed);
        }
#else
        e.last_used_tick.store(lru_clock.fetch_add(1u, std::memory_order_relaxed),
                               std::memory_order_relaxed);
#endif
    }

    std::shared_ptr<const GlyphBitmap> get_glyph_locked(uint32_t cp, FontFamily fam,
                                                        float size_px, int weight, bool italic,
                                                        const FontFamilyList* families) {
        const bool bold = weight >= 600;
        const int px = std::clamp(static_cast<int>(std::round(size_px)), 6, 128);
        const uint64_t sig = compute_stack_sig_locked(fam, families);
        const GlyphCacheKey key{sig, cp, make_face_px(fam, px, weight, italic, sig)};
        auto it = cache.find(key);
        if (it != cache.end()) {
            touch_entry(it->second);
            return it->second.bmp;
        }

        auto g = std::make_shared<GlyphBitmap>();
        bool rasterized = false;
        // First check matching per-family @font-face (never shadowed by FreeType system fonts)
        if (const usr::TtfFont* wf = pick_web_ttf(fam, families, weight, italic, cp)) {
            usr::TtfGlyph tg;
            if (wf->rasterize(cp, static_cast<float>(px), tg)) {
                g->width = tg.width;
                g->height = tg.height;
                g->bearing_x = tg.bearing_x;
                g->bearing_y = tg.bearing_y;
                g->advance = tg.advance;
                g->alpha = std::move(tg.alpha);
                rasterized = true;
            }
        }
#ifdef BRWSR_HAS_FREETYPE
        if (!rasterized) {
            if (FT_Face face = pick_face(fam, bold, italic)) {
                FT_Set_Pixel_Sizes(face, 0, static_cast<FT_UInt>(px));
                if (FT_Load_Char(face, cp, FT_LOAD_RENDER) == 0) {
                    FT_GlyphSlot slot = face->glyph;
                    g->width = static_cast<int>(slot->bitmap.width);
                    g->height = static_cast<int>(slot->bitmap.rows);
                    g->bearing_x = slot->bitmap_left;
                    g->bearing_y = slot->bitmap_top;
                    g->advance = static_cast<float>(slot->advance.x) / 64.0f;
                    if (g->width > 0 && g->height > 0 && slot->bitmap.buffer) {
                        g->alpha.assign(static_cast<size_t>(g->width) * g->height, 0);
                        const int pitch = slot->bitmap.pitch;
                        const int abs_pitch = (pitch < 0) ? -pitch : pitch;
                        for (int y = 0; y < g->height; ++y) {
                            const int sy = (pitch < 0) ? (g->height - 1 - y) : y;
                            const uint8_t* src = slot->bitmap.buffer + static_cast<size_t>(sy) * static_cast<size_t>(abs_pitch);
                            uint8_t* dst = g->alpha.data() + static_cast<size_t>(y) * static_cast<size_t>(g->width);
                            if (slot->bitmap.pixel_mode == FT_PIXEL_MODE_MONO) {
                                for (int x = 0; x < g->width && (x >> 3) < abs_pitch; ++x)
                                    dst[x] = (src[x >> 3] & (0x80u >> (x & 7))) ? 255 : 0;
                            } else if (slot->bitmap.pixel_mode == FT_PIXEL_MODE_GRAY) {
                                int copy_w = std::min(g->width, abs_pitch);
                                if (copy_w > 0) std::memcpy(dst, src, static_cast<size_t>(copy_w));
                            }
                        }
                    }
                    rasterized = true;
                }
            }
        }
#endif
        if (!rasterized) {
            if (const usr::TtfFont* tf = pick_sys_ttf(fam, bold, italic)) {
                usr::TtfGlyph tg;
                if (tf->rasterize(cp, static_cast<float>(px), tg)) {
                    g->width = tg.width;
                    g->height = tg.height;
                    g->bearing_x = tg.bearing_x;
                    g->bearing_y = tg.bearing_y;
                    g->advance = tg.advance;
                    g->alpha = std::move(tg.alpha);
                    rasterized = true;
                }
            }
        }
        if (!rasterized) {
            *g = rasterize_fallback(cp, size_px, bold);
        }

        auto& entry = cache[key];
        entry.bmp = g;
        entry.last_used_tick.store(
            lru_clock.fetch_add(1u, std::memory_order_relaxed) + 1u,
            std::memory_order_relaxed);
        evict_lru_if_needed();
        return g;
    }

    AsciiMetricsTable& get_ascii_table_locked(FontFamily fam, float size_px, int weight, bool italic,
                                              const FontFamilyList* families) {
        const int px = std::clamp(static_cast<int>(std::round(size_px)), 6, 128);
        const uint64_t sig = compute_stack_sig_locked(fam, families);
        const FaceSizeKey key{sig, make_face_px(fam, px, weight, italic, sig)};
        auto it = ascii_tables.find(key);
        if (it != ascii_tables.end()) return it->second;

        if (ascii_tables.size() >= 128u) ascii_tables.clear();
        auto& tbl = ascii_tables[key];
#ifdef BRWSR_HAS_FREETYPE
        const bool bold = weight >= 600;
        // When no web font applies to this stack, FreeType handles system faces directly.
        const bool has_web = (sig != 0);
        tbl.ft_face = has_web ? nullptr : pick_face(fam, bold, italic);
        if (tbl.ft_face) {
            if (FT_HAS_KERNING(tbl.ft_face)) {
                tbl.has_kern = true;
                tbl.use_ft_kern = true;
            }
            return tbl;
        }
#endif
        const FaceKernFast* fk = nullptr;
        const usr::TtfFont* tf = pick_ttf(fam, families, weight, italic, 0, &fk);
        tbl.tf = tf;
        tbl.fk = fk;
        if (tf) {
            tbl.tf_scale = tf->scale_for_pixel_height(static_cast<float>(px));
            if (fk && fk->has_ascii_kern) {
                tbl.has_kern = true;
            }
        }
        return tbl;
    }

    // Fast advance-only lookup (never rasterizes glyph bitmaps during CSS layout or measurement!).
    float advance_locked(uint32_t cp, FontFamily fam, float size_px, int weight, bool italic,
                         const FontFamilyList* families) {
        const bool bold = weight >= 600;
        const int px = std::clamp(static_cast<int>(std::round(size_px)), 6, 128);
        if (const usr::TtfFont* wf = pick_web_ttf(fam, families, weight, italic, cp)) {
            return wf->advance(cp, static_cast<float>(px));
        }
#ifdef BRWSR_HAS_FREETYPE
        if (cp < 0xE000u) {
            if (FT_Face face = pick_face(fam, bold, italic)) {
                FT_Set_Pixel_Sizes(face, 0, static_cast<FT_UInt>(px));
                if (FT_Load_Char(face, cp, FT_LOAD_DEFAULT) == 0) {
                    return static_cast<float>(face->glyph->advance.x) / 64.0f;
                }
            }
        }
#endif
        if (const usr::TtfFont* tf = pick_sys_ttf(fam, bold, italic)) {
            return tf->advance(cp, static_cast<float>(px));
        }
        return fallback_advance(size_px);
    }

    float ascii_advance_locked(AsciiMetricsTable& tbl, uint8_t ch, FontFamily fam,
                               float size_px, int weight, bool italic,
                               const FontFamilyList* families) {
        float adv = tbl.advance[ch];
        if (adv >= 0.0f) return adv;
        const bool bold = weight >= 600;
        const int px = std::clamp(static_cast<int>(std::round(size_px)), 6, 128);
        const FaceKernFast* fk = nullptr;
        if (const usr::TtfFont* wf = pick_web_ttf(fam, families, weight, italic, ch, &fk)) {
            if (fk) adv = wf->advance_for_gid(fk->ascii_gid[ch], static_cast<float>(px));
            else adv = wf->advance(ch, static_cast<float>(px));
            tbl.advance[ch] = adv;
            return adv;
        }
#ifdef BRWSR_HAS_FREETYPE
        if (tbl.ft_face) {
            FT_Set_Pixel_Sizes(tbl.ft_face, 0, static_cast<FT_UInt>(px));
            if (FT_Load_Char(tbl.ft_face, ch, FT_LOAD_DEFAULT) == 0) {
                adv = static_cast<float>(tbl.ft_face->glyph->advance.x) / 64.0f;
                tbl.advance[ch] = adv;
                return adv;
            }
        }
#endif
        if (const usr::TtfFont* tf = pick_sys_ttf(fam, bold, italic, &fk)) {
            if (fk) adv = tf->advance_for_gid(fk->ascii_gid[ch], static_cast<float>(px));
            else adv = tf->advance(ch, static_cast<float>(px));
            tbl.advance[ch] = adv;
            return adv;
        }
        adv = fallback_advance(size_px);
        tbl.advance[ch] = adv;
        return adv;
    }

    float ascii_kerning_locked(AsciiMetricsTable& tbl, uint8_t left, uint8_t right, int px) {
        if (!tbl.has_kern) return 0.0f;
        if (tbl.fk && tbl.fk->has_ascii_kern) {
            int16_t k = tbl.fk->lookup_ascii_fu(left, right);
            return k ? (static_cast<float>(k) * tbl.tf_scale) : 0.0f;
        }
#ifdef BRWSR_HAS_FREETYPE
        if (tbl.use_ft_kern && tbl.ft_face && left >= 32u && left < 128u && right >= 32u && right < 128u) {
            if (!tbl.ft_gid_ready) {
                for (uint32_t c = 0; c < 128u; ++c) tbl.ft_gid[c] = FT_Get_Char_Index(tbl.ft_face, c);
                tbl.ft_kern_26_6.assign(96u * 96u, std::numeric_limits<int16_t>::min());
                tbl.ft_gid_ready = true;
            }
            const size_t idx = static_cast<size_t>(left - 32u) * 96u + static_cast<size_t>(right - 32u);
            int16_t cached = tbl.ft_kern_26_6[idx];
            if (cached != std::numeric_limits<int16_t>::min()) {
                return static_cast<float>(cached) / 64.0f;
            }
            FT_UInt lg = tbl.ft_gid[left];
            FT_UInt rg = tbl.ft_gid[right];
            int16_t val = 0;
            if (lg && rg) {
                FT_Set_Pixel_Sizes(tbl.ft_face, 0, static_cast<FT_UInt>(px));
                FT_Vector delta{};
                if (FT_Get_Kerning(tbl.ft_face, lg, rg, FT_KERNING_DEFAULT, &delta) == 0) {
                    val = static_cast<int16_t>(std::clamp<long>(delta.x, -32767L, 32767L));
                }
            }
            tbl.ft_kern_26_6[idx] = val;
            return static_cast<float>(val) / 64.0f;
        }
#else
        (void)left; (void)right; (void)px;
#endif
        return 0.0f;
    }

    float kerning_locked(uint32_t left_cp, uint32_t right_cp, FontFamily fam,
                         float size_px, int weight, bool italic,
                         const FontFamilyList* families) {
        if (left_cp == 0 || right_cp == 0) return 0.0f;
        const bool bold = weight >= 600;
        const int px_i = std::clamp(static_cast<int>(std::round(size_px)), 6, 128);
        if (left_cp < 128u && right_cp < 128u) {
            auto& tbl = get_ascii_table_locked(fam, size_px, weight, italic, families);
            return ascii_kerning_locked(tbl, static_cast<uint8_t>(left_cp), static_cast<uint8_t>(right_cp), px_i);
        }
        const float px = static_cast<float>(px_i);
        const FaceKernFast* fk = nullptr;
        const usr::TtfFont* wf_l = pick_web_ttf(fam, families, weight, italic, left_cp, &fk);
        if (wf_l) {
            // Only kern when both codepoints resolve to the same web font face
            const usr::TtfFont* wf_r = pick_web_ttf(fam, families, weight, italic, right_cp);
            if (wf_r != wf_l) return 0.0f;
            if (fk && !fk->table.empty()) {
                uint32_t lg = (left_cp < 128u) ? fk->ascii_gid[left_cp] : wf_l->glyph_index(left_cp);
                uint32_t rg = (right_cp < 128u) ? fk->ascii_gid[right_cp] : wf_l->glyph_index(right_cp);
                if (lg != 0 && rg != 0) {
                    int16_t k = fk->table.lookup(lg, rg);
                    if (k != 0) return static_cast<float>(k) * wf_l->scale_for_pixel_height(px);
                }
                return 0.0f;
            }
            return wf_l->kerning(left_cp, right_cp, px);
        }
#ifdef BRWSR_HAS_FREETYPE
        if (left_cp < 0xE000u && right_cp < 0xE000u) {
            if (FT_Face face = pick_face(fam, bold, italic)) {
                if (FT_HAS_KERNING(face)) {
                    FT_Set_Pixel_Sizes(face, 0, static_cast<FT_UInt>(px_i));
                    FT_UInt lg = FT_Get_Char_Index(face, left_cp);
                    FT_UInt rg = FT_Get_Char_Index(face, right_cp);
                    if (lg && rg) {
                        FT_Vector delta{};
                        if (FT_Get_Kerning(face, lg, rg, FT_KERNING_DEFAULT, &delta) == 0) {
                            return static_cast<float>(delta.x) / 64.0f;
                        }
                    }
                }
                return 0.0f;
            }
        }
#endif
        if (const usr::TtfFont* tf = pick_sys_ttf(fam, bold, italic, &fk)) {
            if (fk && !fk->table.empty()) {
                uint32_t lg = (left_cp < 128u) ? fk->ascii_gid[left_cp] : tf->glyph_index(left_cp);
                uint32_t rg = (right_cp < 128u) ? fk->ascii_gid[right_cp] : tf->glyph_index(right_cp);
                if (lg != 0 && rg != 0) {
                    int16_t k = fk->table.lookup(lg, rg);
                    if (k != 0) return static_cast<float>(k) * tf->scale_for_pixel_height(px);
                }
                return 0.0f;
            }
            float kv = tf->kerning(left_cp, right_cp, px);
            if (kv != 0.0f) return kv;
        }
        return 0.0f;
    }

    std::vector<ShapedGlyph> layout_text_locked(std::string_view utf8_text, FontFamily fam,
                                                float size_px, int weight, bool italic,
                                                TextDirection base_dir,
                                                const FontFamilyList* families) {
        const size_t n = utf8_text.size();
        if (n == 0) return {};

        // Fast path: pure ASCII LTR text (zero BiDi, zero UTF-8 decoding, O(1) table lookup)
        if (base_dir != TextDirection::Rtl) {
            bool all_ascii = true;
            for (size_t i = 0; i < n; ++i) {
                if (static_cast<uint8_t>(utf8_text[i]) >= 0x80u) { all_ascii = false; break; }
            }
            if (all_ascii) {
                const int px_i = std::clamp(static_cast<int>(std::round(size_px)), 6, 128);
                auto& tbl = get_ascii_table_locked(fam, size_px, weight, italic, families);
                std::vector<ShapedGlyph> out;
                out.reserve(n);
                float pen_x = 0.0f;
                uint8_t prev = 0;
                for (size_t i = 0; i < n; ++i) {
                    const uint8_t ch = static_cast<uint8_t>(utf8_text[i]);
                    if (i > 0 && tbl.has_kern) pen_x += ascii_kerning_locked(tbl, prev, ch, px_i);
                    const float adv = ascii_advance_locked(tbl, ch, fam, size_px, weight, italic, families);
                    out.push_back({static_cast<uint32_t>(ch), pen_x, adv, false});
                    pen_x += adv;
                    prev = ch;
                }
                return out;
            }
        }

        std::vector<uint32_t> logical;
        logical.reserve(n);
        utf8::decode(utf8_text.data(), n, [&](uint32_t cp) {
            if (cp == utf8::kInvalid) cp = utf8::kReplacement;
            logical.push_back(cp);
        });

        std::vector<BidiVisualItem> visual;
        bidi_resolve_visual(logical, base_dir, visual);

        std::vector<ShapedGlyph> out;
        out.reserve(visual.size());
        float pen_x = 0.0f;
        uint32_t prev_cp = 0;
        for (size_t i = 0; i < visual.size(); ++i) {
            const uint32_t cp = visual[i].cp;
            if (i > 0) pen_x += kerning_locked(prev_cp, cp, fam, size_px, weight, italic, families);
            const float adv = advance_locked(cp, fam, size_px, weight, italic, families);
            out.push_back({cp, pen_x, adv, (visual[i].level & 1u) != 0});
            pen_x += adv;
            prev_cp = cp;
        }
        return out;
    }
};

FontEngine::FontEngine() : _impl(std::make_unique<Impl>()) {}
FontEngine::~FontEngine() = default;

FontMetrics FontEngine::metrics(FontFamily fam, float size_px, int weight, bool italic,
                                const FontFamilyList* families) {
    const bool bold = weight >= 600;
    const int px = std::clamp(static_cast<int>(std::round(size_px)), 6, 128);

#ifndef BRWSR_KRNL
    {
        std::shared_lock<std::shared_mutex> slk(_impl->mu);
        const uint64_t sig = _impl->compute_stack_sig_locked(fam, families);
        const Impl::FaceSizeKey key{sig, Impl::make_face_px(fam, px, weight, italic, sig)};
        auto it = _impl->metrics_cache.find(key);
        if (it != _impl->metrics_cache.end()) return it->second;
    }
    std::unique_lock<std::shared_mutex> ulk(_impl->mu);
#endif
    const uint64_t sig = _impl->compute_stack_sig_locked(fam, families);
    const Impl::FaceSizeKey key{sig, Impl::make_face_px(fam, px, weight, italic, sig)};
    auto it = _impl->metrics_cache.find(key);
    if (it != _impl->metrics_cache.end()) return it->second;

    FontMetrics m;
    const float fpx = static_cast<float>(px);
    m.ascent = fpx * 0.8f;
    m.descent = fpx * 0.2f;
    m.line_height = fpx * 1.3f;
    bool got = false;
    if (const usr::TtfFont* wf = _impl->pick_web_ttf(fam, families, weight, italic, 0)) {
        float sc = wf->scale_for_pixel_height(fpx);
        float gap = 0.0f;
        wf->vmetrics(sc, m.ascent, m.descent, gap);
        m.line_height = m.ascent + m.descent + gap;
        got = true;
    }
#ifdef BRWSR_HAS_FREETYPE
    if (!got) {
        if (FT_Face face = _impl->pick_face(fam, bold, italic)) {
            FT_Set_Pixel_Sizes(face, 0, static_cast<FT_UInt>(px));
            m.ascent = static_cast<float>(face->size->metrics.ascender) / 64.0f;
            m.descent = -static_cast<float>(face->size->metrics.descender) / 64.0f;
            m.line_height = static_cast<float>(face->size->metrics.height) / 64.0f;
            got = true;
        }
    }
#endif
    if (!got) {
        if (const usr::TtfFont* tf = _impl->pick_sys_ttf(fam, bold, italic)) {
            float sc = tf->scale_for_pixel_height(fpx);
            float gap = 0.0f;
            tf->vmetrics(sc, m.ascent, m.descent, gap);
            m.line_height = m.ascent + m.descent + gap;
        }
    }
    if (_impl->metrics_cache.size() >= 512u) _impl->metrics_cache.clear();
    _impl->metrics_cache.emplace(key, m);
    return m;
}

std::shared_ptr<const GlyphBitmap> FontEngine::glyph_shared(uint32_t cp, FontFamily fam,
                                                            float size_px, int weight, bool italic,
                                                            const FontFamilyList* families) {
#ifndef BRWSR_KRNL
    const int px = std::clamp(static_cast<int>(std::round(size_px)), 6, 128);
    {
        std::shared_lock<std::shared_mutex> slk(_impl->mu);
        const uint64_t sig = _impl->compute_stack_sig_locked(fam, families);
        const Impl::GlyphCacheKey key{sig, cp, Impl::make_face_px(fam, px, weight, italic, sig)};
        auto it = _impl->cache.find(key);
        if (it != _impl->cache.end()) {
            _impl->touch_entry(it->second);
            return it->second.bmp;
        }
    }
    std::unique_lock<std::shared_mutex> ulk(_impl->mu);
#endif
    return _impl->get_glyph_locked(cp, fam, size_px, weight, italic, families);
}

const GlyphBitmap& FontEngine::glyph(uint32_t cp, FontFamily fam, float size_px, int weight, bool italic,
                                     const FontFamilyList* families) {
    std::shared_ptr<const GlyphBitmap> sp = glyph_shared(cp, fam, size_px, weight, italic, families);
#ifndef BRWSR_KRNL
    return g_glyph_tls_pins.pin(std::move(sp));
#else
    auto& dst = _impl->krnl_pins[_impl->krnl_pin_cursor];
    dst = std::move(sp);
    _impl->krnl_pin_cursor = (_impl->krnl_pin_cursor + 1u) & 7u;
    return *dst;
#endif
}

float FontEngine::kerning(uint32_t left_cp, uint32_t right_cp, FontFamily fam,
                          float size_px, int weight, bool italic,
                          const FontFamilyList* families) {
    if (left_cp == 0 || right_cp == 0) return 0.0f;
#ifndef BRWSR_KRNL
    if (left_cp < 128u && right_cp < 128u) {
        const int px_i = std::clamp(static_cast<int>(std::round(size_px)), 6, 128);
        std::shared_lock<std::shared_mutex> slk(_impl->mu);
        const uint64_t sig = _impl->compute_stack_sig_locked(fam, families);
        const Impl::FaceSizeKey tbl_key{sig, Impl::make_face_px(fam, px_i, weight, italic, sig)};
        auto it = _impl->ascii_tables.find(tbl_key);
        if (it != _impl->ascii_tables.end()) {
            const auto& tbl = it->second;
            if (!tbl.has_kern) return 0.0f;
            if (tbl.fk && tbl.fk->has_ascii_kern) {
                int16_t k = tbl.fk->lookup_ascii_fu(left_cp, right_cp);
                return k ? (static_cast<float>(k) * tbl.tf_scale) : 0.0f;
            }
#ifdef BRWSR_HAS_FREETYPE
            if (tbl.use_ft_kern && tbl.ft_gid_ready &&
                left_cp >= 32u && left_cp < 128u && right_cp >= 32u && right_cp < 128u) {
                const size_t idx = static_cast<size_t>(left_cp - 32u) * 96u + static_cast<size_t>(right_cp - 32u);
                int16_t cached = tbl.ft_kern_26_6[idx];
                if (cached != std::numeric_limits<int16_t>::min()) {
                    return static_cast<float>(cached) / 64.0f;
                }
            }
#endif
        }
    }
    std::unique_lock<std::shared_mutex> ulk(_impl->mu);
#endif
    return _impl->kerning_locked(left_cp, right_cp, fam, size_px, weight, italic, families);
}

std::vector<ShapedGlyph> FontEngine::layout_text(std::string_view utf8_text, FontFamily fam,
                                                 float size_px, int weight, bool italic,
                                                 TextDirection base_dir,
                                                 const FontFamilyList* families) {
    const size_t n = utf8_text.size();
    if (n == 0) return {};
#ifndef BRWSR_KRNL
    if (base_dir != TextDirection::Rtl) {
        const int px_i = std::clamp(static_cast<int>(std::round(size_px)), 6, 128);
        std::shared_lock<std::shared_mutex> slk(_impl->mu);
        const uint64_t sig = _impl->compute_stack_sig_locked(fam, families);
        const Impl::FaceSizeKey tbl_key{sig, Impl::make_face_px(fam, px_i, weight, italic, sig)};
        auto it = _impl->ascii_tables.find(tbl_key);
        if (it != _impl->ascii_tables.end()) {
            const auto& tbl = it->second;
            std::vector<ShapedGlyph> out;
            out.reserve(n);
            float pen_x = 0.0f;
            uint8_t prev = 0;
            bool ok = true;
            for (size_t i = 0; i < n; ++i) {
                const uint8_t ch = static_cast<uint8_t>(utf8_text[i]);
                if (ch >= 0x80u) { ok = false; break; }
                const float adv = tbl.advance[ch];
                if (adv < 0.0f) { ok = false; break; }
                if (i > 0 && tbl.has_kern) {
                    if (tbl.fk && tbl.fk->has_ascii_kern) {
                        int16_t k = tbl.fk->lookup_ascii_fu(prev, ch);
                        if (k) pen_x += static_cast<float>(k) * tbl.tf_scale;
                    }
#ifdef BRWSR_HAS_FREETYPE
                    else if (tbl.use_ft_kern && prev >= 32u && prev < 128u && ch >= 32u && ch < 128u) {
                        if (!tbl.ft_gid_ready) { ok = false; break; }
                        const size_t idx = static_cast<size_t>(prev - 32u) * 96u + static_cast<size_t>(ch - 32u);
                        int16_t cached = tbl.ft_kern_26_6[idx];
                        if (cached == std::numeric_limits<int16_t>::min()) { ok = false; break; }
                        pen_x += static_cast<float>(cached) / 64.0f;
                    }
#endif
                }
                out.push_back({static_cast<uint32_t>(ch), pen_x, adv, false});
                pen_x += adv;
                prev = ch;
            }
            if (ok) return out;
        }
    }
    std::unique_lock<std::shared_mutex> ulk(_impl->mu);
#endif
    return _impl->layout_text_locked(utf8_text, fam, size_px, weight, italic, base_dir, families);
}

float FontEngine::measure_text(std::string_view utf8_text, FontFamily fam, float size_px, int weight, bool italic,
                               const FontFamilyList* families) {
    const size_t n = utf8_text.size();
    if (n == 0) return 0.0f;
    const int px_i = std::clamp(static_cast<int>(std::round(size_px)), 6, 128);
#ifndef BRWSR_KRNL
    {
        std::shared_lock<std::shared_mutex> slk(_impl->mu);
        const uint64_t sig = _impl->compute_stack_sig_locked(fam, families);
        const Impl::FaceSizeKey tbl_key{sig, Impl::make_face_px(fam, px_i, weight, italic, sig)};
        auto it = _impl->ascii_tables.find(tbl_key);
        if (it != _impl->ascii_tables.end()) {
            const auto& tbl = it->second;
            float w = 0.0f;
            uint8_t prev = 0;
            bool ok = true;
            for (size_t i = 0; i < n; ++i) {
                const uint8_t b = static_cast<uint8_t>(utf8_text[i]);
                if (b >= 0x80u) { ok = false; break; }
                const float adv = tbl.advance[b];
                if (adv < 0.0f) { ok = false; break; }
                if (i > 0 && tbl.has_kern) {
                    if (tbl.fk && tbl.fk->has_ascii_kern) {
                        int16_t k = tbl.fk->lookup_ascii_fu(prev, b);
                        if (k) w += static_cast<float>(k) * tbl.tf_scale;
                    }
#ifdef BRWSR_HAS_FREETYPE
                    else if (tbl.use_ft_kern && prev >= 32u && prev < 128u && b >= 32u && b < 128u) {
                        if (!tbl.ft_gid_ready) { ok = false; break; }
                        const size_t idx = static_cast<size_t>(prev - 32u) * 96u + static_cast<size_t>(b - 32u);
                        int16_t cached = tbl.ft_kern_26_6[idx];
                        if (cached == std::numeric_limits<int16_t>::min()) { ok = false; break; }
                        w += static_cast<float>(cached) / 64.0f;
                    }
#endif
                }
                w += adv;
                prev = b;
            }
            if (ok) return w;
        }
    }
    std::unique_lock<std::shared_mutex> ulk(_impl->mu);
#endif
    auto& tbl = _impl->get_ascii_table_locked(fam, size_px, weight, italic, families);

    // Single-pass ASCII fast path (no double UTF-8 decode, no BiDi scan, O(1) advance & kerning)
    float w = 0.0f;
    uint32_t prev_cp = 0;
    size_t i = 0;
    for (; i < n; ++i) {
        const uint8_t b = static_cast<uint8_t>(utf8_text[i]);
        if (b >= 0x80u) break;
        if (i > 0 && tbl.has_kern) {
            w += _impl->ascii_kerning_locked(tbl, static_cast<uint8_t>(prev_cp), b, px_i);
        }
        w += _impl->ascii_advance_locked(tbl, b, fam, size_px, weight, italic, families);
        prev_cp = b;
    }
    if (i == n) return w;

    // Non-ASCII encountered at offset i: check remaining bytes for RTL
    bool has_rtl = false;
    utf8::decode(utf8_text.data() + i, n - i, [&](uint32_t cp) {
        if (cp != utf8::kInvalid && is_rtl_codepoint(cp)) has_rtl = true;
    });
    if (has_rtl) {
        auto laid = _impl->layout_text_locked(utf8_text, fam, size_px, weight, italic, TextDirection::Auto, families);
        return laid.empty() ? 0.0f : (laid.back().x + laid.back().advance);
    }

    bool first = (i == 0);
    utf8::decode(utf8_text.data() + i, n - i, [&](uint32_t cp) {
        if (cp == utf8::kInvalid) cp = utf8::kReplacement;
        if (!first) w += _impl->kerning_locked(prev_cp, cp, fam, size_px, weight, italic, families);
        if (cp < 128u) {
            w += _impl->ascii_advance_locked(tbl, static_cast<uint8_t>(cp), fam, size_px, weight, italic, families);
        } else {
            w += _impl->advance_locked(cp, fam, size_px, weight, italic, families);
        }
        prev_cp = cp;
        first = false;
    });
    return w;
}

namespace {

// Unpacks WOFF 1.0 ("wOFF", RFC/W3C WOFF File Format 1.0) into a standard SFNT/TTF byte buffer.
bool unpack_woff1(const uint8_t* data, size_t len, std::vector<uint8_t>& out_sfnt) {
    constexpr uint32_t kMaxWoff1TableBytes = 32u << 20;      // 32 MiB per table
    constexpr uint64_t kMaxWoff1TotalSfntBytes = 64ULL << 20; // 64 MiB cumulative SFNT cap
    if (!data || len < 44 || std::memcmp(data, "wOFF", 4) != 0) return false;
    uint32_t flavor = abi::rd_be32(data + 4);
    uint16_t num_tables = abi::rd_be16(data + 12);
    if (num_tables == 0 || num_tables > 256) return false;
    if (44u + static_cast<size_t>(num_tables) * 20u > len) return false;

    const size_t hdr_sz = 12u + static_cast<size_t>(num_tables) * 16u;
    uint64_t planned_total = static_cast<uint64_t>(hdr_sz);
    for (uint16_t i = 0; i < num_tables; ++i) {
        const uint8_t* ent = data + 44u + static_cast<size_t>(i) * 20u;
        const uint32_t off = abi::rd_be32(ent + 4);
        const uint32_t comp_len = abi::rd_be32(ent + 8);
        const uint32_t orig_len = abi::rd_be32(ent + 12);
        if (comp_len > len || off > len - comp_len) return false;
        if (comp_len > orig_len) return false;
        if (orig_len > kMaxWoff1TableBytes) return false;
        const uint64_t padded = (static_cast<uint64_t>(orig_len) + 3ULL) & ~3ULL;
        if (padded > kMaxWoff1TotalSfntBytes || planned_total > kMaxWoff1TotalSfntBytes - padded) {
            return false; // Guard against cumulative multi-table decompression bomb
        }
        planned_total += padded;
    }

    uint16_t search_range = 1, entry_selector = 0;
    while (static_cast<uint32_t>(search_range) * 2u <= num_tables) {
        search_range = static_cast<uint16_t>(search_range * 2u);
        ++entry_selector;
    }
    search_range = static_cast<uint16_t>(search_range * 16u);
    uint16_t range_shift = static_cast<uint16_t>(num_tables * 16u - search_range);

    out_sfnt.clear();
    out_sfnt.reserve(static_cast<size_t>(planned_total));
    out_sfnt.assign(hdr_sz, 0);
    abi::wr_be32(out_sfnt.data() + 0, flavor);
    abi::wr_be16(out_sfnt.data() + 4, num_tables);
    abi::wr_be16(out_sfnt.data() + 6, search_range);
    abi::wr_be16(out_sfnt.data() + 8, entry_selector);
    abi::wr_be16(out_sfnt.data() + 10, range_shift);

    for (uint16_t i = 0; i < num_tables; ++i) {
        const uint8_t* ent = data + 44u + static_cast<size_t>(i) * 20u;
        uint32_t tag = abi::rd_be32(ent + 0);
        uint32_t off = abi::rd_be32(ent + 4);
        uint32_t comp_len = abi::rd_be32(ent + 8);
        uint32_t orig_len = abi::rd_be32(ent + 12);
        uint32_t orig_csum = abi::rd_be32(ent + 16);
        if (comp_len > len || off > len - comp_len) return false;
        if (orig_len > kMaxWoff1TableBytes) return false;
        const uint64_t padded = (static_cast<uint64_t>(orig_len) + 3ULL) & ~3ULL;
        if (padded > kMaxWoff1TotalSfntBytes ||
            static_cast<uint64_t>(out_sfnt.size()) > kMaxWoff1TotalSfntBytes - padded) {
            out_sfnt.clear();
            return false;
        }

        std::vector<uint8_t> table_bytes;
        if (comp_len < orig_len) {
            table_bytes.resize(orig_len);
            size_t actual = 0;
            if (!usr::inflate_zlib(data + off, comp_len, table_bytes.data(), table_bytes.size(), &actual) ||
                actual != orig_len) {
                out_sfnt.clear();
                return false;
            }
        } else if (comp_len == orig_len) {
            table_bytes.assign(data + off, data + off + orig_len);
        } else {
            out_sfnt.clear();
            return false;
        }

        uint32_t dst_off = static_cast<uint32_t>(out_sfnt.size());
        out_sfnt.insert(out_sfnt.end(), table_bytes.begin(), table_bytes.end());
        while (out_sfnt.size() & 3u) out_sfnt.push_back(0);

        uint8_t* sf_ent = out_sfnt.data() + 12u + static_cast<size_t>(i) * 16u;
        abi::wr_be32(sf_ent + 0, tag);
        abi::wr_be32(sf_ent + 4, orig_csum);
        abi::wr_be32(sf_ent + 8, dst_off);
        abi::wr_be32(sf_ent + 12, orig_len);
    }
    return true;
}

} // namespace

void FontEngine::fill_ascii_snapshot(FontFamily fam, float size_px, int weight, bool italic,
                                     AsciiMetricsSnapshot& out,
                                     const FontFamilyList* families) {
    auto copy_out = [&](const Impl::AsciiMetricsTable& tbl) {
        std::memcpy(out.advance, tbl.advance, sizeof(out.advance));
        out.space_w = tbl.advance[' '];
        out.has_kern = tbl.has_kern;
        out.fast_kern = (tbl.has_kern && tbl.fk && tbl.fk->has_ascii_kern && tbl.fk->ascii_kern_fu != nullptr);
        out.kern_scale = out.fast_kern ? tbl.tf_scale : 0.0f;
        out.ascii_kern_fu = out.fast_kern ? tbl.fk->ascii_kern_fu : nullptr;
    };

#ifndef BRWSR_KRNL
    const int px = std::clamp(static_cast<int>(std::round(size_px)), 6, 128);
    {
        std::shared_lock<std::shared_mutex> slk(_impl->mu);
        const uint64_t sig = _impl->compute_stack_sig_locked(fam, families);
        const Impl::FaceSizeKey key{sig, Impl::make_face_px(fam, px, weight, italic, sig)};
        auto it = _impl->ascii_tables.find(key);
        if (it != _impl->ascii_tables.end() && it->second.all_ascii_ready) {
            copy_out(it->second);
            return;
        }
    }
    std::unique_lock<std::shared_mutex> ulk(_impl->mu);
#endif
    auto& tbl = _impl->get_ascii_table_locked(fam, size_px, weight, italic, families);
    if (!tbl.all_ascii_ready) {
        for (uint32_t ch = 0; ch < 128u; ++ch) {
            if (tbl.advance[ch] < 0.0f) {
                (void)_impl->ascii_advance_locked(tbl, static_cast<uint8_t>(ch), fam, size_px, weight, italic, families);
            }
        }
        tbl.all_ascii_ready = true;
    }
    copy_out(tbl);
}

void FontEngine::prewarm_glyphs(const std::vector<PrewarmGlyphReq>& reqs) {
    if (reqs.empty()) return;

    struct MissingItem {
        Impl::GlyphCacheKey key;
        uint32_t   cp;
        FontFamily fam;
        float      size_px;
        int        px;
        int        weight;
        bool       bold;
        bool       italic;
        const FontFamilyList* families;
    };
    std::vector<MissingItem> missing;
    missing.reserve(reqs.size());

#ifndef BRWSR_KRNL
    {
        std::shared_lock<std::shared_mutex> slk(_impl->mu);
        for (const auto& r : reqs) {
            const bool bold = r.weight >= 600;
            const int px = std::clamp(static_cast<int>(std::round(r.size_px)), 6, 128);
            const uint64_t sig = _impl->compute_stack_sig_locked(r.family, r.families.get());
            const Impl::GlyphCacheKey key{sig, r.codepoint, Impl::make_face_px(r.family, px, r.weight, r.italic, sig)};
            if (_impl->cache.find(key) == _impl->cache.end()) {
                missing.push_back({key, r.codepoint, r.family, r.size_px, px, r.weight, bold, r.italic, r.families.get()});
            }
        }
    }
#else
    for (const auto& r : reqs) {
        const bool bold = r.weight >= 600;
        const int px = std::clamp(static_cast<int>(std::round(r.size_px)), 6, 128);
        const uint64_t sig = _impl->compute_stack_sig_locked(r.family, r.families.get());
        const Impl::GlyphCacheKey key{sig, r.codepoint, Impl::make_face_px(r.family, px, r.weight, r.italic, sig)};
        if (_impl->cache.find(key) == _impl->cache.end()) {
            missing.push_back({key, r.codepoint, r.family, r.size_px, px, r.weight, bold, r.italic, r.families.get()});
        }
    }
#endif
    if (missing.empty()) return;

#if !defined(BRWSR_HAS_FREETYPE) && !defined(BRWSR_KRNL)
    if (missing.size() >= 8u) {
        // Ensure all required system faces are lazily loaded before parallel read-only rasterization
        {
            std::unique_lock<std::shared_mutex> ulk(_impl->mu);
            for (const auto& m : missing) {
                (void)_impl->pick_ttf(m.fam, m.families, m.weight, m.italic, m.cp);
            }
        }
        std::vector<std::shared_ptr<const GlyphBitmap>> built(missing.size());
        {
            // Hold shared_lock while workers invoke const usr::TtfFont::rasterize() so no writer
            // can concurrently mutate web_families.
            std::shared_lock<std::shared_mutex> slk(_impl->mu);
            global_thread_pool().parallel_for(missing.size(), [&](size_t i) {
                const auto& m = missing[i];
                auto g = std::make_shared<GlyphBitmap>();
                bool ok = false;
                if (const usr::TtfFont* tf = _impl->pick_ttf_loaded_only(m.fam, m.families, m.weight, m.italic, m.cp)) {
                    usr::TtfGlyph tg;
                    if (tf->rasterize(m.cp, static_cast<float>(m.px), tg)) {
                        g->width = tg.width;
                        g->height = tg.height;
                        g->bearing_x = tg.bearing_x;
                        g->bearing_y = tg.bearing_y;
                        g->advance = tg.advance;
                        g->alpha = std::move(tg.alpha);
                        ok = true;
                    }
                }
                if (!ok) *g = rasterize_fallback(m.cp, m.size_px, m.bold);
                built[i] = std::move(g);
            });
        }
        {
            std::unique_lock<std::shared_mutex> ulk(_impl->mu);
            const uint64_t tick = _impl->lru_clock.fetch_add(1u, std::memory_order_relaxed) + 1u;
            for (size_t i = 0; i < missing.size(); ++i) {
                auto& entry = _impl->cache[missing[i].key];
                if (!entry.bmp) {
                    entry.bmp = std::move(built[i]);
                    entry.last_used_tick.store(tick, std::memory_order_relaxed);
                }
            }
            _impl->evict_lru_if_needed();
        }
        return;
    }
#endif

#ifndef BRWSR_KRNL
    std::unique_lock<std::shared_mutex> ulk(_impl->mu);
#endif
    for (const auto& m : missing) {
        (void)_impl->get_glyph_locked(m.cp, m.fam, m.size_px, m.weight, m.italic, m.families);
    }
}

std::shared_ptr<void> FontEngine::prepare_font_memory(const std::string& family, bool bold, bool italic,
                                                      const uint8_t* data, size_t len) const {
    return prepare_font_memory(family, bold ? 700 : 400, italic, data, len);
}

std::shared_ptr<void> FontEngine::prepare_font_memory(const std::string& family, int weight, bool italic,
                                                      const uint8_t* data, size_t len) const {
    if (!data || len < 16) return nullptr;
    std::string family_key = normalize_font_family_name(family);
    if (family_key.empty()) return nullptr;

    std::vector<uint8_t> sfnt;
    if (std::memcmp(data, "wOF2", 4) == 0) {
        if (!woff2_decode(data, len, sfnt)) return nullptr;
    } else if (std::memcmp(data, "wOFF", 4) == 0) {
        if (!unpack_woff1(data, len, sfnt)) return nullptr;
    } else {
        sfnt.assign(data, data + len);
    }

    KernTable kt;
    parse_sfnt_kern(sfnt.data(), sfnt.size(), kt);

    auto prepared = std::make_shared<PreparedFontData>();
    if (!prepared->ttf.load_memory(std::move(sfnt))) return nullptr;
    prepared->family_key = std::move(family_key);
    prepared->weight = std::clamp(weight, 100, 900);
    prepared->italic = italic;
    // Distinguish text web fonts (contain basic Latin letters) from symbol/icon fonts (PUA-only)
    prepared->has_latin = (prepared->ttf.glyph_index('A') != 0 && prepared->ttf.glyph_index('e') != 0);
    prepared->kern.build(prepared->ttf, std::move(kt));
    return prepared;
}

bool FontEngine::commit_prepared_font(std::shared_ptr<void> prepared) {
    if (!prepared) return false;
    auto pf = std::static_pointer_cast<PreparedFontData>(prepared);
    if (!pf || pf->magic != PreparedFontData::kMagic || !pf->ttf.loaded() || pf->family_key.empty())
        return false;

#ifndef BRWSR_KRNL
    std::unique_lock<std::shared_mutex> lk(_impl->mu);
#endif
    auto face = std::make_shared<Impl::WebFontFace>();
    face->weight = pf->weight;
    face->italic = pf->italic;
    face->has_latin = pf->has_latin;
    face->ttf = std::move(pf->ttf);
    face->kern = std::move(pf->kern);

    auto& ent = _impl->web_families[pf->family_key];
    const bool existed = (ent.id != 0);
    if (!existed) {
        ent.id = _impl->next_family_id++;
    } else {
        ++ent.version;
    }

    // Replace matching (weight, italic) face in-place or append new variant
    bool replaced = false;
    for (auto& existing : ent.faces) {
        if (existing && existing->weight == face->weight && existing->italic == face->italic) {
            existing = face;
            replaced = true;
            break;
        }
    }
    if (!replaced) {
        ent.faces.push_back(face);
    }

    // Track PUA-only icon fonts for last-resort PUA (U+E000+) fallback
    if (!face->has_latin) {
        _impl->pua_icon_faces.push_back(face);
    }

    // Keep the 3 generic fallback families untouched unless an @font-face explicitly targets them!
    int generic_idx = -1;
    if (pf->family_key == "sans-serif") generic_idx = 0;
    else if (pf->family_key == "serif") generic_idx = 1;
    else if (pf->family_key == "monospace") generic_idx = 2;
    if (generic_idx >= 0) {
        _impl->generic_web_family[generic_idx] = &ent;
    }

    // Targeted cache invalidation:
    // - If an @font-face explicitly targeted a generic family, invalidate that generic family's cached entries.
    // - If a PUA-only icon font was added, invalidate cached PUA glyphs (cp >= 0xE000).
    // - If an existing named family was updated (version bumped), evict stale non-zero-sig entries.
    // Note: Newly added named families automatically get a brand-new stack_sig without invalidating generic fonts!
    if (generic_idx >= 0) {
        auto matches_generic = [&](uint32_t face_px) -> bool {
            return static_cast<int>((face_px >> 20) & 0x3u) == generic_idx;
        };
        for (auto it = _impl->cache.begin(); it != _impl->cache.end(); ) {
            if (matches_generic(it->first.face_px)) it = _impl->cache.erase(it);
            else ++it;
        }
        for (auto it = _impl->ascii_tables.begin(); it != _impl->ascii_tables.end(); ) {
            if (matches_generic(it->first.face_px)) it = _impl->ascii_tables.erase(it);
            else ++it;
        }
        for (auto it = _impl->metrics_cache.begin(); it != _impl->metrics_cache.end(); ) {
            if (matches_generic(it->first.face_px)) it = _impl->metrics_cache.erase(it);
            else ++it;
        }
    } else if (existed) {
        for (auto it = _impl->cache.begin(); it != _impl->cache.end(); ) {
            if (it->first.stack_sig != 0) it = _impl->cache.erase(it);
            else ++it;
        }
        for (auto it = _impl->ascii_tables.begin(); it != _impl->ascii_tables.end(); ) {
            if (it->first.stack_sig != 0) it = _impl->ascii_tables.erase(it);
            else ++it;
        }
        for (auto it = _impl->metrics_cache.begin(); it != _impl->metrics_cache.end(); ) {
            if (it->first.stack_sig != 0) it = _impl->metrics_cache.erase(it);
            else ++it;
        }
    }
    if (!face->has_latin) {
        for (auto it = _impl->cache.begin(); it != _impl->cache.end(); ) {
            if (it->first.cp >= 0xE000u) it = _impl->cache.erase(it);
            else ++it;
        }
    }

    _impl->web_font_gen.fetch_add(1u, std::memory_order_relaxed);
    _impl->web_font_count.fetch_add(1u, std::memory_order_relaxed);
    return true;
}

bool FontEngine::load_font_memory(std::string_view family_name, const uint8_t* data, size_t len,
                                  int weight, bool italic) {
    auto prepared = prepare_font_memory(std::string(family_name), weight, italic, data, len);
    return commit_prepared_font(std::move(prepared));
}

bool FontEngine::register_web_font(std::string_view family_name, int weight, bool italic,
                                   const uint8_t* data, size_t len) {
    return load_font_memory(family_name, data, len, weight, italic);
}

bool FontEngine::has_web_font(std::string_view family_name) const {
    std::string key = normalize_font_family_name(family_name);
    if (key.empty()) return false;
#ifndef BRWSR_KRNL
    std::shared_lock<std::shared_mutex> slk(_impl->mu);
#endif
    auto it = _impl->web_families.find(key);
    return it != _impl->web_families.end() && !it->second.faces.empty();
}

uint64_t FontEngine::font_cache_key(FontFamily fam, int weight, bool italic,
                                    const FontFamilyList* families) const {
#ifndef BRWSR_KRNL
    std::shared_lock<std::shared_mutex> slk(_impl->mu);
#endif
    const uint64_t sig = _impl->compute_stack_sig_locked(fam, families);
    const uint32_t w = (sig == 0)
        ? static_cast<uint32_t>(weight >= 600 ? 700 : 400)
        : static_cast<uint32_t>(std::clamp(weight, 100, 900));
    uint64_t k = sig ^ (static_cast<uint64_t>(static_cast<uint8_t>(fam)) << 56) ^
                 (static_cast<uint64_t>(w) << 40) ^
                 (static_cast<uint64_t>(italic ? 1u : 0u) << 39);
    return k;
}

uint64_t FontEngine::web_font_generation() const {
    return _impl->web_font_gen.load(std::memory_order_relaxed);
}

size_t FontEngine::loaded_web_font_count() const {
    return _impl->web_font_count.load(std::memory_order_relaxed);
}

size_t FontEngine::glyph_cache_size() const {
#ifndef BRWSR_KRNL
    std::shared_lock<std::shared_mutex> lk(_impl->mu);
#endif
    return _impl->cache.size();
}

} // namespace brwsr
