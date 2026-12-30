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

uint64_t glyph_key(uint32_t cp, FontFamily fam, int px_int, bool bold, bool italic) {
    return (static_cast<uint64_t>(cp) << 24) |
           (static_cast<uint64_t>(static_cast<uint8_t>(fam)) << 18) |
           (static_cast<uint64_t>(bold ? 1 : 0) << 17) |
           (static_cast<uint64_t>(italic ? 1 : 0) << 16) |
           static_cast<uint64_t>(px_int & 0xFFFF);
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
    std::vector<int16_t> ascii_kern_fu; // 96 * 96 when has_ascii_kern == true (18 KiB)

    void clear() {
        table.pairs.clear();
        std::memset(ascii_gid, 0, sizeof(ascii_gid));
        has_ascii_kern = false;
        ascii_kern_fu.clear();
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
        for (const auto& p : table.pairs) {
            if (p.value == 0) continue;
            uint32_t lg = p.key >> 16;
            uint32_t rg = p.key & 0xFFFFu;
            auto itl = gid_to_ascii.find(lg);
            if (itl == gid_to_ascii.end()) continue;
            auto itr = gid_to_ascii.find(rg);
            if (itr == gid_to_ascii.end()) continue;
            if (!has_ascii_kern) {
                ascii_kern_fu.assign(96u * 96u, 0);
                has_ascii_kern = true;
            }
            ascii_kern_fu[static_cast<size_t>(itl->second) * 96u + static_cast<size_t>(itr->second)] = p.value;
        }
    }

    int16_t lookup_ascii_fu(uint32_t left_cp, uint32_t right_cp) const {
        if (!has_ascii_kern || left_cp < 32u || left_cp >= 128u || right_cp < 32u || right_cp >= 128u)
            return 0;
        return ascii_kern_fu[static_cast<size_t>(left_cp - 32u) * 96u + static_cast<size_t>(right_cp - 32u)];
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

struct FontEngine::Impl {
#ifndef BRWSR_KRNL
    mutable std::shared_mutex mu;
#else
    std::array<std::shared_ptr<const GlyphBitmap>, 8> krnl_pins{};
    size_t krnl_pin_cursor = 0;
#endif
#ifdef BRWSR_HAS_FREETYPE
    FT_Library ft = nullptr;
    FT_Face faces[3][4]{}; // [Sans, Serif, Mono][0=reg, 1=bold, 2=italic, 3=bold-italic]
#endif
    usr::TtfFont ttf[3][4];
    FaceKernFast sys_kern[3][4];
    usr::TtfFont web_ttf[3][4];
    FaceKernFast web_kern[3][4];
    std::vector<usr::TtfFont> icon_fonts;
    std::atomic<size_t> web_font_count{0};

    // Lock-free-hit LRU-bounded glyph bitmap cache (immutable shared_ptr values + atomic recency ticks)
    struct CacheEntry {
        std::shared_ptr<const GlyphBitmap> bmp;
        mutable std::atomic<uint64_t>      last_used_tick{0};
    };
    mutable std::atomic<uint64_t> lru_clock{1};
    std::unordered_map<uint64_t, CacheEntry> cache;

    // Read-mostly FontMetrics cache keyed by face_size_key(family, px, bold, italic)
    std::unordered_map<uint32_t, FontMetrics> metrics_cache;

    // Per-(family, px, bold, italic) fast ASCII advance + kerning table
    struct AsciiMetricsTable {
        float advance[128];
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
    std::unordered_map<uint32_t, AsciiMetricsTable> ascii_tables;

    static uint32_t face_size_key(FontFamily fam, int px, bool bold, bool italic) {
        return (static_cast<uint32_t>(static_cast<uint8_t>(fam)) << 18) |
               (static_cast<uint32_t>(bold ? 1u : 0u) << 17) |
               (static_cast<uint32_t>(italic ? 1u : 0u) << 16) |
               static_cast<uint32_t>(px & 0xFFFF);
    }

    static bool load_ttf_file_with_kern(const char* path, usr::TtfFont& dst_ttf, FaceKernFast& dst_kern) {
        FILE* fp = std::fopen(path, "rb");
        if (!fp) return false;
        std::fseek(fp, 0, SEEK_END);
        long sz = std::ftell(fp);
        std::fseek(fp, 0, SEEK_SET);
        if (sz <= 12 || sz > (32L << 20)) {
            std::fclose(fp);
            return false;
        }
        std::vector<uint8_t> buf(static_cast<size_t>(sz));
        size_t got = std::fread(buf.data(), 1, buf.size(), fp);
        std::fclose(fp);
        if (got != buf.size()) return false;
        KernTable kt;
        parse_sfnt_kern(buf.data(), buf.size(), kt);
        if (!dst_ttf.load_memory(std::move(buf))) return false;
        dst_kern.build(dst_ttf, std::move(kt));
        return true;
    }

    Impl() {
        static const char* kSansR[] = {"/usr/share/fonts/DejaVuSans.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", "/boot/fonts/DejaVuSans.ttf", nullptr};
        static const char* kSansB[] = {"/usr/share/fonts/DejaVuSans-Bold.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf", "/boot/fonts/DejaVuSans-Bold.ttf", nullptr};
        static const char* kSansI[] = {"/usr/share/fonts/DejaVuSans-Oblique.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans-Oblique.ttf", nullptr};
        static const char* kSansBI[] = {"/usr/share/fonts/DejaVuSans-BoldOblique.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans-BoldOblique.ttf", nullptr};
        static const char* kSerR[] = {"/usr/share/fonts/DejaVuSerif.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSerif.ttf", nullptr};
        static const char* kSerB[] = {"/usr/share/fonts/DejaVuSerif-Bold.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSerif-Bold.ttf", nullptr};
        static const char* kSerI[] = {"/usr/share/fonts/DejaVuSerif-Italic.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSerif-Italic.ttf", nullptr};
        static const char* kSerBI[] = {"/usr/share/fonts/DejaVuSerif-BoldItalic.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSerif-BoldItalic.ttf", nullptr};
        static const char* kMonR[] = {"/usr/share/fonts/DejaVuSansMono.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf", nullptr};
        static const char* kMonB[] = {"/usr/share/fonts/DejaVuSansMono-Bold.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSansMono-Bold.ttf", nullptr};
        static const char* kMonI[] = {"/usr/share/fonts/DejaVuSansMono-Oblique.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSansMono-Oblique.ttf", nullptr};
        static const char* kMonBI[] = {"/usr/share/fonts/DejaVuSansMono-BoldOblique.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSansMono-BoldOblique.ttf", nullptr};

        auto load_ttf = [&](FontFamily fam, int style, const char* const* paths) {
            for (int i = 0; paths[i]; ++i) {
                if (load_ttf_file_with_kern(paths[i],
                                            ttf[static_cast<int>(fam)][style],
                                            sys_kern[static_cast<int>(fam)][style]))
                    return;
            }
        };
        load_ttf(FontFamily::Sans, 0, kSansR);
        load_ttf(FontFamily::Sans, 1, kSansB);
        load_ttf(FontFamily::Sans, 2, kSansI);
        load_ttf(FontFamily::Sans, 3, kSansBI);
        load_ttf(FontFamily::Serif, 0, kSerR);
        load_ttf(FontFamily::Serif, 1, kSerB);
        load_ttf(FontFamily::Serif, 2, kSerI);
        load_ttf(FontFamily::Serif, 3, kSerBI);
        load_ttf(FontFamily::Mono, 0, kMonR);
        load_ttf(FontFamily::Mono, 1, kMonB);
        load_ttf(FontFamily::Mono, 2, kMonI);
        load_ttf(FontFamily::Mono, 3, kMonBI);

#ifdef BRWSR_HAS_FREETYPE
        if (FT_Init_FreeType(&ft) == 0) {
            auto load_ft = [&](FontFamily fam, int style, const char* const* paths) {
                for (int i = 0; paths[i]; ++i) {
                    if (FT_New_Face(ft, paths[i], 0, &faces[static_cast<int>(fam)][style]) == 0)
                        return;
                }
            };
            load_ft(FontFamily::Sans, 0, kSansR);
            load_ft(FontFamily::Sans, 1, kSansB);
            load_ft(FontFamily::Sans, 2, kSansI);
            load_ft(FontFamily::Sans, 3, kSansBI);
            load_ft(FontFamily::Serif, 0, kSerR);
            load_ft(FontFamily::Serif, 1, kSerB);
            load_ft(FontFamily::Serif, 2, kSerI);
            load_ft(FontFamily::Serif, 3, kSerBI);
            load_ft(FontFamily::Mono, 0, kMonR);
            load_ft(FontFamily::Mono, 1, kMonB);
            load_ft(FontFamily::Mono, 2, kMonI);
            load_ft(FontFamily::Mono, 3, kMonBI);
        }
#endif
    }

    ~Impl() {
#ifdef BRWSR_HAS_FREETYPE
        for (int f = 0; f < 3; ++f)
            for (int s = 0; s < 4; ++s)
                if (faces[f][s]) FT_Done_Face(faces[f][s]);
        if (ft) FT_Done_FreeType(ft);
#endif
    }

    const usr::TtfFont* pick_ttf(FontFamily fam, bool bold, bool italic, uint32_t cp = 0,
                                 const FaceKernFast** out_kern = nullptr) const {
        if (out_kern) *out_kern = nullptr;
        int f = static_cast<int>(fam);
        int s = (bold ? 1 : 0) | (italic ? 2 : 0);
        auto has_cp = [](const usr::TtfFont& tf, const FaceKernFast& fk, uint32_t codepoint) -> bool {
            if (codepoint == 0u) return true;
            if (codepoint < 128u) return fk.ascii_gid[codepoint] != 0u;
            return tf.glyph_index(codepoint) != 0u;
        };
        // CSS Fonts L3 §5.2: prefer matching loaded @font-face text font when it has the glyph
        if (web_ttf[f][s].loaded() && has_cp(web_ttf[f][s], web_kern[f][s], cp)) {
            if (out_kern) *out_kern = &web_kern[f][s];
            return &web_ttf[f][s];
        }
        if (web_ttf[f][0].loaded() && has_cp(web_ttf[f][0], web_kern[f][0], cp)) {
            if (out_kern) *out_kern = &web_kern[f][0];
            return &web_ttf[f][0];
        }
        // Private Use Area icon codepoints (e.g. FontAwesome / icon fonts)
        if (cp >= 0xE000u) {
            for (const auto& ic : icon_fonts) {
                if (ic.loaded() && ic.glyph_index(cp) != 0) return &ic;
            }
        }
        // System fallback font (never overwritten by @font-face icon fonts)
        if (ttf[f][s].loaded()) {
            if (out_kern) *out_kern = &sys_kern[f][s];
            return &ttf[f][s];
        }
        if (ttf[f][0].loaded()) {
            if (out_kern) *out_kern = &sys_kern[f][0];
            return &ttf[f][0];
        }
        if (ttf[0][0].loaded()) {
            if (out_kern) *out_kern = &sys_kern[0][0];
            return &ttf[0][0];
        }
        return nullptr;
    }

#ifdef BRWSR_HAS_FREETYPE
    FT_Face pick_face(FontFamily fam, bool bold, bool italic) const {
        int f = static_cast<int>(fam);
        int s = (bold ? 1 : 0) | (italic ? 2 : 0);
        if (faces[f][s]) return faces[f][s];
        if (faces[f][0]) return faces[f][0];
        return faces[0][0];
    }
#endif

    void evict_lru_if_needed() {
        const size_t max_entries = std::max<size_t>(256u, active_memory_profile().glyph_cache_max);
        if (cache.size() <= max_entries) return;
        // Evict a ~12.5% batch of lowest-tick entries so eviction stays amortized O(1).
        const size_t headroom = std::min<size_t>(max_entries / 8u, max_entries - 1u);
        const size_t target_size = max_entries - headroom;
        const size_t evict_count = (cache.size() > target_size) ? (cache.size() - target_size) : 1u;
        std::vector<std::pair<uint64_t, uint64_t>> entries;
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
                                                        float size_px, int weight, bool italic) {
        const bool bold = weight >= 600;
        const int px = std::clamp(static_cast<int>(std::round(size_px)), 6, 128);
        const uint64_t key = glyph_key(cp, fam, px, bold, italic);
        auto it = cache.find(key);
        if (it != cache.end()) {
            touch_entry(it->second);
            return it->second.bmp;
        }

        auto g = std::make_shared<GlyphBitmap>();
        bool rasterized = false;
#ifdef BRWSR_HAS_FREETYPE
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
#endif
        if (!rasterized) {
            if (const usr::TtfFont* tf = pick_ttf(fam, bold, italic, cp)) {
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

    AsciiMetricsTable& get_ascii_table_locked(FontFamily fam, float size_px, int weight, bool italic) {
        const bool bold = weight >= 600;
        const int px = std::clamp(static_cast<int>(std::round(size_px)), 6, 128);
        const uint32_t key = face_size_key(fam, px, bold, italic);
        auto it = ascii_tables.find(key);
        if (it != ascii_tables.end()) return it->second;

        if (ascii_tables.size() >= 64u) ascii_tables.clear();
        auto& tbl = ascii_tables[key];
        const FaceKernFast* fk = nullptr;
        const usr::TtfFont* tf = pick_ttf(fam, bold, italic, 0, &fk);
        tbl.tf = tf;
        tbl.fk = fk;
        if (tf) {
            tbl.tf_scale = tf->scale_for_pixel_height(static_cast<float>(px));
            if (fk && fk->has_ascii_kern) {
                tbl.has_kern = true;
            }
        }
#ifdef BRWSR_HAS_FREETYPE
        tbl.ft_face = pick_face(fam, bold, italic);
        if (!tbl.has_kern && tbl.ft_face && FT_HAS_KERNING(tbl.ft_face)) {
            tbl.has_kern = true;
            tbl.use_ft_kern = true;
        }
#endif
        return tbl;
    }

    float ascii_advance_locked(AsciiMetricsTable& tbl, uint8_t ch, FontFamily fam,
                               float size_px, int weight, bool italic) {
        float adv = tbl.advance[ch];
        if (adv >= 0.0f) return adv;
#ifdef BRWSR_HAS_FREETYPE
        if (tbl.ft_face) {
            const int px = std::clamp(static_cast<int>(std::round(size_px)), 6, 128);
            FT_Set_Pixel_Sizes(tbl.ft_face, 0, static_cast<FT_UInt>(px));
            if (FT_Load_Char(tbl.ft_face, ch, FT_LOAD_DEFAULT) == 0) {
                adv = static_cast<float>(tbl.ft_face->glyph->advance.x) / 64.0f;
                tbl.advance[ch] = adv;
                return adv;
            }
        }
#endif
        adv = get_glyph_locked(ch, fam, size_px, weight, italic)->advance;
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
                         float size_px, int weight, bool italic) {
        if (left_cp == 0 || right_cp == 0) return 0.0f;
        const bool bold = weight >= 600;
        const int px_i = std::clamp(static_cast<int>(std::round(size_px)), 6, 128);
        if (left_cp < 128u && right_cp < 128u) {
            auto& tbl = get_ascii_table_locked(fam, size_px, weight, italic);
            return ascii_kerning_locked(tbl, static_cast<uint8_t>(left_cp), static_cast<uint8_t>(right_cp), px_i);
        }
        const float px = static_cast<float>(px_i);
        const FaceKernFast* fk = nullptr;
        if (const usr::TtfFont* tf = pick_ttf(fam, bold, italic, left_cp, &fk)) {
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
#ifdef BRWSR_HAS_FREETYPE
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
        }
#endif
        return 0.0f;
    }

    std::vector<ShapedGlyph> layout_text_locked(std::string_view utf8_text, FontFamily fam,
                                                float size_px, int weight, bool italic,
                                                TextDirection base_dir) {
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
                auto& tbl = get_ascii_table_locked(fam, size_px, weight, italic);
                std::vector<ShapedGlyph> out;
                out.reserve(n);
                float pen_x = 0.0f;
                uint8_t prev = 0;
                for (size_t i = 0; i < n; ++i) {
                    const uint8_t ch = static_cast<uint8_t>(utf8_text[i]);
                    if (i > 0 && tbl.has_kern) pen_x += ascii_kerning_locked(tbl, prev, ch, px_i);
                    const float adv = ascii_advance_locked(tbl, ch, fam, size_px, weight, italic);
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
            if (i > 0) pen_x += kerning_locked(prev_cp, cp, fam, size_px, weight, italic);
            const float adv = get_glyph_locked(cp, fam, size_px, weight, italic)->advance;
            out.push_back({cp, pen_x, adv, (visual[i].level & 1u) != 0});
            pen_x += adv;
            prev_cp = cp;
        }
        return out;
    }
};

FontEngine::FontEngine() : _impl(std::make_unique<Impl>()) {}
FontEngine::~FontEngine() = default;

FontMetrics FontEngine::metrics(FontFamily fam, float size_px, int weight, bool italic) {
    const bool bold = weight >= 600;
    const int px = std::clamp(static_cast<int>(std::round(size_px)), 6, 128);
    const uint32_t key = Impl::face_size_key(fam, px, bold, italic);

#ifndef BRWSR_KRNL
    {
        std::shared_lock<std::shared_mutex> slk(_impl->mu);
        auto it = _impl->metrics_cache.find(key);
        if (it != _impl->metrics_cache.end()) return it->second;
    }
    std::unique_lock<std::shared_mutex> ulk(_impl->mu);
#endif
    auto it = _impl->metrics_cache.find(key);
    if (it != _impl->metrics_cache.end()) return it->second;

    FontMetrics m;
    const float fpx = static_cast<float>(px);
    m.ascent = fpx * 0.8f;
    m.descent = fpx * 0.2f;
    m.line_height = fpx * 1.3f;
    bool got = false;
#ifdef BRWSR_HAS_FREETYPE
    if (FT_Face face = _impl->pick_face(fam, bold, italic)) {
        FT_Set_Pixel_Sizes(face, 0, static_cast<FT_UInt>(px));
        m.ascent = static_cast<float>(face->size->metrics.ascender) / 64.0f;
        m.descent = -static_cast<float>(face->size->metrics.descender) / 64.0f;
        m.line_height = static_cast<float>(face->size->metrics.height) / 64.0f;
        got = true;
    }
#endif
    if (!got) {
        if (const usr::TtfFont* tf = _impl->pick_ttf(fam, bold, italic)) {
            float sc = tf->scale_for_pixel_height(fpx);
            float gap = 0.0f;
            tf->vmetrics(sc, m.ascent, m.descent, gap);
            m.line_height = m.ascent + m.descent + gap;
        }
    }
    if (_impl->metrics_cache.size() >= 256u) _impl->metrics_cache.clear();
    _impl->metrics_cache.emplace(key, m);
    return m;
}

std::shared_ptr<const GlyphBitmap> FontEngine::glyph_shared(uint32_t cp, FontFamily fam,
                                                            float size_px, int weight, bool italic) {
#ifndef BRWSR_KRNL
    const bool bold = weight >= 600;
    const int px = std::clamp(static_cast<int>(std::round(size_px)), 6, 128);
    const uint64_t key = glyph_key(cp, fam, px, bold, italic);
    {
        std::shared_lock<std::shared_mutex> slk(_impl->mu);
        auto it = _impl->cache.find(key);
        if (it != _impl->cache.end()) {
            _impl->touch_entry(it->second);
            return it->second.bmp;
        }
    }
    std::unique_lock<std::shared_mutex> ulk(_impl->mu);
#endif
    return _impl->get_glyph_locked(cp, fam, size_px, weight, italic);
}

const GlyphBitmap& FontEngine::glyph(uint32_t cp, FontFamily fam, float size_px, int weight, bool italic) {
    std::shared_ptr<const GlyphBitmap> sp = glyph_shared(cp, fam, size_px, weight, italic);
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
                          float size_px, int weight, bool italic) {
    if (left_cp == 0 || right_cp == 0) return 0.0f;
#ifndef BRWSR_KRNL
    if (left_cp < 128u && right_cp < 128u) {
        const bool bold = weight >= 600;
        const int px_i = std::clamp(static_cast<int>(std::round(size_px)), 6, 128);
        const uint32_t tbl_key = Impl::face_size_key(fam, px_i, bold, italic);
        std::shared_lock<std::shared_mutex> slk(_impl->mu);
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
    return _impl->kerning_locked(left_cp, right_cp, fam, size_px, weight, italic);
}

std::vector<ShapedGlyph> FontEngine::layout_text(std::string_view utf8_text, FontFamily fam,
                                                 float size_px, int weight, bool italic,
                                                 TextDirection base_dir) {
    const size_t n = utf8_text.size();
    if (n == 0) return {};
#ifndef BRWSR_KRNL
    if (base_dir != TextDirection::Rtl) {
        const bool bold = weight >= 600;
        const int px_i = std::clamp(static_cast<int>(std::round(size_px)), 6, 128);
        const uint32_t tbl_key = Impl::face_size_key(fam, px_i, bold, italic);
        std::shared_lock<std::shared_mutex> slk(_impl->mu);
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
    return _impl->layout_text_locked(utf8_text, fam, size_px, weight, italic, base_dir);
}

float FontEngine::measure_text(std::string_view utf8_text, FontFamily fam, float size_px, int weight, bool italic) {
    const size_t n = utf8_text.size();
    if (n == 0) return 0.0f;
    const bool bold = weight >= 600;
    const int px_i = std::clamp(static_cast<int>(std::round(size_px)), 6, 128);
#ifndef BRWSR_KRNL
    const uint32_t tbl_key = Impl::face_size_key(fam, px_i, bold, italic);
    {
        std::shared_lock<std::shared_mutex> slk(_impl->mu);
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
#else
    (void)bold;
#endif
    auto& tbl = _impl->get_ascii_table_locked(fam, size_px, weight, italic);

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
        w += _impl->ascii_advance_locked(tbl, b, fam, size_px, weight, italic);
        prev_cp = b;
    }
    if (i == n) return w;

    // Non-ASCII encountered at offset i: check remaining bytes for RTL
    bool has_rtl = false;
    utf8::decode(utf8_text.data() + i, n - i, [&](uint32_t cp) {
        if (cp != utf8::kInvalid && is_rtl_codepoint(cp)) has_rtl = true;
    });
    if (has_rtl) {
        auto laid = _impl->layout_text_locked(utf8_text, fam, size_px, weight, italic, TextDirection::Auto);
        return laid.empty() ? 0.0f : (laid.back().x + laid.back().advance);
    }

    bool first = (i == 0);
    utf8::decode(utf8_text.data() + i, n - i, [&](uint32_t cp) {
        if (cp == utf8::kInvalid) cp = utf8::kReplacement;
        if (!first) w += _impl->kerning_locked(prev_cp, cp, fam, size_px, weight, italic);
        if (cp < 128u) {
            w += _impl->ascii_advance_locked(tbl, static_cast<uint8_t>(cp), fam, size_px, weight, italic);
        } else {
            w += _impl->get_glyph_locked(cp, fam, size_px, weight, italic)->advance;
        }
        prev_cp = cp;
        first = false;
    });
    return w;
}

namespace {

// Unpacks WOFF 1.0 ("wOFF", RFC/W3C WOFF File Format 1.0) into a standard SFNT/TTF byte buffer.
bool unpack_woff1(const uint8_t* data, size_t len, std::vector<uint8_t>& out_sfnt) {
    if (!data || len < 44 || std::memcmp(data, "wOFF", 4) != 0) return false;
    uint32_t flavor = abi::rd_be32(data + 4);
    uint16_t num_tables = abi::rd_be16(data + 12);
    if (num_tables == 0 || num_tables > 256) return false;
    if (44u + static_cast<size_t>(num_tables) * 20u > len) return false;

    uint16_t search_range = 1, entry_selector = 0;
    while (static_cast<uint32_t>(search_range) * 2u <= num_tables) {
        search_range = static_cast<uint16_t>(search_range * 2u);
        ++entry_selector;
    }
    search_range = static_cast<uint16_t>(search_range * 16u);
    uint16_t range_shift = static_cast<uint16_t>(num_tables * 16u - search_range);

    size_t hdr_sz = 12u + static_cast<size_t>(num_tables) * 16u;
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
        if (orig_len > (32u << 20)) return false; // Guard against malformed 4 GiB table length bomb

        std::vector<uint8_t> table_bytes;
        if (comp_len < orig_len) {
            table_bytes.resize(orig_len);
            size_t actual = 0;
            if (!usr::inflate_zlib(data + off, comp_len, table_bytes.data(), table_bytes.size(), &actual) ||
                actual != orig_len)
                return false;
        } else if (comp_len == orig_len) {
            table_bytes.assign(data + off, data + off + orig_len);
        } else {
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

bool FontEngine::load_font_memory(std::string_view family_name, const uint8_t* data, size_t len,
                                  int weight, bool italic) {
    if (!data || len < 16) return false;
    std::vector<uint8_t> sfnt;
    if (std::memcmp(data, "wOF2", 4) == 0) {
        if (!woff2_decode(data, len, sfnt)) return false;
    } else if (std::memcmp(data, "wOFF", 4) == 0) {
        if (!unpack_woff1(data, len, sfnt)) return false;
    } else {
        sfnt.assign(data, data + len);
    }

    int fam = 0; // Sans default
    std::string low;
    low.reserve(family_name.size());
    for (char c : family_name) low.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c);
    if (low.find("mono") != std::string::npos || low.find("code") != std::string::npos) fam = 2;
    else if (low.find("serif") != std::string::npos && low.find("sans") == std::string::npos) fam = 1;
    int style = (weight >= 600 ? 1 : 0) | (italic ? 2 : 0);

    KernTable kt;
    parse_sfnt_kern(sfnt.data(), sfnt.size(), kt);

    usr::TtfFont candidate;
    if (!candidate.load_memory(std::move(sfnt))) return false;
    // Distinguish text web fonts (contain basic Latin letters) from symbol/icon fonts (PUA-only)
    // so an @font-face icon font never eclipses regular text rendering.
    bool has_latin = (candidate.glyph_index('A') != 0 && candidate.glyph_index('e') != 0);
#ifndef BRWSR_KRNL
    std::unique_lock<std::shared_mutex> lk(_impl->mu);
#endif
    if (has_latin) {
        _impl->web_ttf[fam][style] = std::move(candidate);
        _impl->web_kern[fam][style].build(_impl->web_ttf[fam][style], std::move(kt));
    } else if (_impl->icon_fonts.size() < 16) {
        _impl->icon_fonts.push_back(std::move(candidate));
    }
    _impl->web_font_count.fetch_add(1u, std::memory_order_relaxed);
    _impl->cache.clear();
    _impl->ascii_tables.clear();
    _impl->metrics_cache.clear();
    return true;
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
