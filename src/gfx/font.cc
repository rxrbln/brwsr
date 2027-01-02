// Font engine with FreeType2 host backend and built-in dependency-free bitmap fallback
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/font.h"
#include "gfx/emoji_ranges.h"
#include "gfx/font_file.h"
#include "gfx/image.h"
#include "gfx/system_fonts.h"
#include "gfx/text_run.h"
#include "gfx/woff2.h"
#include "abi/endian.h"
#include "unicode/bidi.h"
#include "unicode/shaping.h"
#include "unicode/utf8.h"
#include "common/decompress.h"
#include "core/memory_profile.h"
#include "core/str.h"
#include "core/text.h"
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
#include <map>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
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

uint32_t page_of(uint64_t scope) { return static_cast<uint32_t>(scope >> 32); }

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
    bool      gpos = false; // the font file knows the other pairs
    std::shared_ptr<const std::vector<int16_t>> ascii_kern_fu; // 96 * 96 when has_ascii_kern == true (18 KiB)
    std::shared_ptr<const std::vector<int16_t>> ascii_joined;  // the same with kMayJoin, null without ligatures

    void clear() {
        ascii_joined.reset();
        table.pairs.clear();
        std::memset(ascii_gid, 0, sizeof(ascii_gid));
        has_ascii_kern = gpos = false;
        ascii_kern_fu.reset();
    }

    // `raised`: small letters show the capital ones
    void build(const FontFile& tf, KernTable&& kt, const FontFile::Replacements& by = {}, bool raised = false) {
        build_kerning(tf, std::move(kt), by, raised);
        if (!tf.has_ligatures()) return;
        auto joined = ascii_kern_fu ? std::make_shared<std::vector<int16_t>>(*ascii_kern_fu) : std::make_shared<std::vector<int16_t>>(96u * 96u, 0);
        std::vector<uint32_t> second;
        bool any = false;
        for (uint32_t l = 32; l < 128u; ++l) {
            second.clear();
            if (ascii_gid[l]) tf.ligature_starts(ascii_gid[l], second);
            for (uint32_t r = 32; r < 128u && !second.empty(); ++r) {
                if (!ascii_gid[r] || std::find(second.begin(), second.end(), ascii_gid[r]) == second.end()) continue;
                (*joined)[(l - 32u) * 96u + (r - 32u)] = kMayJoin;
                any = true;
            }
        }
        if (any) ascii_joined = std::move(joined);
    }

    void build_kerning(const FontFile& tf, KernTable&& kt, const FontFile::Replacements& by, bool raised) {
        clear();
        table = std::move(kt);
        for (uint32_t c = 0; c < 128u; ++c) {
            ascii_gid[c] = tf.replaced(tf.glyph_index(raised ? utf8::simple_upper(c) : c), by);
        }
        if (tf.has_kerning()) { // GPOS has precedence
            table.pairs.clear();
            gpos = true;
            auto own = std::make_shared<std::vector<int16_t>>(96u * 96u, 0);
            for (uint32_t l = 32; l < 128u; ++l) {
                for (uint32_t r = 32; r < 128u && ascii_gid[l]; ++r) {
                    const int32_t v = ascii_gid[r] ? tf.kerning(ascii_gid[l], ascii_gid[r]) : 0;
                    (*own)[(l - 32u) * 96u + (r - 32u)] = static_cast<int16_t>(std::clamp(v, -32767, 32767));
                    has_ascii_kern |= v != 0;
                }
            }
            if (has_ascii_kern) ascii_kern_fu = std::move(own);
            return;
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
            (*tbl)[static_cast<size_t>(itl->second) * 96u + static_cast<size_t>(itr->second)] = std::max<int16_t>(p.value, -32767);
        }
        if (tbl) {
            ascii_kern_fu = std::move(tbl);
            has_ascii_kern = true;
        }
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

// A character of a run, or several that one picture stands for
struct TextItem {
    uint32_t cp = 0;
    uint32_t at = 0; // its first byte
    bool     right = false;
};

} // namespace

TextFlow text_flow(std::string_view paragraph, size_t from, size_t to, bool right) {
    TextFlow flow;
    flow.direction = right ? TextDirection::Rtl : TextDirection::Ltr;
    if (std::none_of(paragraph.begin() + static_cast<ptrdiff_t>(from), paragraph.begin() + static_cast<ptrdiff_t>(to),
                     [](char c) { return static_cast<uint8_t>(c) >= 0xD8u; })) return flow; // joined letters begin with U+0600
    bool first = true;
    utf8::joined_forms(paragraph.data(), paragraph.size(), from, to, [&](size_t, uint32_t c, utf8::JoinedForm form) {
        if (utf8::joining(c) == utf8::Join::T) return;
        if (first) flow.joins_before = form == utf8::JoinedForm::Final || form == utf8::JoinedForm::Medial;
        flow.joins_after = form == utf8::JoinedForm::Initial || form == utf8::JoinedForm::Medial;
        first = false;
    });
    return flow;
}

// CSS Fonts 4 6.6: the features of a font for font-variant-caps, and which letters become smaller capitals without them
struct CapsPlan {
    enum class Shrink : uint8_t { None, Small, Capital, Both };
    FontFeatures features;
    Shrink shrink = Shrink::None;

    bool shrinks(uint32_t cp) const {
        if (shrink == Shrink::None || cp >= 0x110000u) return false;
        const bool small = utf8::simple_upper(cp) != cp, capital = utf8::simple_lower(cp) != cp;
        return (small && shrink != Shrink::Capital) || (capital && shrink != Shrink::Small);
    }
};
CapsPlan caps_plan(const FontFile& file, const FontFamilyList& families) {
    using Shrink = CapsPlan::Shrink;
    CapsPlan out;
    const auto has = [&](std::initializer_list<std::string_view> tags) {
        for (const std::string_view t : tags) {
            if (file.replacements({{font_tag(t), 1u}}).empty()) return out.features.clear(), false;
            out.features.emplace_back(font_tag(t), 1u);
        }
        return true;
    };
    switch (families.caps) {
    case FontCaps::Normal: return out;
    case FontCaps::Titling: has({"titl"}); return out;
    case FontCaps::Petite: if (has({"pcap"})) return out; [[fallthrough]];
    case FontCaps::Small: if (!has({"smcp"})) out.shrink = Shrink::Small; break;
    case FontCaps::AllPetite: if (has({"pcap", "c2pc"})) return out; [[fallthrough]];
    case FontCaps::AllSmall: if (!has({"smcp", "c2sc"})) out.shrink = Shrink::Both; break;
    case FontCaps::Unicase: if (!has({"unic"}) && !has({"c2sc"})) out.shrink = Shrink::Capital; break;
    }
    if (families.no_synthesis & kSynthSmallCaps) out.shrink = Shrink::None;
    return out;
}
constexpr float kSmallCapital = 0.7f; // of the size of the text

// A font in one style, immutable
struct Face {
    std::shared_ptr<const FontFile>     file;
    std::shared_ptr<const FaceKernFast> kern;
    std::shared_ptr<const FontFile::Replacements> replaces; // by font features
    FontSynthesis synth;
#ifdef BRWSR_HAS_FREETYPE
    FT_Face ft = nullptr; // system fonts are hinted, under the lock of the engine
#endif
    float size = 1.0f, ascent = -1.0f, descent = -1.0f, line_gap = -1.0f; // as in FontFaceDecl

    float em(int px) const { return static_cast<float>(px) / 64.0f * size; }
    void vmetrics(int px, float& up, float& down, float& gap) const {
        const float e = em(px);
        file->vmetrics(e, up, down, gap);
        if (ascent >= 0.0f) up = ascent * e;
        if (descent >= 0.0f) down = descent * e;
        if (line_gap >= 0.0f) gap = line_gap * e;
    }
};
using FaceRef = std::shared_ptr<const Face>;

struct PreparedFont {
    std::shared_ptr<const FontFile>     file;
    std::shared_ptr<const FaceKernFast> kern;
    bool has_latin = false; // else a font of symbols
};

namespace {

std::shared_ptr<const PreparedFont> make_prepared(std::vector<uint8_t> sfnt, uint32_t index = 0) {
    KernTable kt;
    parse_sfnt_kern(sfnt.data(), sfnt.size(), kt);
    auto out = std::make_shared<PreparedFont>();
    out->file = FontFile::load(std::move(sfnt), index);
    if (!out->file) return nullptr;
    auto kern = std::make_shared<FaceKernFast>();
    kern->build(*out->file, std::move(kt));
    out->kern = std::move(kern);
    out->has_latin = out->file->glyph_index('A') != 0 && out->file->glyph_index('e') != 0;
    return out;
}

// Characters that take part in shaping only and are never drawn
bool default_ignorable(uint32_t cp) {
    if (cp < 0x00ADu) return false;
    return cp == 0x00ADu || cp == 0x034Fu || cp == 0x061Cu || (cp >= 0x115Fu && cp <= 0x1160u) || (cp >= 0x17B4u && cp <= 0x17B5u) ||
           (cp >= 0x180Bu && cp <= 0x180Fu) || (cp >= 0x200Bu && cp <= 0x200Fu) || (cp >= 0x202Au && cp <= 0x202Eu) ||
           (cp >= 0x2060u && cp <= 0x206Fu) || cp == 0x3164u || (cp >= 0xFE00u && cp <= 0xFE0Fu) || cp == 0xFEFFu || cp == 0xFFA0u ||
           (cp >= 0xFFF0u && cp <= 0xFFF8u) || (cp >= 0xE0000u && cp <= 0xE0FFFu);
}

// Characters for which another font is never the right one
bool private_use(uint32_t cp) { return (cp >= 0xE000u && cp <= 0xF8FFu) || cp >= 0xF0000u; }

bool emoji_modifier(uint32_t cp) { return cp >= 0x1F3FBu && cp <= 0x1F3FFu; }
bool regional_indicator(uint32_t cp) { return cp >= 0x1F1E6u && cp <= 0x1F1FFu; }

// End of the emoji sequence at `i` (UTS #51), `i` + 1 if there is none
size_t emoji_sequence_end(const std::vector<uint32_t>& t, size_t i) {
    const size_t n = t.size();
    auto at = [&](size_t k) { return k < n ? t[k] : 0u; };
    if (regional_indicator(t[i])) return i + (regional_indicator(at(i + 1)) ? 2 : 1);
    if (t[i] < 128u) {
        const size_t k = i + (at(i + 1) == 0xFE0Fu ? 2 : 1);
        const bool key = (t[i] >= '0' && t[i] <= '9') || t[i] == '#' || t[i] == '*';
        return key && at(k) == 0x20E3u ? k + 1 : i + 1;
    }
    if (!in_ranges(kPictographic, t[i])) return i + 1;
    for (;;) {
        ++i;
        if (at(i) == 0xFE0Eu) return i + 1;
        if (at(i) == 0xFE0Fu || emoji_modifier(at(i))) ++i;
        while (at(i) >= 0xE0020u && at(i) <= 0xE007Fu) ++i;
        if (at(i) != 0x200Du || !in_ranges(kPictographic, at(i + 1))) return i;
        ++i;
    }
}

// CSS Fonts 4 §5.2: how far a face is from the wanted value, smaller is better. `up_to` ends the values above that come first.
std::pair<int, float> range_distance(float lo, float hi, float want, bool up_first, float up_to) {
    if (lo > hi) std::swap(lo, hi);
    if (want >= lo && want <= hi) return {0, 0.0f};
    if (lo > want) return {up_first && lo <= up_to ? 1 : 3, lo - want};
    return {2, want - hi};
}

} // namespace

// Process-wide system fonts, read once (no static destructors for krnl safety)
struct ProcessSysFontCache {
    struct Slot {
        bool attempted = false;
        std::shared_ptr<const PreparedFont> font;
    };
    Slot slots[3][5];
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
    static const char* const kSansL[] = {"/usr/share/fonts/DejaVuSans-ExtraLight.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans-ExtraLight.ttf", "/boot/fonts/DejaVuSans-ExtraLight.ttf", nullptr};
    static const char* const kNone[] = {nullptr};
    static const char* const* const kTable[3][5] = {
        {kSansR, kSansB, kSansI, kSansBI, kSansL},
        {kSerR,  kSerB,  kSerI,  kSerBI,  kNone},
        {kMonR,  kMonB,  kMonI,  kMonBI,  kNone},
    };
    return kTable[std::clamp(fam, 0, 2)][std::clamp(style, 0, 4)];
}

std::vector<uint8_t> read_file(FILE* fp) {
    std::vector<uint8_t> buf;
    if (std::fseek(fp, 0, SEEK_END) == 0) {
        const long size = std::ftell(fp);
        std::fseek(fp, 0, SEEK_SET);
        if (size > 12) buf.resize(static_cast<size_t>(size));
        if (std::fread(buf.data(), 1, buf.size(), fp) != buf.size()) buf.clear();
    }
    std::fclose(fp);
    return buf;
}

std::vector<uint8_t> read_file(const char* path) {
    FILE* fp = std::fopen(path, "rb");
    return fp ? read_file(fp) : std::vector<uint8_t>{};
}

std::vector<uint8_t> read_sys_font(int fam, int style) {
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
    if (len && len < MAX_PATH && style < 4) {
        const auto path = std::wstring(dir, len) + L"/Fonts/" +
                          names[std::clamp(fam, 0, 2)][std::clamp(style, 0, 3)];
        native = _wfopen(path.c_str(), L"rb");
    }
#else
    FILE* native = nullptr;
#endif
    if (native) return read_file(native);
    for (; *paths; ++paths) if (std::vector<uint8_t> bytes = read_file(*paths); !bytes.empty()) return bytes;
    return {};
}

std::shared_ptr<const PreparedFont> system_font(int fam, int style) {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(g_sys_font_mu);
#endif
    if (!g_sys_font_cache) g_sys_font_cache = new ProcessSysFontCache();
    auto& slot = g_sys_font_cache->slots[fam][style];
    if (!slot.attempted) {
        slot.attempted = true;
        std::vector<uint8_t> bytes = read_sys_font(fam, style);
        if (!bytes.empty()) slot.font = make_prepared(std::move(bytes));
    }
    return slot.font;
}

// The installed font for a character that the usual ones do not have, null without one
const SystemFont* fallback_font(uint32_t cp, int weight, bool italic, bool color) {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(g_sys_font_mu);
#endif
    return find_system_font(system_fonts(), cp, weight, italic, color);
}

const FontFamilies& installed_families() {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(g_sys_font_mu);
#endif
    static const auto* families = new FontFamilies(font_families(system_fonts()));
    return *families;
}

// By the full or the PostScript name, null without one
const SystemFont* installed_font(const std::string& name) {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(g_sys_font_mu);
#endif
    static const auto* names = [] {
        auto* all = new std::unordered_map<std::string, const SystemFont*>();
        for (const SystemFont& f : system_fonts()) for (const std::string& n : f.names) all->emplace(n, &f);
        return all;
    }();
    const auto it = names->find(name);
    return it == names->end() ? nullptr : it->second;
}

std::shared_ptr<const PreparedFont> load_installed_font(const SystemFont& font) {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(g_sys_font_mu);
#endif
    static auto* files = new std::unordered_map<const SystemFont*, std::shared_ptr<const PreparedFont>>();
    if (const auto it = files->find(&font); it != files->end()) return it->second;
    return files->emplace(&font, make_prepared(read_file(font.path.c_str()), font.index)).first->second;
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
    bool       ft_init_attempted = false;
    std::vector<FT_Face> ft_faces;
#endif
    FaceRef sys_faces[3][5]; // sans, serif, mono in regular, bold, italic, bold italic, light
    bool    sys_attempted[3][5]{};

    struct WebFace {
        enum class State : uint8_t { Idle, Wanted, Loading, Loaded, Failed };
        FontFaceDecl decl;
        bool   declared = false; // by a sheet of the page
        const SystemFont* installed = nullptr; // read when it is used
        State  state = State::Idle;
        size_t next_url = 0;
        std::shared_ptr<const PreparedFont> font;
        std::unordered_map<uint64_t, FaceRef> instances; // by weight, style, size and features
        struct Variant {
            std::shared_ptr<const FontFile::Replacements> replaces;
            std::shared_ptr<const FaceKernFast> kern;
        };
        std::unordered_map<uint32_t, Variant> variants; // by font features

        const Variant& variant(const FontFamilyList& families) {
            const auto [it, fresh] = variants.try_emplace(families.feature_hash);
            Variant& v = it->second;
            if (!fresh) return v;
            v.kern = font->kern;
            FontFeatures wanted = families.features;
            for (const auto& f : caps_plan(*font->file, families).features) wanted.push_back(f);
            auto by = font->file->replacements(wanted);
            if (by.empty()) return v;
            auto kern = std::make_shared<FaceKernFast>();
            kern->build(*font->file, KernTable(font->kern->table), by);
            v.kern = std::move(kern);
            v.replaces = std::make_shared<const FontFile::Replacements>(std::move(by));
            return v;
        }

        bool in_range(uint32_t cp) const {
            return decl.ranges.empty() || std::any_of(decl.ranges.begin(), decl.ranges.end(), [&](const auto& r) { return cp >= r.first && cp <= r.second; });
        }
        bool same_style(const WebFace& o) const {
            return decl.weight_min == o.decl.weight_min && decl.weight_max == o.decl.weight_max && decl.stretch_min == o.decl.stretch_min &&
                   decl.stretch_max == o.decl.stretch_max && decl.italic == o.decl.italic && decl.upright == o.decl.upright;
        }
        const FaceRef& instance(int weight, bool italic, int px, const FontFamilyList* families = nullptr) {
            const uint8_t off = families ? families->no_synthesis : 0;
            const FontFile& base = *font->file;
            const bool heavy = base.has_axis("wght"), slopes = base.has_axis("slnt") || base.has_axis("ital");
            const float w = decl.auto_weight ? static_cast<float>(weight) : std::clamp(static_cast<float>(weight), std::min(decl.weight_min, decl.weight_max), std::max(decl.weight_min, decl.weight_max));
            const bool slope = decl.auto_style ? italic : decl.italic && (italic || !decl.upright);
            FontSynthesis synth{weight >= 600 && decl.weight_max < 600.0f && !(off & kSynthWeight) && !(heavy && decl.auto_weight),
                                italic && !decl.italic && !(off & kSynthStyle) && !(slopes && decl.auto_style)};
            if (synth.bold || synth.slant) { // a file may have more than its rule says, one with an axis is set to what the rule says
                const FontSynthesis own = base.own_style();
                synth = {synth.bold && (heavy || !own.bold), synth.slant && (slopes || !own.slant)};
            }
            const uint32_t size = base.has_axis("opsz") ? std::min(static_cast<uint32_t>((px + 32) / 64), 8191u) : 0u;
            const uint64_t key = static_cast<uint64_t>(w * 16.0f) << 16 | size << 3 | (synth.bold ? 4u : 0u) | (synth.slant ? 2u : 0u) | (slope ? 1u : 0u);
            FontAxes axes = families ? families->axes.get() : FontAxes{};
            if (!decl.auto_stretch) axes.stretch = std::clamp(axes.stretch, std::min(decl.stretch_min, decl.stretch_max), std::max(decl.stretch_min, decl.stretch_max));
            const uint32_t features = families ? families->feature_hash : 0u;
            FaceRef& f = instances[key ^ static_cast<uint64_t>(axes == FontAxes{} ? 0u : axes.hash()) * 0x9E3779B97F4A7C15ull ^ static_cast<uint64_t>(features) * 0xC2B2AE3D27D4EB4Full];
            if (!f) {
                auto made = std::make_shared<Face>();
                made->file = base.instance(w, slope, static_cast<float>(px) / 64.0f, axes);
                if (!made->file) made->file = font->file;
                made->kern = font->kern;
                if (features) {
                    const Variant& v = variant(*families);
                    made->kern = v.kern;
                    made->replaces = v.replaces;
                }
                made->synth = synth;
                made->size = decl.size;
                made->ascent = decl.ascent;
                made->descent = decl.descent;
                made->line_gap = decl.line_gap;
                f = std::move(made);
            }
            return f;
        }
    };
    using WebFaceRef = std::shared_ptr<WebFace>;

    // Goes on to the next source of a rule that is there. An installed font is read at once, false if a file is needed or none is left.
    static bool open_local(WebFace& f) {
        const auto& urls = f.decl.urls;
        if (!f.declared || f.state == WebFace::State::Failed) return false;
        for (; f.next_url < urls.size() && is_local_font(urls[f.next_url]); ++f.next_url) {
            const SystemFont* font = installed_font(urls[f.next_url].substr(1));
            if (font) f.font = load_installed_font(*font);
            if (!f.font) continue;
            f.state = WebFace::State::Loaded;
            return true;
        }
        if (f.next_url == urls.size()) f.state = WebFace::State::Failed;
        return false;
    }

    // Faces that are made of others: the system fonts with features, and the smaller capitals of a font
    struct Derived { FaceRef from, face; };
    struct DerivedKey {
        const Face* from;
        uint64_t    what; // the features, or the size in 1/64 px above them
        bool operator==(const DerivedKey&) const = default;
    };
    struct DerivedHash { size_t operator()(const DerivedKey& k) const noexcept { return static_cast<size_t>((reinterpret_cast<uintptr_t>(k.from) >> 4) ^ k.what * 0x9E3779B97F4A7C15ull); } };
    std::unordered_map<DerivedKey, Derived, DerivedHash> derived;
    std::unordered_map<uint64_t, CapsPlan> caps_plans; // by font and kind
    std::unordered_map<uint64_t, std::shared_ptr<const FaceKernFast>> raised_kern; // by font

    const CapsPlan& plan_locked(const FontFile& file, const FontFamilyList& families) {
        const uint64_t kind = static_cast<uint64_t>(families.caps) << 1 | (families.no_synthesis & kSynthSmallCaps ? 1u : 0u);
        const auto [it, fresh] = caps_plans.try_emplace(file.identity() * 32u + kind);
        if (fresh) it->second = caps_plan(file, families);
        return it->second;
    }

    const FaceRef& featured_locked(const FaceRef& face, const FontFamilyList& families) {
        const auto [it, fresh] = derived.try_emplace({face.get(), families.feature_hash});
        if (!fresh) return it->second.face;
        FontFeatures wanted = families.features;
        for (const auto& f : plan_locked(*face->file, families).features) wanted.push_back(f);
        auto by = face->file->replacements(wanted);
        it->second = {face, face};
        if (by.empty()) return it->second.face;
        auto made = std::make_shared<Face>(*face);
        auto kern = std::make_shared<FaceKernFast>();
        kern->build(*face->file, KernTable(face->kern->table), by);
        made->kern = std::move(kern);
        made->replaces = std::make_shared<const FontFile::Replacements>(std::move(by));
        return it->second.face = std::move(made);
    }

    const FaceRef& smaller_locked(const FaceRef& face, int px) {
        const auto [it, fresh] = derived.try_emplace({face.get(), 1ull << 63 | static_cast<uint64_t>(px)});
        if (!fresh) return it->second.face;
        auto made = std::make_shared<Face>(*face);
        made->size = face->size * std::max(1.0f, std::round(em(px) * kSmallCapital)) / em(px);
        made->replaces = nullptr;
        auto& kern = raised_kern[face->file->identity()];
        if (!kern) {
            auto own = std::make_shared<FaceKernFast>();
            own->build(*face->file, KernTable(face->kern->table), {}, true);
            kern = std::move(own);
        }
        made->kern = kern;
        it->second = {face, std::move(made)};
        return it->second.face;
    }

    static WebFaceRef make_installed(const SystemFont& font) {
        auto face = std::make_shared<WebFace>();
        face->installed = &font;
        face->decl.weight_min = font.variable ? 1.0f : static_cast<float>(font.weight);
        face->decl.weight_max = font.variable ? 1000.0f : static_cast<float>(font.weight);
        if (font.variable) face->decl.stretch_min = 0.0f, face->decl.stretch_max = std::numeric_limits<float>::max();
        face->decl.italic = font.italic;
        face->decl.upright = !font.italic;
        return face;
    }

    struct WebFamily {
        uint32_t id = 0;
        uint32_t version = 1; // counts changes of what text looks like
        std::vector<WebFaceRef> faces;
        bool loaded() const { return std::any_of(faces.begin(), faces.end(), [](const WebFaceRef& f) { return f->font != nullptr; }); }
    };

    // Installed fonts that were needed, and the one for each character by its style
    std::unordered_map<const SystemFont*, WebFaceRef> fallback_faces;
    std::unordered_map<uint64_t, WebFace*> fallback_for;
    const FontFamilies& installed = installed_families();

    // Characters that are one glyph together: an emoji sequence, or a ligature of `font`
    struct Sequence {
        std::vector<uint32_t> characters;
        uint32_t gid = 0; // in the emoji font, 0 for the text style of the first character
        uint64_t font = 0; // FontFile::identity()
        bool operator<(const Sequence& o) const { return std::tie(font, gid, characters) < std::tie(o.font, o.gid, o.characters); }
    };
    static constexpr uint32_t kFirstSequence = 0x110000u;
    std::vector<Sequence> sequences;
    std::map<Sequence, uint32_t> sequence_number;
    RunShaper shaper;

    uint32_t number_of(Sequence seq) {
        if (const auto it = sequence_number.find(seq); it != sequence_number.end()) return it->second;
        const uint32_t number = kFirstSequence + static_cast<uint32_t>(sequences.size());
        sequence_number.emplace(seq, number);
        sequences.push_back(std::move(seq));
        return number;
    }

    std::unordered_map<uint64_t, std::unordered_map<std::string, WebFamily>> web_families; // by scope and name
    std::unordered_map<std::string, WebFamily> installed_used;
    std::unordered_map<uint32_t, std::vector<FontFaceDecl>> declared; // by page
    std::unordered_set<std::string> loading; // URLs
    // Icon fonts, the last resort for private use characters
    std::vector<WebFaceRef> icon_faces;
    uint32_t next_family_id = 1;
    std::atomic<uint64_t> web_font_gen{0};
    std::atomic<size_t> web_font_count{0};
    std::atomic<bool>& wanted;

    struct FaceSizeKey {
        uint64_t stack_sig = 0;
        uint64_t face_px = 0;
        bool operator==(const FaceSizeKey& o) const noexcept {
            return face_px == o.face_px && stack_sig == o.stack_sig;
        }
    };
    struct FaceSizeKeyHash {
        size_t operator()(const FaceSizeKey& k) const noexcept {
            uint64_t h = k.stack_sig ^ (k.face_px * 0x9E3779B97F4A7C15ULL);
            h ^= h >> 33;
            h *= 0xFF51AFD7ED558CCDULL;
            h ^= h >> 33;
            return static_cast<size_t>(h);
        }
    };

    struct GlyphCacheKey {
        uint64_t stack_sig = 0;
        uint32_t cp = 0;
        uint64_t face_px = 0;
        bool operator==(const GlyphCacheKey& o) const noexcept {
            return cp == o.cp && face_px == o.face_px && stack_sig == o.stack_sig;
        }
    };
    struct GlyphCacheKeyHash {
        size_t operator()(const GlyphCacheKey& k) const noexcept {
            uint64_t h = k.stack_sig ^ static_cast<uint64_t>(k.cp) * 0x9E3779B97F4A7C15ULL ^ k.face_px * 0xC2B2AE3D27D4EB4FULL;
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

    // The extent of the font of each character that was asked for, in pages of 256
    struct ExtentTable {
        static constexpr uint32_t kUnknown = ~0u;
        std::vector<TextExtent> fonts;
        std::unordered_map<uint32_t, std::vector<uint32_t>> pages;

        uint32_t find(uint32_t cp) const {
            const auto page = pages.find(cp >> 8);
            return page == pages.end() ? kUnknown : page->second[cp & 255u];
        }
    };
    std::unordered_map<FaceSizeKey, ExtentTable, FaceSizeKeyHash> extent_cache;

    // Advances and kerning of the ASCII characters in one style, complete when it is made
    struct AsciiMetricsTable {
        float advance[128]{};
        float kern_scale = 0.0f;
        std::shared_ptr<const std::vector<int16_t>> kern_fu; // 96 * 96, null without kerning
        std::array<bool, 128> pending{}; // a font that is not loaded has this character
        size_t pending_count = 0;
        bool usable(uint8_t ch) const { return ch < 128u && !pending[ch]; }
        bool may_join(uint8_t left, uint8_t right) const {
            return kern_fu && left >= 32u && right >= 32u && (*kern_fu)[(left - 32u) * 96u + (right - 32u)] == kMayJoin;
        }
        float kerning(uint32_t left, uint32_t right) const {
            if (!kern_fu || left < 32u || left >= 128u || right < 32u || right >= 128u) return 0.0f;
            return static_cast<float>((*kern_fu)[(left - 32u) * 96u + (right - 32u)]) * kern_scale;
        }
    };
    std::unordered_map<FaceSizeKey, AsciiMetricsTable, FaceSizeKeyHash> ascii_tables;
    struct CharMetrics { FaceRef face; uint32_t gid = 0; float advance = 0.0f; };
    using CharTable = std::unordered_map<uint32_t, CharMetrics>;
    std::unordered_map<FaceSizeKey, CharTable, FaceSizeKeyHash> char_tables; // all other characters
    size_t char_count = 0;

    explicit Impl(std::atomic<bool>& wanted_flag) : wanted(wanted_flag) {}

    ~Impl() {
#ifdef BRWSR_HAS_FREETYPE
        for (FT_Face f : ft_faces) FT_Done_Face(f);
        if (ft) FT_Done_FreeType(ft);
#endif
    }

    // Font sizes are kept in 1/64 px
    static int to_px(float size_px) { return static_cast<int>(std::lround(std::clamp(size_px, 1.0f / 64.0f, 200000.0f) * 64.0f)); }
    static float em(int px) { return static_cast<float>(px) / 64.0f; }
    // Glyphs come in steps of 1/8 px, so that a zoom does not fill the cache
    static int to_glyph_px(float size_px) { return static_cast<int>(std::lround(std::clamp(size_px, kMinGlyphPx, kMaxGlyphPx) * 8.0f)) * 8; }

    // The system fonts have up to three weights
    static int system_weight(int weight) { return weight >= 600 ? 700 : weight < 400 ? 200 : 400; }

    static uint64_t make_face_px(FontFamily fam, int px, int weight, bool italic, uint64_t stack_sig) {
        // The exact weight counts only with a list of families
        const uint32_t w = (stack_sig == 0)
            ? static_cast<uint32_t>(system_weight(weight))
            : static_cast<uint32_t>(std::clamp(weight, 1, 1000));
        return static_cast<uint64_t>(static_cast<uint8_t>(fam)) << 36 | static_cast<uint64_t>(w) << 25 |
               static_cast<uint64_t>(italic ? 1u : 0u) << 24 | static_cast<uint64_t>(px);
    }

    static const char* generic_name(FontFamily fam) {
        static constexpr const char* names[] = {"sans-serif", "serif", "monospace"};
        return names[std::clamp(static_cast<int>(fam), 0, 2)];
    }

    const WebFamily* web_family(const std::string& name, const FontFamilyList* families) const {
        const auto find = [&](uint64_t scope) -> const WebFamily* {
            const auto of = web_families.find(scope);
            if (of == web_families.end()) return nullptr;
            const auto it = of->second.find(name);
            return it == of->second.end() ? nullptr : &it->second;
        };
        // What was registered without a page is for all of them
        if (families && page_of(families->scope)) if (const WebFamily* own = find(families->scope)) return own;
        return find(families && !page_of(families->scope) ? families->scope : 0);
    }

    // Another number for each state of the web fonts, in any engine; never 0
    static uint64_t next_state() {
        static std::atomic<uint64_t> last{0};
        return last.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }
    uint64_t state = next_state();
    void families_changed() { // needs the exclusive lock
        state = next_state();
        web_font_gen.fetch_add(1u, std::memory_order_relaxed);
    }

    uint64_t stack_sig_locked(FontFamily fam, const FontFamilyList* families) const {
        if (!families) return compute_stack_sig_locked(fam, nullptr);
        const uint64_t tag = state << 8 | static_cast<uint8_t>(fam);
        uint64_t sig = 0;
        if (families->engine_key.get(tag, sig)) return sig;
        sig = compute_stack_sig_locked(fam, families);
        families->engine_key.set(tag, sig);
        return sig;
    }

    uint64_t compute_stack_sig_locked(FontFamily fam, const FontFamilyList* families) const {
        if (web_families.empty() && !families) return 0;
        uint64_t sig = families && families->feature_hash ? families->feature_hash | 3ull << 60 : 0;
        auto mix_tag = [&](uint64_t tag) {
            if (sig == 0) {
                sig = tag;
            } else {
                sig ^= tag + 0x9E3779B97F4A7C15ULL + (sig << 6) + (sig >> 2);
                if (sig == 0) sig = 1;
            }
        };
        auto mix_family = [&](const WebFamily& f) { mix_tag(static_cast<uint64_t>(f.id) << 32 | f.version); };
        if (families) {
            for (const auto& name : families->names) {
                if (FontFamily g{}; name[0] == '\x02') {
                    mix_tag(static_cast<uint64_t>(name[1]) | 1ull << 62);
                    if (const WebFamily* web = is_generic_font_name(name, g) ? web_family(generic_name(g), families) : nullptr) mix_family(*web);
                } else if (const WebFamily* web = web_family(name, families)) mix_family(*web);
                else if (auto f = installed.find(name); f != installed.end()) mix_tag(reinterpret_cast<uintptr_t>(f->second.front()) | 1ull << 63);
            }
        }
        // An @font-face may replace a generic family
        if (const WebFamily* web = web_family(generic_name(fam), families)) mix_family(*web);
        if (sig && families && families->no_synthesis) mix_tag(families->no_synthesis);
        if (sig && families && families->axes) mix_tag(families->axes.hash | 1ull << 61);
        if (families && !families->kerning) mix_tag(5ull << 60);
        if (sig && joins(families) && !(sig ^= 0x5851F42D4C957F2Dull)) sig = 1;
        return sig;
    }

    // CSS Fonts 4 §5.2: the best style of a family; the faces that differ only in unicode-range belong together.
    static WebFace* match_style(const WebFamily& fam, int weight, bool italic, const FontFamilyList* families) {
        const float w = static_cast<float>(std::clamp(weight, 1, 1000)), wide = families && families->axes ? families->axes.p->stretch : 100.0f;
        WebFace* best = nullptr;
        std::array<float, 5> best_score{};
        for (const auto& f : fam.faces) {
            const auto stretch = range_distance(f->decl.stretch_min, f->decl.stretch_max, wide, wide > 100.0f, std::numeric_limits<float>::max());
            const auto heavy = range_distance(f->decl.weight_min, f->decl.weight_max, w, w >= 400.0f, w <= 500.0f ? 500.0f : 1000.0f);
            const bool slope = italic ? f->decl.italic : f->decl.upright;
            const std::array<float, 5> score{static_cast<float>(stretch.first), stretch.second, slope ? 0.0f : 1.0f, static_cast<float>(heavy.first), heavy.second};
            if (best && !std::lexicographical_compare(score.begin(), score.end(), best_score.begin(), best_score.end())) continue;
            best = f.get();
            best_score = score;
        }
        return best;
    }

    struct Resolved {
        const FaceRef* face = nullptr; // null if there is no font at all
        uint32_t gid = 0;
        bool pending = false; // a font that comes first is not loaded yet
    };

    // The best style of an installed family, null if there is no such family
    WebFace* installed_locked(const std::string& name, int weight, bool italic, const FontFamilyList* families) {
        const auto known = installed.find(name);
        if (known == installed.end()) return nullptr;
        WebFamily& fam = installed_used[name];
        if (fam.faces.empty()) for (const SystemFont* f : known->second) fam.faces.push_back(make_installed(*f));
        WebFace* face = match_style(fam, weight, italic, families);
        if (!face->font && face->state != WebFace::State::Failed) {
            face->font = load_installed_font(*face->installed);
            if (!face->font) face->state = WebFace::State::Failed;
        }
        return face->font ? face : nullptr;
    }

    // An installed font for a character, null without one
    WebFace* fallback_locked(uint32_t cp, int weight, bool italic, bool color) {
        const uint64_t key = static_cast<uint64_t>(cp) << 16 | static_cast<uint64_t>(weight) << 2 | (italic ? 2u : 0u) | (color ? 1u : 0u);
        if (const auto it = fallback_for.find(key); it != fallback_for.end()) return it->second;
        WebFace*& out = fallback_for[key];
        const SystemFont* font = fallback_font(cp, weight, italic, color);
        if (!font) return nullptr;
        WebFaceRef& face = fallback_faces[font];
        if (!face) {
            face = make_installed(*font);
            face->font = load_installed_font(*font);
        }
        return out = face->font ? face.get() : nullptr;
    }

    // The characters of text[from, to), with one number above them for each emoji sequence. A letter whose capital is several ones
    // becomes small ones for these if `spread` says so.
    template <class Spread> void read_locked(std::string_view text, size_t from, size_t to, bool right, std::vector<TextItem>& out, Spread&& spread) {
        std::vector<uint32_t> cps, places;
        for (const char *p = text.data() + from, *const end = text.data() + to; p < end;) {
            places.push_back(static_cast<uint32_t>(p - text.data()));
            const char* const start = p;
            utf8::take_wtf(p, end);
            const char* two = p; // halves that met are one character
            if (two < end) utf8::take_wtf(two, end);
            size_t n = 0;
            utf8::decode_shown(start, static_cast<size_t>(two - start), [&](uint32_t cp) {
                if (!n++) cps.push_back(cp);
            });
            if (n == 1) p = two;
            uint32_t to[3]{};
            const size_t many = cps.back() > 0x7Fu ? utf8::full_upper(cps.back(), to) : 1;
            if (many < 2 || !spread(cps.back())) continue;
            cps.back() = utf8::simple_lower(to[0]);
            for (size_t i = 1; i < many; ++i) cps.push_back(utf8::simple_lower(to[i])), places.push_back(places.back());
        }
        out.clear();
        for (size_t i = 0; i < cps.size();) {
            const size_t end = emoji_sequence_end(cps, i), len = end - i;
            const bool as_text = len > 1 && cps[end - 1] == 0xFE0Eu;
            WebFace* face = len > 1 && !as_text ? fallback_locked(cps[i], 400, false, true) : nullptr;
            uint32_t gid = 0;
            if (face) {
                const FontFile& font = *face->font->file;
                std::vector<uint32_t> gids;
                for (size_t k = i; k < end; ++k) if (cps[k] != 0xFE0Fu) gids.push_back(font.glyph_index(cps[k]));
                gid = gids.size() == 1 ? gids[0] : font.ligature(std::move(gids));
            }
            if (!gid && !as_text) { // each on its own
                for (; i < end; ++i) out.push_back({cps[i], places[i], right});
                continue;
            }
            out.push_back({number_of({{cps.begin() + static_cast<ptrdiff_t>(i), cps.begin() + static_cast<ptrdiff_t>(end)}, gid}), places[i], right});
            i = end;
        }
    }

    static bool kerns(const FontFamilyList* families) { return !families || families->kerning; }
    static bool joins(const FontFamilyList* families) { return families && families->ligatures; }

    // Replaces the ligatures of web and named fonts by one number each.
    void join_ligatures_locked(std::vector<TextItem>& items, FontFamily fam, float size_px, int weight, bool italic, const FontFamilyList* families) {
        const int px = to_px(size_px);
        std::vector<uint32_t> gids, lengths;
        size_t w = 0;
        for (size_t i = 0; i < items.size();) {
            const FontFile* font = nullptr;
            size_t end = i;
            gids.clear();
            for (; end < items.size() && !items[end].right && items[end].cp < kFirstSequence && !default_ignorable(items[end].cp); ++end) {
                const Resolved r = resolve_locked(items[end].cp, fam, families, weight, italic, px, false);
                const FontFile* f = r.face && r.gid ? (*r.face)->file.get() : nullptr;
                if (!f || !f->has_ligatures() || (font && f != font)) break;
                font = f;
                gids.push_back(r.gid);
            }
            if (gids.empty()) {
                items[w++] = items[i++];
                continue;
            }
            lengths.assign(gids.size(), 1);
            font->join(gids, lengths);
            for (size_t k = 0; k < gids.size(); ++k) {
                TextItem item = items[i];
                if (lengths[k] > 1) {
                    Sequence seq{{}, gids[k], font->identity()};
                    for (size_t c = i; c < i + lengths[k]; ++c) seq.characters.push_back(items[c].cp);
                    item.cp = number_of(std::move(seq));
                }
                items[w++] = item;
                i += lengths[k];
            }
        }
        items.resize(w);
    }

    Resolved resolve_locked(uint32_t cp, FontFamily fam, const FontFamilyList* families, int weight, bool italic, int px, bool want) {
        if (cp >= kFirstSequence && cp - kFirstSequence < sequences.size() && sequences[cp - kFirstSequence].font) { // a glyph in the font of its first letter
            const Sequence& seq = sequences[cp - kFirstSequence];
            Resolved out = resolve_locked(seq.characters[0], fam, families, weight, italic, px, want);
            if (out.face && (*out.face)->file->identity() == seq.font) out.gid = seq.gid;
            return out;
        }
        Resolved out = font_of_locked(cp, fam, families, weight, italic, px, want);
        if (families && families->caps != FontCaps::Normal && out.gid && out.face && plan_locked(*(*out.face)->file, *families).shrinks(cp)) {
            const Resolved capital = font_of_locked(utf8::simple_upper(cp), fam, families, weight, italic, px, want);
            if (capital.gid) out = {&smaller_locked(*capital.face, px), capital.gid, out.pending || capital.pending};
        }
        if (out.gid && out.face && *out.face && (*out.face)->replaces && cp < kFirstSequence) out.gid = (*out.face)->file->replaced(out.gid, *(*out.face)->replaces);
        return out;
    }

    // The font for a character: the families in their order, then icon fonts and the system.
    Resolved font_of_locked(uint32_t cp, FontFamily fam, const FontFamilyList* families, int weight, bool italic, int px, bool want) {
        Resolved out;
        bool emoji = cp >= 0x231Au && in_ranges(kEmojiPresentation, cp);
        uint32_t emoji_gid = 0;
        if (cp >= kFirstSequence) {
            if (cp - kFirstSequence >= sequences.size()) return out;
            const Sequence& seq = sequences[cp - kFirstSequence];
            cp = seq.characters[0];
            emoji_gid = seq.gid;
            emoji = emoji_gid != 0;
        }
        if (emoji) {
            if (WebFace* face = fallback_locked(cp, 400, false, true)) {
                out.gid = emoji_gid ? emoji_gid : face->font->file->glyph_index(cp);
                out.face = &face->instance(400, false, px);
                return out;
            }
        }
        auto try_family = [&](const std::string& name) {
            const WebFamily* web = web_family(name, families);
            if (!web) return false;
            const WebFace* style = match_style(*web, weight, italic, families);
            // The last rule wins where ranges overlap
            for (auto f = web->faces.rbegin(); f != web->faces.rend(); ++f) {
                WebFace& face = **f;
                if (face.state == WebFace::State::Failed || !face.same_style(*style) || !face.in_range(cp)) continue;
                if (!face.font && !open_local(face)) {
                    if (face.state == WebFace::State::Failed) continue;
                    out.pending = true;
                    if (want && face.state == WebFace::State::Idle) {
                        face.state = WebFace::State::Wanted;
                        wanted.store(true, std::memory_order_relaxed);
                    }
                    continue;
                }
                if (const uint32_t gid = face.font->file->glyph_index(cp)) {
                    out.face = &face.instance(weight, italic, px, families);
                    out.gid = gid;
                    return true;
                }
            }
            return false;
        };
        if (families) {
            for (const auto& name : families->names) {
                if (FontFamily g{}; is_generic_font_name(name, g)) {
                    if (try_family(generic_name(g))) return out;
                    if (const FaceRef& sys = system_face(g, weight, italic, families); sys && (out.gid = sys->file->glyph_index(cp))) {
                        out.face = &sys;
                        return out;
                    }
                    continue;
                }
                if (name == kEmojiFontName) {
                    WebFace* face = fallback_locked(cp, 400, false, true);
                    if (!face) continue;
                    out.gid = face->font->file->glyph_index(cp);
                    out.face = &face->instance(400, false, px);
                    return out;
                }
                if (try_family(name)) return out;
                WebFace* face = web_family(name, families) ? nullptr : installed_locked(name, weight, italic, families);
                if (!face) continue;
                if (const uint32_t gid = face->font->file->glyph_index(cp)) {
                    out.face = &face->instance(weight, italic, px, families);
                    out.gid = gid;
                    return out;
                }
            }
        }
        if (try_family(generic_name(fam))) return out;
        const FaceRef& sys = system_face(fam, weight, italic, families);
        if (sys) {
            out.face = &sys;
            out.gid = sys->file->glyph_index(cp);
        }
        if (!out.gid && cp >= 0xA0u && !private_use(cp) && !default_ignorable(cp)) {
            if (WebFace* face = fallback_locked(cp, weight, italic, false)) {
                out.gid = face->font->file->glyph_index(cp);
                out.face = &face->instance(weight, italic, px, families);
            }
        }
        if (cp >= 0xE000u) {
            for (const auto& icon : icon_faces) {
                if (const uint32_t of = page_of(icon->decl.scope); of && of != page_of(families ? families->scope : 0)) continue;
                if (const uint32_t gid = icon->font->file->glyph_index(cp)) {
                    out.face = &icon->instance(weight, italic, px, families);
                    out.gid = gid;
                    break;
                }
            }
        }
        return out;
    }

    // The first available font gives the height of a line.
    const FaceRef& primary_face_locked(FontFamily fam, const FontFamilyList* families, int weight, bool italic, int px) {
        auto of_family = [&](const std::string& name) -> const FaceRef* {
            const WebFamily* web = web_family(name, families);
            if (!web) return nullptr;
            const WebFace* style = match_style(*web, weight, italic, families);
            for (auto f = web->faces.rbegin(); f != web->faces.rend(); ++f)
                if ((*f)->same_style(*style) && (*f)->in_range(' ') && ((*f)->font || open_local(**f))) return &(*f)->instance(weight, italic, px, families);
            return nullptr;
        };
        if (families) {
            for (const auto& name : families->names) {
                if (FontFamily g{}; is_generic_font_name(name, g)) {
                    if (const FaceRef* f = of_family(generic_name(g))) return *f;
                    if (const FaceRef& sys = system_face(g, weight, italic, families)) return sys;
                }
                if (const FaceRef* f = of_family(name)) return *f;
                WebFace* face = web_family(name, families) ? nullptr : installed_locked(name, weight, italic, families);
                if (face) return face->instance(weight, italic, px, families);
            }
        }
        if (const FaceRef* f = of_family(generic_name(fam))) return *f;
        return system_face(fam, weight, italic, families);
    }

    const FaceRef& load_system_face(int f, int s) {
        if (!sys_attempted[f][s]) {
            sys_attempted[f][s] = true;
            if (const auto font = system_font(f, s)) {
                auto face = std::make_shared<Face>();
                face->file = font->file;
                face->kern = font->kern;
#ifdef BRWSR_HAS_FREETYPE
                if (!std::exchange(ft_init_attempted, true) && FT_Init_FreeType(&ft) != 0) ft = nullptr;
                const auto& bytes = font->file->bytes();
                if (ft && FT_New_Memory_Face(ft, bytes.data(), static_cast<FT_Long>(bytes.size()), 0, &face->ft) == 0) ft_faces.push_back(face->ft);
                else face->ft = nullptr;
#endif
                sys_faces[f][s] = std::move(face);
            }
        }
        return sys_faces[f][s];
    }

    const FaceRef& system_face(FontFamily fam, int weight, bool italic, const FontFamilyList* families) {
        const FaceRef& face = plain_system_face(fam, weight, italic);
        return face && families && families->feature_hash ? featured_locked(face, *families) : face;
    }

    const FaceRef& plain_system_face(FontFamily fam, int weight, bool italic) {
        const int f = std::clamp(static_cast<int>(fam), 0, 2), s = system_weight(weight) < 400 && !italic ? 4 : (weight >= 600 ? 1 : 0) | (italic ? 2 : 0);
        for (const auto& [family, style] : {std::pair{f, s}, std::pair{f, 0}}) {
            if (const FaceRef& face = load_system_face(family, style)) return face;
        }
        return load_system_face(0, 0);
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

    static float face_advance(const Face& face, uint32_t gid, int px) {
#ifdef BRWSR_HAS_FREETYPE
        if (face.ft) {
            FT_Set_Char_Size(face.ft, 0, px, 72, 72);
            if (FT_Load_Glyph(face.ft, gid, FT_LOAD_DEFAULT) == 0) return static_cast<float>(face.ft->glyph->advance.x) / 64.0f;
        }
#endif
        return face.file->advance(gid, face.em(px));
    }

    // A glyph that is a picture, scaled to the size of the text
    static bool draw_picture(const Face& face, uint32_t gid, int px, GlyphBitmap& g) {
        const FontFile::Picture pic = face.file->picture(gid, face.em(px));
        Image src;
        if (!pic.png.n || !decode_image(pic.png.p, pic.png.n, src) || !src.valid()) return false;
        const float k = face.em(px) / pic.ppem;
        auto out = std::make_shared<Image>();
        out->width = g.width = std::max(1, static_cast<int>(std::lround(static_cast<float>(src.width) * k)));
        out->height = g.height = std::max(1, static_cast<int>(std::lround(static_cast<float>(src.height) * k)));
        g.bearing_x = static_cast<int>(std::lround(static_cast<float>(pic.bearing_x) * k));
        g.bearing_y = static_cast<int>(std::lround(static_cast<float>(pic.bearing_y) * k));
        g.advance = face.file->advance(gid, face.em(px));
        out->rgba.resize(static_cast<size_t>(g.width) * static_cast<size_t>(g.height) * 4u);
        g.alpha.resize(static_cast<size_t>(g.width) * static_cast<size_t>(g.height));
        const float sx = static_cast<float>(src.width) / static_cast<float>(g.width), sy = static_cast<float>(src.height) / static_cast<float>(g.height);
        // Mean of the area below each pixel, at least the pixel next to it
        for (int y = 0; y < g.height; ++y) {
            const float y0 = static_cast<float>(y) * sy, y1 = y0 + sy;
            for (int x = 0; x < g.width; ++x) {
                const float x0 = static_cast<float>(x) * sx, x1 = x0 + sx;
                float sum[4]{}, area = 0.0f;
                for (int v = static_cast<int>(y0); v < src.height && static_cast<float>(v) < y1; ++v) {
                    const float hy = std::min(y1, static_cast<float>(v + 1)) - std::max(y0, static_cast<float>(v));
                    for (int u = static_cast<int>(x0); u < src.width && static_cast<float>(u) < x1; ++u) {
                        const float w = hy * (std::min(x1, static_cast<float>(u + 1)) - std::max(x0, static_cast<float>(u)));
                        const uint8_t* p = src.rgba.data() + (static_cast<size_t>(v) * static_cast<size_t>(src.width) + static_cast<size_t>(u)) * 4u;
                        const float a = w * static_cast<float>(p[3]);
                        for (int c = 0; c < 3; ++c) sum[c] += a * static_cast<float>(p[c]);
                        sum[3] += a;
                        area += w;
                    }
                }
                const size_t at = static_cast<size_t>(y) * static_cast<size_t>(g.width) + static_cast<size_t>(x);
                if (sum[3] <= 0.0f || area <= 0.0f) continue;
                for (int c = 0; c < 3; ++c) out->rgba[at * 4 + static_cast<size_t>(c)] = static_cast<uint8_t>(sum[c] / sum[3] + 0.5f);
                g.alpha[at] = out->rgba[at * 4 + 3] = static_cast<uint8_t>(std::min(255.0f, sum[3] / area + 0.5f));
            }
        }
        g.color = std::move(out);
        return true;
    }

    static void draw_glyph(const Face& face, uint32_t gid, int px, GlyphBitmap& g) {
        if (face.size <= 0.0f || draw_color_glyph(*face.file, gid, std::min(face.em(px), 4.0f * kMaxGlyphPx), Color::black(), g) || draw_picture(face, gid, px, g)) return;
#ifdef BRWSR_HAS_FREETYPE
        if (face.ft) {
            FT_Set_Char_Size(face.ft, 0, px, 72, 72);
            if (FT_Load_Glyph(face.ft, gid, FT_LOAD_RENDER) == 0) {
                const FT_GlyphSlot slot = face.ft->glyph;
                g.width = static_cast<int>(slot->bitmap.width);
                g.height = static_cast<int>(slot->bitmap.rows);
                g.bearing_x = slot->bitmap_left;
                g.bearing_y = slot->bitmap_top;
                g.advance = static_cast<float>(slot->advance.x) / 64.0f;
                if (g.width <= 0 || g.height <= 0 || !slot->bitmap.buffer) return;
                g.alpha.assign(static_cast<size_t>(g.width) * static_cast<size_t>(g.height), 0);
                const int pitch = slot->bitmap.pitch, abs_pitch = std::abs(pitch);
                for (int y = 0; y < g.height; ++y) {
                    const uint8_t* src = slot->bitmap.buffer + static_cast<size_t>(pitch < 0 ? g.height - 1 - y : y) * static_cast<size_t>(abs_pitch);
                    uint8_t* dst = g.alpha.data() + static_cast<size_t>(y) * static_cast<size_t>(g.width);
                    if (slot->bitmap.pixel_mode == FT_PIXEL_MODE_MONO) {
                        for (int x = 0; x < g.width && (x >> 3) < abs_pitch; ++x) dst[x] = (src[x >> 3] & (0x80u >> (x & 7))) ? 255 : 0;
                    } else if (slot->bitmap.pixel_mode == FT_PIXEL_MODE_GRAY) {
                        std::copy_n(src, std::min(g.width, abs_pitch), dst);
                    }
                }
                return;
            }
        }
#endif
        face.file->rasterize(gid, std::min(face.em(px), 4.0f * kMaxGlyphPx), face.synth, g);
    }

    void store_glyph_locked(const GlyphCacheKey& key, std::shared_ptr<const GlyphBitmap> g) {
        auto& entry = cache[key];
        if (!entry.bmp) entry.bmp = std::move(g);
        entry.last_used_tick.store(lru_clock.fetch_add(1u, std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
    }

    std::shared_ptr<const GlyphBitmap> get_glyph_locked(uint32_t cp, FontFamily fam,
                                                        float size_px, int weight, bool italic,
                                                        const FontFamilyList* families) {
        const int px = to_glyph_px(size_px);
        const uint64_t sig = stack_sig_locked(fam, families);
        const GlyphCacheKey key{sig, cp, make_face_px(fam, px, weight, italic, sig)};
        auto it = cache.find(key);
        if (it != cache.end()) {
            touch_entry(it->second);
            return it->second.bmp;
        }
        auto g = std::make_shared<GlyphBitmap>();
        const Resolved r = resolve_locked(cp, fam, families, weight, italic, px, true);
        if (default_ignorable(cp)) *g = {};
        else if (r.face) draw_glyph(**r.face, r.gid, px, *g);
        else *g = rasterize_fallback(cp, size_px, weight >= 600);
        store_glyph_locked(key, g);
        evict_lru_if_needed();
        return g;
    }

    const AsciiMetricsTable* find_ascii_table(FontFamily fam, float size_px, int weight, bool italic, const FontFamilyList* families) const {
        const uint64_t sig = stack_sig_locked(fam, families);
        const auto it = ascii_tables.find({sig, make_face_px(fam, to_px(size_px), weight, italic, sig)});
        return it == ascii_tables.end() ? nullptr : &it->second;
    }

    AsciiMetricsTable& get_ascii_table_locked(FontFamily fam, float size_px, int weight, bool italic,
                                              const FontFamilyList* families) {
        const int px = to_px(size_px);
        const uint64_t sig = stack_sig_locked(fam, families);
        const FaceSizeKey key{sig, make_face_px(fam, px, weight, italic, sig)};
        auto it = ascii_tables.find(key);
        if (it != ascii_tables.end()) return it->second;

        if (ascii_tables.size() >= 512u) ascii_tables.clear();
        if (derived.size() > 4096u) { // letters have kerning only with others of the same face
            derived.clear();
            char_tables.clear();
            char_count = 0;
        }
        auto& tbl = ascii_tables[key];
        const Face* faces[128]{};
        const Face* main = nullptr;
        auto table_of = [&](const Face* f) -> const std::shared_ptr<const std::vector<int16_t>>& {
            static const std::shared_ptr<const std::vector<int16_t>> none;
            if (!f || !f->kern) return none;
            return joins(families) && f->kern->ascii_joined ? f->kern->ascii_joined : f->kern->ascii_kern_fu;
        };
        bool mixed = false;
        for (uint32_t ch = 0; ch < 128u; ++ch) {
            const Resolved r = resolve_locked(ch, fam, families, weight, italic, px, false);
            faces[ch] = r.face ? r.face->get() : nullptr;
            tbl.advance[ch] = faces[ch] ? face_advance(*faces[ch], r.gid, px) : fallback_advance(size_px);
            tbl.pending[ch] = r.pending;
            tbl.pending_count += r.pending;
            if (!main && ch > 32u && faces[ch] && faces[ch]->size > 0.0f && table_of(faces[ch])) main = faces[ch];
        }
        if (!main) return tbl;
        const bool kerned = kerns(families);
        mixed = !kerned;
        for (uint32_t ch = 32; ch < 128u; ++ch) mixed |= faces[ch] != main;
        tbl.kern_scale = main->file->scale(main->em(px));
        tbl.kern_fu = table_of(main);
        if (!mixed) return tbl;
        // Only two characters of the same font have kerning; that of other fonts goes into the units of `main`.
        auto own = std::make_shared<std::vector<int16_t>>(96u * 96u, 0);
        for (uint32_t l = 32; l < 128u; ++l) {
            const auto* kern = table_of(faces[l]).get();
            if (!kern) continue;
            const float k = faces[l]->file->scale(faces[l]->em(px)) / tbl.kern_scale;
            for (uint32_t r = 32; r < 128u; ++r) {
                const size_t at = (l - 32u) * 96u + (r - 32u);
                if (faces[l] != faces[r]) continue;
                (*own)[at] = (*kern)[at] == kMayJoin ? kMayJoin : !kerned ? int16_t{0} : static_cast<int16_t>(std::lround(std::clamp((*kern)[at] * k, -32767.0f, 32767.0f)));
            }
        }
        tbl.kern_fu = std::move(own);
        return tbl;
    }

    // Asks for the fonts of characters whose font is not loaded.
    void want_ascii_locked(AsciiMetricsTable& tbl, std::string_view text, FontFamily fam, float size_px, int weight, bool italic,
                           const FontFamilyList* families) {
        if (!tbl.pending_count) return;
        for (const char c : text) {
            const uint8_t ch = static_cast<uint8_t>(c);
            if (tbl.usable(ch) || ch >= 128u) continue;
            resolve_locked(ch, fam, families, weight, italic, to_px(size_px), true);
            tbl.pending[ch] = false;
            --tbl.pending_count;
        }
    }

    CharTable& get_char_table_locked(FontFamily fam, float size_px, int weight, bool italic, const FontFamilyList* families) {
        if (char_count > 65536u) {
            char_tables.clear();
            char_count = 0;
        }
        const uint64_t sig = stack_sig_locked(fam, families);
        const auto [it, fresh] = char_tables.try_emplace({sig, make_face_px(fam, to_px(size_px), weight, italic, sig)});
        char_count += fresh;
        return it->second;
    }

    // Font and advance, without drawing the glyph. Kept once all fonts that come first are loaded.
    CharMetrics char_locked(CharTable& table, uint32_t cp, FontFamily fam, float size_px, int weight, bool italic, const FontFamilyList* families) {
        if (const auto it = table.find(cp); it != table.end()) return it->second;
        const int px = to_px(size_px);
        const Resolved r = resolve_locked(cp, fam, families, weight, italic, px, true);
        CharMetrics m;
        if (r.face) m.face = *r.face;
        m.gid = r.gid;
        m.advance = default_ignorable(cp) ? 0.0f : m.face ? face_advance(*m.face, r.gid, px) : fallback_advance(size_px);
        if (!r.pending && table.emplace(cp, m).second) ++char_count;
        return m;
    }

    static float pair_kerning(const CharMetrics& l, const CharMetrics& r, int px) {
        if (!l.gid || !r.gid || l.face != r.face || (l.face->kern->table.empty() && !l.face->kern->gpos)) return 0.0f;
        const Face& face = *l.face;
        const int32_t v = face.kern->gpos ? face.file->kerning(l.gid, r.gid) : face.kern->table.lookup(l.gid, r.gid);
        return static_cast<float>(v) * face.file->scale(face.em(px));
    }

    float kerning_locked(uint32_t left_cp, uint32_t right_cp, FontFamily fam,
                         float size_px, int weight, bool italic,
                         const FontFamilyList* families) {
        if (left_cp == 0 || right_cp == 0 || !kerns(families)) return 0.0f;
        if (left_cp < 128u && right_cp < 128u) {
            const auto& tbl = get_ascii_table_locked(fam, size_px, weight, italic, families);
            if (!tbl.may_join(static_cast<uint8_t>(left_cp), static_cast<uint8_t>(right_cp))) return tbl.kerning(left_cp, right_cp);
        }
        CharTable& table = get_char_table_locked(fam, size_px, weight, italic, families);
        const CharMetrics l = char_locked(table, left_cp, fam, size_px, weight, italic, families);
        return pair_kerning(l, char_locked(table, right_cp, fam, size_px, weight, italic, families), to_px(size_px));
    }

    std::vector<ShapedGlyph> shape_locked(std::string_view text, FontFamily fam, float size_px, int weight, bool italic,
                                          const FontFamilyList* families, TextFlow flow) {
        const TextDirection way = flow.direction;
        std::vector<ShapedGlyph> out;
        if (flow.fast()) {
            auto& tbl = get_ascii_table_locked(fam, size_px, weight, italic, families);
            want_ascii_locked(tbl, text, fam, size_px, weight, italic, families);
            if (ascii_layout(tbl, text, out)) return out;
        }
        float pen = 0.0f;
        std::vector<TextItem> items;
        const auto part = [&](size_t from, size_t to, bool right) {
            read_locked(text, from, to, right, items, [&](uint32_t cp) {
                if (!families || families->caps == FontCaps::Normal) return false;
                const Resolved r = resolve_locked(cp, fam, families, weight, italic, to_px(size_px), true);
                const CapsPlan::Shrink shrink = r.face && *r.face ? plan_locked(*(*r.face)->file, *families).shrink : CapsPlan::Shrink::None;
                return shrink == CapsPlan::Shrink::Small || shrink == CapsPlan::Shrink::Both;
            });
            if (needs_rules(items)) place_by_rules_locked(text, flow, from, to, items, fam, size_px, weight, italic, families, pen, out);
            else place_locked(items, fam, size_px, weight, italic, families, pen, out);
        };
        if (way == TextDirection::Ltr || way == TextDirection::Rtl) part(0, text.size(), way == TextDirection::Rtl);
        else if (way != TextDirection::FromRight && utf8::data::all_left(text.data(), text.size())) part(0, text.size(), false);
        else utf8::Paragraph(text, way == TextDirection::Auto ? utf8::Direction::Auto : way == TextDirection::FromRight ? utf8::Direction::Right : utf8::Direction::Left)
                 .line(0, text.size(), [&](const utf8::Paragraph::Run& r) { part(r.from, r.to, r.right()); });
        return out;
    }

    // Joined letters, marks, and text from right to left
    static bool needs_rules(const std::vector<TextItem>& items) {
        return std::any_of(items.begin(), items.end(), [](const TextItem& t) {
            return t.right || (t.cp >= 0x300u && t.cp < kFirstSequence && !default_ignorable(t.cp) && (utf8::is_mark(t.cp) || utf8::joining(t.cp) != utf8::Join::U));
        });
    }

    // For text[from, to), which has one direction
    void place_by_rules_locked(std::string_view text, TextFlow flow, size_t from, size_t to, const std::vector<TextItem>& items, FontFamily fam, float size_px,
                               int weight, bool italic, const FontFamilyList* families, float& pen_x, std::vector<ShapedGlyph>& out) {
        if (items.empty()) return;
        const bool right = items[0].right;
        std::vector<utf8::JoinedForm> forms(items.size());
        if (std::any_of(items.begin(), items.end(), [](const TextItem& t) { return t.cp >= 0x600u && t.cp < kFirstSequence && utf8::joining(t.cp) != utf8::Join::U; })) {
            constexpr std::string_view joiner = "\u200D"; // stands for the letter beyond the end
            std::string around;
            if (flow.joins_before) around += joiner;
            const size_t before = around.size();
            if (flow.joins_before || flow.joins_after) around += text;
            if (flow.joins_after) around += joiner;
            const std::string_view whole = around.empty() ? text : std::string_view(around);
            size_t i = 0;
            utf8::joined_forms(whole.data(), whole.size(), from + before, to + before, [&](size_t at, uint32_t, utf8::JoinedForm form) {
                while (i < items.size() && items[i].at + before < at) ++i;
                if (i < items.size() && items[i].at + before == at) forms[i] = form;
            });
        }

        struct Laid {
            ShapedGlyph glyph;
            CharMetrics m;
            bool mark = false;
        };
        std::vector<Laid> laid; // in the order of the text
        CharTable& table = get_char_table_locked(fam, size_px, weight, italic, families);
        const int px = to_px(size_px);
        const auto metrics = [&](uint32_t cp) { return char_locked(table, cp, fam, size_px, weight, italic, families); };
        FaceRef face;
        std::vector<RunCharacter> run;
        std::vector<uint32_t> places;
        std::vector<RunGlyph> glyphs;
        const auto flush = [&](utf8::Script script) {
            if (!run.empty()) {
                const FontFile& file = *face->file;
                const float scale = file.scale(face->em(px));
                shaper.shape(file, {script, right, !families || families->ligatures, kerns(families)}, run, glyphs);
                for (const RunGlyph& g : glyphs) {
                    const RunCharacter& c = run[g.from];
                    uint32_t code = c.cp;
                    CharMetrics m = metrics(code);
                    if (m.face != face || m.gid != g.gid) {
                        Sequence seq{{}, g.gid, file.identity()};
                        if (m.face != face) seq.characters.push_back(run[0].cp); // which leads to the font
                        seq.characters.push_back(c.cp);
                        code = number_of(std::move(seq));
                        m = metrics(code);
                    }
                    const bool mark = g.kind == 3;
                    const float advance = mark ? 0.0f : m.advance + static_cast<float>(g.advance - glyph_units(file, g.gid)) * scale;
                    laid.push_back({{code, 0.0f, advance, static_cast<float>(g.x) * scale, static_cast<float>(g.y) * scale, places[g.from], right}, std::move(m), mark});
                }
            }
            run.clear();
            places.clear();
            face = nullptr;
        };
        size_t i = 0;
        utf8::script_runs(text.data() + from, to - from, [&](size_t, size_t end, utf8::Script script) {
            for (; i < items.size() && items[i].at < from + end; ++i) {
                const uint32_t cp = right && items[i].cp < kFirstSequence ? utf8::mirrored(items[i].cp) : items[i].cp;
                if (face && cp < kFirstSequence) {
                    const bool hidden = default_ignorable(cp);
                    const uint32_t gid = hidden || utf8::is_mark(cp) ? face->file->glyph_index(cp) : 0;
                    if (gid || hidden) { // in the font of the letter before
                        run.push_back({cp, gid, forms[i]});
                        places.push_back(items[i].at);
                        continue;
                    }
                }
                CharMetrics m = metrics(cp);
                if (cp >= kFirstSequence || !m.face || !m.gid) {
                    flush(script);
                    laid.push_back({{cp, 0.0f, m.advance, 0.0f, 0.0f, items[i].at, right}, std::move(m), false});
                    continue;
                }
                if (m.face != face) {
                    flush(script);
                    face = m.face;
                }
                run.push_back({cp, m.gid, forms[i]});
                places.push_back(items[i].at);
            }
            flush(script);
        });

        if (right) std::reverse(laid.begin(), laid.end());
        const Laid* prev = nullptr;
        for (const Laid& l : laid) { // fonts without GPOS have pairs from left to right
            if (!l.mark) {
                if (prev && kerns(families) && l.m.face && !l.m.face->kern->gpos) pen_x += pair_kerning(prev->m, l.m, px);
                prev = &l;
            }
            out.push_back(l.glyph);
            out.back().x = pen_x;
            pen_x += l.glyph.advance;
        }
    }

    void place_locked(std::vector<TextItem>& items, FontFamily fam, float size_px, int weight, bool italic,
                      const FontFamilyList* families, float& pen_x, std::vector<ShapedGlyph>& out) {
        if (joins(families)) join_ligatures_locked(items, fam, size_px, weight, italic, families);
        const auto& ascii = get_ascii_table_locked(fam, size_px, weight, italic, families);
        CharTable& table = get_char_table_locked(fam, size_px, weight, italic, families);
        const int px = to_px(size_px);
        uint32_t prev_cp = 0;
        CharMetrics prev;
        for (const TextItem& item : items) {
            CharMetrics m = char_locked(table, item.cp, fam, size_px, weight, italic, families);
            if (prev_cp && prev_cp < 128u && item.cp < 128u && !ascii.may_join(static_cast<uint8_t>(prev_cp), static_cast<uint8_t>(item.cp))) pen_x += ascii.kerning(prev_cp, item.cp);
            else if (prev_cp && kerns(families)) pen_x += pair_kerning(prev, m, px);
            out.push_back({item.cp, pen_x, m.advance, 0.0f, 0.0f, item.at, item.right});
            pen_x += m.advance;
            prev_cp = item.cp;
            prev = std::move(m);
        }
    }

    // False if the text has other characters or ligatures, or needs a font that is not loaded.
    static bool ascii_layout(const AsciiMetricsTable& tbl, std::string_view text, std::vector<ShapedGlyph>& out) {
        for (size_t i = 0; i < text.size(); ++i) {
            const uint8_t ch = static_cast<uint8_t>(text[i]);
            if (!tbl.usable(ch) || (i && tbl.may_join(static_cast<uint8_t>(text[i - 1]), ch))) return false;
        }
        out.reserve(text.size());
        float pen_x = 0.0f;
        uint8_t prev = 0;
        for (const char c : text) {
            const uint8_t ch = static_cast<uint8_t>(c);
            pen_x += tbl.kerning(prev, ch);
            out.push_back({ch, pen_x, tbl.advance[ch], 0.0f, 0.0f, static_cast<uint32_t>(out.size()), false});
            pen_x += tbl.advance[ch];
            prev = ch;
        }
        return true;
    }

    // Width of the usable characters at the start, `end` is set behind them.
    static float ascii_width(const AsciiMetricsTable& tbl, std::string_view text, size_t& end) {
        float w = 0.0f;
        uint8_t prev = 0;
        for (end = 0; end < text.size(); ++end) {
            const uint8_t ch = static_cast<uint8_t>(text[end]);
            if (!tbl.usable(ch) || tbl.may_join(prev, ch)) break;
            w += tbl.kerning(prev, ch) + tbl.advance[ch];
            prev = ch;
        }
        return w;
    }

    void bump_families(const std::unordered_set<const WebFace*>& changed) {
        for (auto& [scope, set] : web_families) for (auto& [name, fam] : set)
            if (std::any_of(fam.faces.begin(), fam.faces.end(), [&](const WebFaceRef& f) { return changed.count(f.get()) != 0; })) ++fam.version;
        families_changed();
    }

    // A face of this page, or with false of another one, waits for its request
    bool is_wanted(uint32_t page, bool of_page) const {
        for (const auto& [scope, set] : web_families) if ((page_of(scope) == page) == of_page) for (const auto& [name, fam] : set)
            for (const auto& f : fam.faces) if (f->state == WebFace::State::Wanted) return true;
        return false;
    }

    // What is loaded from there already
    std::shared_ptr<const PreparedFont> file_of(const std::string& url) const {
        for (const auto& [scope, set] : web_families) for (const auto& [name, fam] : set)
            for (const auto& f : fam.faces) if (f->declared && f->font && f->decl.urls[f->next_url] == url) return f->font;
        return nullptr;
    }

    WebFaceRef add_declared(const FontFaceDecl& d) {
        auto face = std::make_shared<WebFace>();
        face->decl = d;
        face->declared = true;
        auto& fam = web_families[d.scope][d.family];
        if (!fam.id) fam.id = next_family_id++;
        else ++fam.version;
        fam.faces.push_back(face);
        return face;
    }

    WebFace* find_declared(const FontFaceDecl& d) const {
        const auto of = web_families.find(d.scope);
        if (of == web_families.end()) return nullptr;
        const auto fam = of->second.find(d.family);
        if (fam == of->second.end()) return nullptr;
        for (const auto& f : fam->second.faces) if (f->declared && f->decl == d) return f.get();
        return nullptr;
    }

    void set_font(const WebFaceRef& face, std::shared_ptr<const PreparedFont> font) {
        face->font = std::move(font);
        face->state = WebFace::State::Loaded;
        web_font_count.fetch_add(1u, std::memory_order_relaxed);
        if (face->font->has_latin) return;
        icon_faces.push_back(face);
        drop_private_use_glyphs();
    }

    // Icon fonts are not part of the signature.
    void drop_private_use_glyphs() {
        for (auto it = cache.begin(); it != cache.end();) it = it->first.cp >= 0xE000u ? cache.erase(it) : std::next(it);
        char_tables.clear();
        char_count = 0;
    }
};

FontEngine::FontEngine() : _impl(std::make_unique<Impl>(_wanted)) {}
FontEngine::~FontEngine() = default;

FontMetrics FontEngine::metrics(FontFamily fam, float size_px, int weight, bool italic,
                                const FontFamilyList* families) {
    const int px = Impl::to_px(size_px);

#ifndef BRWSR_KRNL
    {
        std::shared_lock<std::shared_mutex> slk(_impl->mu);
        const uint64_t sig = _impl->stack_sig_locked(fam, families);
        const Impl::FaceSizeKey key{sig, Impl::make_face_px(fam, px, weight, italic, sig)};
        auto it = _impl->metrics_cache.find(key);
        if (it != _impl->metrics_cache.end()) return it->second;
    }
    std::unique_lock<std::shared_mutex> ulk(_impl->mu);
#endif
    const uint64_t sig = _impl->stack_sig_locked(fam, families);
    const Impl::FaceSizeKey key{sig, Impl::make_face_px(fam, px, weight, italic, sig)};
    auto it = _impl->metrics_cache.find(key);
    if (it != _impl->metrics_cache.end()) return it->second;

    FontMetrics m;
    const float fpx = Impl::em(px);
    m.ascent = fpx * 0.8f;
    m.descent = fpx * 0.2f;
    m.line_height = fpx * 1.3f;
    m.cap = fpx * 0.7f;
    m.ex = fpx * 0.5f;
    m.average = fpx * 0.5f;
    m.most = fpx;
    m.em_ascent = m.ascent;
    if (const FaceRef& face = _impl->primary_face_locked(fam, families, weight, italic, px)) {
        float gap = 0.0f;
        face->vmetrics(px, m.ascent, m.descent, gap);
        face->file->letter_heights(face->em(px), m.cap, m.ex);
        face->file->letter_widths(face->em(px), m.average, m.most);
        if (const float part = face->file->em_ascent(); part >= 0.0f) m.em_ascent = fpx * part;
        // Whole pixels, so that all lines have the same height
        m.ascent = std::round(m.ascent);
        m.descent = std::round(m.descent);
        m.line_height = m.ascent + m.descent + std::max(0.0f, std::round(gap));
    }
    m.em_descent = fpx - m.em_ascent;
    if (_impl->metrics_cache.size() >= 512u) _impl->metrics_cache.clear();
    _impl->metrics_cache.emplace(key, m);
    return m;
}

TextExtent FontEngine::extent(std::string_view text, FontFamily fam, float size_px, int weight, bool italic, const FontFamilyList* families) {
    const int px = Impl::to_px(size_px);
#ifndef BRWSR_KRNL
    // False if a character is not in the table yet
    const auto read = [&](const Impl::ExtentTable& table, TextExtent& out) {
        bool all = true;
        utf8::decode(text.data(), text.size(), [&](uint32_t cp) {
            if (cp < 128u || cp == utf8::kInvalid || !all) return;
            const uint32_t font = table.find(cp);
            all = font != Impl::ExtentTable::kUnknown;
            if (all) out.add(table.fonts[font]);
        });
        return all;
    };
    {
        std::shared_lock<std::shared_mutex> slk(_impl->mu);
        const uint64_t sig = _impl->stack_sig_locked(fam, families);
        const auto it = _impl->extent_cache.find({sig, Impl::make_face_px(fam, px, weight, italic, sig)});
        TextExtent out;
        if (it != _impl->extent_cache.end() && read(it->second, out)) return out;
    }
    std::unique_lock<std::shared_mutex> ulk(_impl->mu);
#endif
    const uint64_t sig = _impl->stack_sig_locked(fam, families);
    const Impl::FaceSizeKey key{sig, Impl::make_face_px(fam, px, weight, italic, sig)};
    if (_impl->extent_cache.size() >= 512u && !_impl->extent_cache.count(key)) _impl->extent_cache.clear();
    Impl::ExtentTable& table = _impl->extent_cache[key];
    TextExtent all;
    utf8::decode(text.data(), text.size(), [&](uint32_t cp) {
        if (cp < 128u || cp == utf8::kInvalid) return;
        if (const uint32_t font = table.find(cp); font != Impl::ExtentTable::kUnknown) return all.add(table.fonts[font]);
        TextExtent own;
        const Impl::Resolved r = _impl->resolve_locked(cp, fam, families, weight, italic, px, false);
        if (r.gid && !default_ignorable(cp)) {
            float ascent = 0.0f, descent = 0.0f, gap = 0.0f;
            (*r.face)->vmetrics(px, ascent, descent, gap);
            const float half = std::max(0.0f, std::round(gap)) * 0.5f;
            own = {std::round(ascent) + half, std::round(descent) + half};
        }
        all.add(own);
        if (r.pending) return;
        const auto known = std::find_if(table.fonts.begin(), table.fonts.end(), [&](const TextExtent& e) { return e.above == own.above && e.below == own.below; });
        const auto index = static_cast<uint32_t>(known - table.fonts.begin());
        if (known == table.fonts.end()) table.fonts.push_back(own);
        auto& page = table.pages[cp >> 8];
        if (page.empty()) page.assign(256, Impl::ExtentTable::kUnknown);
        page[cp & 255u] = index;
    });
    return all;
}

std::shared_ptr<const GlyphBitmap> FontEngine::glyph_shared(uint32_t cp, FontFamily fam,
                                                            float size_px, int weight, bool italic,
                                                            const FontFamilyList* families) {
#ifndef BRWSR_KRNL
    const int px = Impl::to_glyph_px(size_px);
    {
        std::shared_lock<std::shared_mutex> slk(_impl->mu);
        const uint64_t sig = _impl->stack_sig_locked(fam, families);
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

float FontEngine::kerning(uint32_t first_cp, uint32_t second_cp, FontFamily fam,
                          float size_px, int weight, bool italic,
                          const FontFamilyList* families, TextFlow flow) {
    const bool right = flow.direction == TextDirection::Rtl;
    const uint32_t left_cp = right ? utf8::mirrored(second_cp) : first_cp, right_cp = right ? utf8::mirrored(first_cp) : second_cp;
    if (left_cp == 0 || right_cp == 0) return 0.0f;
#ifndef BRWSR_KRNL
    if (left_cp < 128u && right_cp < 128u) {
        std::shared_lock<std::shared_mutex> slk(_impl->mu);
        const auto* tbl = _impl->find_ascii_table(fam, size_px, weight, italic, families);
        if (tbl && !tbl->may_join(static_cast<uint8_t>(left_cp), static_cast<uint8_t>(right_cp))) return tbl->kerning(left_cp, right_cp);
    }
    std::unique_lock<std::shared_mutex> ulk(_impl->mu);
#endif
    return _impl->kerning_locked(left_cp, right_cp, fam, size_px, weight, italic, families);
}

float FontEngine::measure_text(std::string_view utf8_text, FontFamily fam, float size_px, int weight, bool italic,
                               const FontFamilyList* families, TextFlow flow) {
    const size_t n = utf8_text.size();
    if (n == 0 || size_px <= 0.0f) return 0.0f;
    size_t i = 0;
#ifndef BRWSR_KRNL
    if (flow.fast()) {
        std::shared_lock<std::shared_mutex> slk(_impl->mu);
        if (const auto* tbl = _impl->find_ascii_table(fam, size_px, weight, italic, families)) {
            const float w = Impl::ascii_width(*tbl, utf8_text, i);
            if (i == n) return w;
        }
    }
    std::unique_lock<std::shared_mutex> ulk(_impl->mu);
#endif
    auto& tbl = _impl->get_ascii_table_locked(fam, size_px, weight, italic, families);
    _impl->want_ascii_locked(tbl, utf8_text, fam, size_px, weight, italic, families);
    const float w = Impl::ascii_width(tbl, utf8_text, i);
    if (i == n && flow.fast()) return w;

    const auto laid = _impl->shape_locked(utf8_text, fam, size_px, weight, italic, families, flow);
    return laid.empty() ? 0.0f : laid.back().x + laid.back().advance;
}

std::vector<ShapedGlyph> FontEngine::shape_text(std::string_view text, FontFamily fam, float size_px, int weight, bool italic,
                                                const FontFamilyList* families, TextFlow flow) {
    if (text.empty()) return {};
#ifndef BRWSR_KRNL
    if (flow.fast()) {
        std::shared_lock<std::shared_mutex> slk(_impl->mu);
        std::vector<ShapedGlyph> out;
        const auto* tbl = _impl->find_ascii_table(fam, size_px, weight, italic, families);
        if (tbl && Impl::ascii_layout(*tbl, text, out)) return out;
    }
    std::unique_lock<std::shared_mutex> ulk(_impl->mu);
#endif
    return _impl->shape_locked(text, fam, size_px, weight, italic, families, flow);
}

float space_glyphs(std::vector<ShapedGlyph>& glyphs, std::string_view text, const TextSpacing& spacing, float scale) {
    if (!spacing.any() || glyphs.empty()) return 0.0f;
    std::vector<size_t> order(glyphs.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return glyphs[a].at < glyphs[b].at; });
    // Each letter as readers see it is spaced once, also if several are one glyph
    std::vector<float> more(glyphs.size(), 0.0f);
    size_t at = 0;
    for (size_t k = 0; k < order.size(); ++k) {
        const size_t end = k + 1 < order.size() ? glyphs[order[k + 1]].at : text.size();
        size_t next = at;
        for (; next < end; next = next_grapheme(text, next));
        more[order[k]] = spacing.of(text.substr(at, next - at)) * scale;
        at = next;
    }
    float moved = 0.0f;
    for (size_t i = 0; i < glyphs.size(); ++i) {
        glyphs[i].x += moved;
        moved += more[i];
    }
    return moved;
}

struct FontEngine::Cluster {
    size_t from = 0, to = 0;
    float left = 0.0f, right = 0.0f;
    bool rtl = false;
};

std::vector<FontEngine::Cluster> FontEngine::clusters(std::string_view text, const TextFont& font) {
    std::vector<Cluster> out;
    auto glyphs = shape_text(text, font.family, font.size_px, font.weight, font.italic, font.families, font.flow);
    if (glyphs.empty()) return out;
    const float end = glyphs.back().x + glyphs.back().advance + (font.spacing.any() ? font.spacing.of(text) : 0.0f);
    space_glyphs(glyphs, text, font.spacing);
    struct Part { size_t at; float left, right; bool rtl; };
    std::vector<Part> parts;
    for (size_t i = 0; i < glyphs.size(); ++i) {
        const float right = i + 1 < glyphs.size() ? glyphs[i + 1].x : end;
        if (right > glyphs[i].x) parts.push_back({glyphs[i].at, glyphs[i].x, right, glyphs[i].rtl});
    }
    std::stable_sort(parts.begin(), parts.end(), [](const Part& a, const Part& b) { return a.at < b.at; });
    size_t k = 0, first = 0; // `first`: the cluster whose glyphs the following ones share
    const auto share = [&] {
        const size_t n = out.size() - first;
        if (n < 2) return;
        const Cluster all = out[first];
        const float w = (all.right - all.left) / static_cast<float>(n);
        for (size_t i = 0; i < n; ++i) {
            Cluster& c = out[first + i];
            c.rtl = all.rtl;
            c.left = all.left + w * static_cast<float>(all.rtl ? n - 1 - i : i);
            c.right = c.left + w;
        }
    };
    for (size_t at = 0; at < text.size();) {
        Cluster c{at, next_grapheme(text, at)};
        if (k < parts.size() && parts[k].at < c.to) {
            share();
            first = out.size();
            c.left = parts[k].left, c.right = parts[k].right, c.rtl = parts[k].rtl;
            for (; k < parts.size() && parts[k].at < c.to; ++k) c.left = std::min(c.left, parts[k].left), c.right = std::max(c.right, parts[k].right);
        }
        at = c.to;
        out.push_back(c);
    }
    share();
    return out;
}

float FontEngine::text_x(std::string_view text, size_t byte, const TextFont& font) {
    const auto all = clusters(text, font);
    for (const Cluster& c : all) if (byte < c.to) return c.rtl ? c.right : c.left;
    return all.empty() ? 0.0f : all.back().rtl ? all.back().left : all.back().right;
}

size_t FontEngine::text_at(std::string_view text, float x, const TextFont& font, bool letter) {
    const Cluster* best = nullptr;
    float away = 0.0f;
    const auto all = clusters(text, font);
    for (const Cluster& c : all) {
        const float d = std::max({0.0f, c.left - x, x - c.right});
        if (!best || d < away) best = &c, away = d;
    }
    if (!best) return 0;
    return letter || (x < (best->left + best->right) * 0.5f) != best->rtl ? best->from : best->to;
}

std::vector<std::pair<float, float>> FontEngine::text_parts(std::string_view text, size_t from, size_t to, const TextFont& font) {
    std::vector<std::pair<float, float>> out, all;
    for (const Cluster& c : clusters(text, font)) if (c.to > from && c.from < to && c.right > c.left) all.emplace_back(c.left, c.right);
    std::sort(all.begin(), all.end());
    for (const auto& [l, r] : all) {
        if (!out.empty() && l <= out.back().second + 0.01f) out.back().second = std::max(out.back().second, r);
        else out.emplace_back(l, r);
    }
    return out;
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
        std::copy_n(tbl.advance, 128, out.advance);
        out.space_w = tbl.advance[' '];
        out.fast_kern = tbl.kern_fu && !tbl.pending_count;
        out.has_kern = tbl.kern_fu || tbl.pending_count;
        out.kern_scale = tbl.kern_scale;
        out.ascii_kern_fu = tbl.kern_fu;
    };
#ifndef BRWSR_KRNL
    {
        std::shared_lock<std::shared_mutex> slk(_impl->mu);
        if (const auto* tbl = _impl->find_ascii_table(fam, size_px, weight, italic, families)) return copy_out(*tbl);
    }
    std::unique_lock<std::shared_mutex> ulk(_impl->mu);
#endif
    copy_out(_impl->get_ascii_table_locked(fam, size_px, weight, italic, families));
}

void FontEngine::prewarm_glyphs(const std::vector<PrewarmGlyphReq>& reqs) {
    if (reqs.empty()) return;
    auto key_of = [&](const PrewarmGlyphReq& r) {
        const uint64_t sig = _impl->stack_sig_locked(r.family, r.families.get());
        return Impl::GlyphCacheKey{sig, r.codepoint, Impl::make_face_px(r.family, Impl::to_glyph_px(r.size_px), r.weight, r.italic, sig)};
    };
    std::vector<const PrewarmGlyphReq*> missing;
    {
#ifndef BRWSR_KRNL
        std::shared_lock<std::shared_mutex> slk(_impl->mu);
#endif
        for (const auto& r : reqs) if (_impl->cache.find(key_of(r)) == _impl->cache.end()) missing.push_back(&r);
    }
    if (missing.empty()) return;

#if !defined(BRWSR_HAS_FREETYPE) && !defined(BRWSR_KRNL)
    if (missing.size() >= 8u) {
        struct Job {
            Impl::GlyphCacheKey key;
            FaceRef face; // keeps the font while the lock is open
            uint32_t gid = 0;
            std::shared_ptr<GlyphBitmap> out;
        };
        std::vector<Job> jobs(missing.size());
        {
            std::unique_lock<std::shared_mutex> ulk(_impl->mu);
            for (size_t i = 0; i < missing.size(); ++i) {
                const PrewarmGlyphReq& m = *missing[i];
                const auto r = _impl->resolve_locked(m.codepoint, m.family, m.families.get(), m.weight, m.italic, Impl::to_glyph_px(m.size_px), true);
                jobs[i] = {key_of(m), r.face ? *r.face : nullptr, r.gid, std::make_shared<GlyphBitmap>()};
            }
        }
        global_thread_pool().parallel_for(jobs.size(), [&](size_t i) {
            const PrewarmGlyphReq& m = *missing[i];
            if (default_ignorable(m.codepoint)) return;
            if (jobs[i].face) Impl::draw_glyph(*jobs[i].face, jobs[i].gid, Impl::to_glyph_px(m.size_px), *jobs[i].out);
            else *jobs[i].out = rasterize_fallback(m.codepoint, m.size_px, m.weight >= 600);
        });
        std::unique_lock<std::shared_mutex> ulk(_impl->mu);
        for (auto& j : jobs) _impl->store_glyph_locked(j.key, std::move(j.out));
        _impl->evict_lru_if_needed();
        return;
    }
#endif

#ifndef BRWSR_KRNL
    std::unique_lock<std::shared_mutex> ulk(_impl->mu);
#endif
    for (const PrewarmGlyphReq* m : missing) {
        (void)_impl->get_glyph_locked(m->codepoint, m->family, m->size_px, m->weight, m->italic, m->families.get());
    }
}

std::shared_ptr<const PreparedFont> FontEngine::prepare_font(const uint8_t* data, size_t len) {
    if (!data || len < 16) return nullptr;
    std::vector<uint8_t> sfnt;
    if (std::memcmp(data, "wOF2", 4) == 0) {
        if (!woff2_decode(data, len, sfnt)) return nullptr;
    } else if (std::memcmp(data, "wOFF", 4) == 0) {
        if (!unpack_woff1(data, len, sfnt)) return nullptr;
    } else {
        sfnt.assign(data, data + len);
    }
    return make_prepared(std::move(sfnt));
}

bool FontEngine::declare_fonts(std::vector<FontFaceDecl> decls, uint32_t page) {
#ifndef BRWSR_KRNL
    std::unique_lock<std::shared_mutex> lk(_impl->mu);
#endif
    auto& declared = _impl->declared[page];
    if (decls == declared) return false;
    using WebFace = Impl::WebFace;
    // Files that are there are kept, and how far each rule was
    std::unordered_map<std::string, std::shared_ptr<const PreparedFont>> have;
    std::unordered_map<std::string, std::vector<Impl::WebFaceRef>> known; // by family
    for (auto& [scope, set] : _impl->web_families) if (page_of(scope) == page) for (auto it = set.begin(); it != set.end();) {
        auto& faces = it->second.faces;
        for (const auto& f : faces) {
            if (!f->declared) continue;
            if (f->font) have.emplace(f->decl.urls[f->next_url], f->font);
            if (f->state != WebFace::State::Idle || f->next_url) known[it->first].push_back(f);
        }
        const auto end = std::remove_if(faces.begin(), faces.end(), [](const auto& f) { return f->declared; });
        if (end != faces.end()) ++it->second.version;
        faces.erase(end, faces.end());
        it = faces.empty() ? set.erase(it) : std::next(it);
    }
    auto& icons = _impl->icon_faces;
    icons.erase(std::remove_if(icons.begin(), icons.end(), [&](const auto& f) { return f->declared && page_of(f->decl.scope) == page; }), icons.end());
    _impl->drop_private_use_glyphs();
    for (const FontFaceDecl& d : decls) {
        if (d.family.empty() || d.urls.empty()) continue;
        const auto face = _impl->add_declared(d);
        if (const auto it = have.find(d.urls.front()); it != have.end()) { _impl->set_font(face, it->second); continue; }
        const auto of = known.find(d.family);
        if (of == known.end()) continue;
        const auto old = std::find_if(of->second.begin(), of->second.end(), [&](const auto& f) { return f->decl == d; });
        if (old == of->second.end()) continue;
        face->next_url = (*old)->next_url;
        if ((*old)->font) _impl->set_font(face, (*old)->font);
        else face->state = (*old)->state;
    }
    declared = std::move(decls);
    _impl->families_changed();
    return true;
}

void FontEngine::add_font(const FontFaceDecl& d) {
#ifndef BRWSR_KRNL
    std::unique_lock<std::shared_mutex> lk(_impl->mu);
#endif
    if (d.family.empty() || d.urls.empty()) return;
    auto font = is_local_font(d.urls.front()) ? nullptr : _impl->file_of(d.urls.front()); // another rule may have it
    const auto face = _impl->add_declared(d);
    if (font) _impl->set_font(face, std::move(font));
    _impl->declared[page_of(d.scope)].push_back(d);
    _impl->families_changed();
}

void FontEngine::forget_page(uint32_t page) {
    cancel_font_loads(page);
    declare_fonts({}, page);
#ifndef BRWSR_KRNL
    std::unique_lock<std::shared_mutex> lk(_impl->mu);
#endif
    _impl->declared.erase(page);
    auto& all = _impl->web_families;
    for (auto it = all.begin(); it != all.end();) it = page_of(it->first) == page && it->second.empty() ? all.erase(it) : std::next(it);
}

FontLoad FontEngine::font_load(const FontFaceDecl& d) const {
#ifndef BRWSR_KRNL
    std::shared_lock<std::shared_mutex> lk(_impl->mu);
#endif
    const Impl::WebFace* f = _impl->find_declared(d);
    if (!f || f->state == Impl::WebFace::State::Idle) return FontLoad::Unloaded;
    return f->state == Impl::WebFace::State::Loaded ? FontLoad::Loaded : f->state == Impl::WebFace::State::Failed ? FontLoad::Failed : FontLoad::Loading;
}

void FontEngine::want_font(const FontFaceDecl& d) {
#ifndef BRWSR_KRNL
    std::unique_lock<std::shared_mutex> lk(_impl->mu);
#endif
    Impl::WebFace* f = _impl->find_declared(d);
    if (!f || f->state != Impl::WebFace::State::Idle || Impl::open_local(*f) || f->state == Impl::WebFace::State::Failed) return;
    f->state = Impl::WebFace::State::Wanted;
    _wanted.store(true, std::memory_order_relaxed);
}

bool FontEngine::loading_fonts(uint64_t scope) const {
#ifndef BRWSR_KRNL
    std::shared_lock<std::shared_mutex> lk(_impl->mu);
#endif
    const auto of = _impl->web_families.find(scope);
    if (of == _impl->web_families.end()) return false;
    for (const auto& [name, fam] : of->second)
        for (const auto& f : fam.faces)
            if ((f->state == Impl::WebFace::State::Wanted || f->state == Impl::WebFace::State::Loading)) return true;
    return false;
}

std::vector<FontFaceDecl> FontEngine::fonts_for(std::string_view text, int weight, bool italic, const FontFamilyList& families) const {
#ifndef BRWSR_KRNL
    std::shared_lock<std::shared_mutex> lk(_impl->mu);
#endif
    std::vector<FontFaceDecl> out;
    std::vector<uint32_t> cps;
    utf8::decode(text.data(), text.size(), [&](uint32_t cp) { cps.push_back(cp == utf8::kInvalid ? utf8::kReplacement : cp); });
    for (const auto& name : families.names) {
        const auto* fam = _impl->web_family(name, &families);
        const Impl::WebFace* style = fam ? Impl::match_style(*fam, weight, italic, &families) : nullptr;
        if (!style) continue;
        for (const auto& f : fam->faces)
            if (f->declared && f->same_style(*style) && std::any_of(cps.begin(), cps.end(), [&](uint32_t cp) { return f->in_range(cp); })) out.push_back(f->decl);
    }
    return out;
}

bool FontEngine::wants_fonts(uint32_t page) const {
    if (!_wanted.load(std::memory_order_relaxed)) return false;
#ifndef BRWSR_KRNL
    std::shared_lock<std::shared_mutex> lk(_impl->mu);
#endif
    return _impl->is_wanted(page, true);
}

std::vector<std::string> FontEngine::take_wanted_fonts(uint32_t page) {
    std::vector<std::string> urls;
    if (!_wanted.load(std::memory_order_relaxed)) return urls;
#ifndef BRWSR_KRNL
    std::unique_lock<std::shared_mutex> lk(_impl->mu);
#endif
    for (const auto& [scope, set] : _impl->web_families) if (page_of(scope) == page) for (const auto& [name, fam] : set) {
        for (const auto& f : fam.faces) {
            if (f->state != Impl::WebFace::State::Wanted) continue;
            f->state = Impl::WebFace::State::Loading;
            if (_impl->loading.insert(f->decl.urls[f->next_url]).second) urls.push_back(f->decl.urls[f->next_url]);
        }
    }
    _wanted.store(_impl->is_wanted(page, false), std::memory_order_relaxed);
    return urls;
}

void FontEngine::finish_font(const std::string& url, std::shared_ptr<const PreparedFont> font) {
#ifndef BRWSR_KRNL
    std::unique_lock<std::shared_mutex> lk(_impl->mu);
#endif
    using State = Impl::WebFace::State;
    _impl->loading.erase(url);
    std::unordered_set<const Impl::WebFace*> changed;
    for (const auto& [scope, set] : _impl->web_families) for (const auto& [name, fam] : set) {
        for (const auto& f : fam.faces) {
            if (!f->declared || f->state == State::Loaded || f->state == State::Failed || f->decl.urls[f->next_url] != url) continue;
            if (font) _impl->set_font(f, font);
            else if (++f->next_url; Impl::open_local(*f) || f->state == State::Failed) {}
            else if (auto known = _impl->file_of(f->decl.urls[f->next_url])) _impl->set_font(f, std::move(known));
            else if (f->state != State::Idle) { f->state = State::Wanted; _wanted.store(true, std::memory_order_relaxed); }
            changed.insert(f.get());
        }
    }
    if (!changed.empty()) _impl->bump_families(changed);
}

void FontEngine::cancel_font_loads(uint32_t page) {
#ifndef BRWSR_KRNL
    std::unique_lock<std::shared_mutex> lk(_impl->mu);
#endif
    using State = Impl::WebFace::State;
    std::unordered_set<const Impl::WebFace*> idle;
    for (const auto& [scope, set] : _impl->web_families) if (page_of(scope) == page) for (const auto& [name, fam] : set)
        for (const auto& f : fam.faces)
            if (f->state == State::Wanted || f->state == State::Loading) {
                _impl->loading.erase(f->decl.urls[f->next_url]);
                f->state = State::Idle;
                idle.insert(f.get());
            }
    if (!idle.empty()) _impl->bump_families(idle);
    _wanted.store(_impl->is_wanted(page, false), std::memory_order_relaxed);
}

bool FontEngine::load_font_memory(std::string_view family_name, const uint8_t* data, size_t len,
                                  int weight, bool italic) {
    auto face = std::make_shared<Impl::WebFace>();
    face->decl.family = normalize_font_family_name(family_name);
    face->decl.weight_min = face->decl.weight_max = static_cast<float>(std::clamp(weight, 1, 1000));
    face->decl.italic = italic;
    face->decl.upright = !italic;
    if (face->decl.family.empty()) return false;
    const auto font = prepare_font(data, len);
    if (!font) return false;
#ifndef BRWSR_KRNL
    std::unique_lock<std::shared_mutex> lk(_impl->mu);
#endif
    auto& fam = _impl->web_families[face->decl.scope][face->decl.family];
    if (!fam.id) fam.id = _impl->next_family_id++;
    // A second one of the same style replaces the first
    const auto same = std::find_if(fam.faces.begin(), fam.faces.end(), [&](const auto& f) { return !f->declared && f->same_style(*face); });
    if (same != fam.faces.end()) *same = face;
    else fam.faces.push_back(face);
    _impl->set_font(face, font);
    _impl->bump_families({face.get()});
    return true;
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
    const Impl::WebFamily* family = _impl->web_family(key, nullptr);
    return family && family->loaded();
}

uint64_t FontEngine::state() const {
#ifndef BRWSR_KRNL
    std::shared_lock<std::shared_mutex> slk(_impl->mu);
#endif
    return _impl->state;
}

uint64_t FontEngine::font_cache_key(FontFamily fam, int weight, bool italic,
                                    const FontFamilyList* families) const {
#ifndef BRWSR_KRNL
    std::shared_lock<std::shared_mutex> slk(_impl->mu);
#endif
    const uint64_t sig = _impl->stack_sig_locked(fam, families);
    const uint32_t w = (sig == 0)
        ? static_cast<uint32_t>(Impl::system_weight(weight))
        : static_cast<uint32_t>(std::clamp(weight, 1, 1000));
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
