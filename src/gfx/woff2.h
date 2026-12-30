// Native W3C WOFF File Format 2.0 decoder (big-endian safe, zero external deps, Linux & krnl)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "abi/endian.h"
#include "net/brotli.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace brwsr {
namespace woff2_detail {

constexpr uint32_t make_tag(char a, char b, char c, char d) {
    return (static_cast<uint32_t>(static_cast<uint8_t>(a)) << 24) |
           (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 8) |
           static_cast<uint32_t>(static_cast<uint8_t>(d));
}

constexpr uint32_t kTagGlyf = make_tag('g', 'l', 'y', 'f');
constexpr uint32_t kTagLoca = make_tag('l', 'o', 'c', 'a');
constexpr uint32_t kTagHmtx = make_tag('h', 'm', 't', 'x');
constexpr uint32_t kTagHead = make_tag('h', 'e', 'a', 'd');
constexpr uint32_t kTagHhea = make_tag('h', 'h', 'e', 'a');
constexpr uint32_t kTagMaxp = make_tag('m', 'a', 'x', 'p');

// W3C WOFF2 §5 Table 1: 63 known OpenType table tags
inline constexpr uint32_t kKnownTags[63] = {
    make_tag('c','m','a','p'), make_tag('h','e','a','d'), make_tag('h','h','e','a'),
    make_tag('h','m','t','x'), make_tag('m','a','x','p'), make_tag('n','a','m','e'),
    make_tag('O','S','/','2'), make_tag('p','o','s','t'), make_tag('c','v','t',' '),
    make_tag('f','p','g','m'), make_tag('g','l','y','f'), make_tag('l','o','c','a'),
    make_tag('p','r','e','p'), make_tag('C','F','F',' '), make_tag('V','O','R','G'),
    make_tag('E','B','D','T'), make_tag('E','B','L','C'), make_tag('g','a','s','p'),
    make_tag('h','d','m','x'), make_tag('k','e','r','n'), make_tag('L','T','S','H'),
    make_tag('P','C','L','T'), make_tag('V','D','M','X'), make_tag('v','h','e','a'),
    make_tag('v','m','t','x'), make_tag('B','A','S','E'), make_tag('G','D','E','F'),
    make_tag('G','P','O','S'), make_tag('G','S','U','B'), make_tag('E','B','S','C'),
    make_tag('J','S','T','F'), make_tag('M','A','T','H'), make_tag('C','B','D','T'),
    make_tag('C','B','L','C'), make_tag('C','O','L','R'), make_tag('C','P','A','L'),
    make_tag('S','V','G',' '), make_tag('s','b','i','x'), make_tag('a','c','n','t'),
    make_tag('a','v','a','r'), make_tag('b','d','a','t'), make_tag('b','l','o','c'),
    make_tag('b','s','l','n'), make_tag('c','v','a','r'), make_tag('f','d','s','c'),
    make_tag('f','e','a','t'), make_tag('f','m','t','x'), make_tag('f','v','a','r'),
    make_tag('g','v','a','r'), make_tag('h','s','t','y'), make_tag('j','u','s','t'),
    make_tag('l','c','a','r'), make_tag('m','o','r','t'), make_tag('m','o','r','x'),
    make_tag('o','p','b','d'), make_tag('p','r','o','p'), make_tag('t','r','a','k'),
    make_tag('Z','a','p','f'), make_tag('S','i','l','f'), make_tag('G','l','a','t'),
    make_tag('G','l','o','c'), make_tag('F','e','a','t'), make_tag('S','i','l','l'),
};

inline int16_t rd_be_s16(const uint8_t* p) {
    return static_cast<int16_t>(abi::rd_be16(p));
}

inline void append_be16(std::vector<uint8_t>& dst, uint16_t v) {
    dst.push_back(static_cast<uint8_t>(v >> 8));
    dst.push_back(static_cast<uint8_t>(v & 0xFFu));
}

inline void append_be32(std::vector<uint8_t>& dst, uint32_t v) {
    dst.push_back(static_cast<uint8_t>(v >> 24));
    dst.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    dst.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    dst.push_back(static_cast<uint8_t>(v & 0xFFu));
}

// WOFF2 §2.5.2 UIntBase128 decoder
inline bool read_uint_base128(const uint8_t* data, size_t len, size_t& pos, uint32_t& out) {
    uint32_t accum = 0;
    for (int i = 0; i < 5; ++i) {
        if (pos >= len) return false;
        uint8_t b = data[pos++];
        if (i == 0 && b == 0x80u) return false; // Leading zeros forbidden
        if (accum & 0xFE000000u) return false;  // uint32 overflow
        accum = (accum << 7) | static_cast<uint32_t>(b & 0x7Fu);
        if ((b & 0x80u) == 0) {
            out = accum;
            return true;
        }
    }
    return false;
}

// WOFF2 §2.5.1 255UInt16 decoder
inline bool read_255_uint16(const uint8_t* data, size_t len, size_t& pos, uint16_t& out) {
    if (pos >= len) return false;
    uint8_t code = data[pos++];
    if (code == 253) {
        if (pos + 2 > len) return false;
        out = abi::rd_be16(data + pos);
        pos += 2;
        return true;
    }
    if (code == 255) {
        if (pos >= len) return false;
        out = static_cast<uint16_t>(data[pos++] + 253u);
        return true;
    }
    if (code == 254) {
        if (pos >= len) return false;
        out = static_cast<uint16_t>(data[pos++] + 506u);
        return true;
    }
    out = code;
    return true;
}

// WOFF2 §5.2 Triplet coordinate decoding for a single point
inline bool decode_triplet(uint8_t raw_flag, const uint8_t* glyph_data, size_t glyph_len,
                           size_t& glyph_pos, bool& on_curve, int32_t& dx, int32_t& dy) {
    on_curve = ((raw_flag & 0x80u) == 0);
    uint8_t flag = static_cast<uint8_t>(raw_flag & 0x7Fu);

    if (flag < 10) {
        if (glyph_pos >= glyph_len) return false;
        int32_t b0 = glyph_data[glyph_pos++];
        int32_t mag = ((static_cast<int32_t>(flag) >> 1) << 8) + b0;
        dx = 0;
        dy = (flag & 1u) ? mag : -mag;
        return true;
    }
    if (flag < 20) {
        if (glyph_pos >= glyph_len) return false;
        int32_t b0 = glyph_data[glyph_pos++];
        int32_t idx = static_cast<int32_t>(flag) - 10;
        int32_t mag = ((idx >> 1) << 8) + b0;
        dx = (idx & 1) ? mag : -mag;
        dy = 0;
        return true;
    }
    if (flag < 84) {
        if (glyph_pos >= glyph_len) return false;
        uint8_t b0 = glyph_data[glyph_pos++];
        int32_t idx = static_cast<int32_t>(flag) - 20;
        int32_t x_base = ((idx >> 4) & 3) * 16 + 1;
        int32_t y_base = ((idx >> 2) & 3) * 16 + 1;
        int32_t x_mag = x_base + static_cast<int32_t>(b0 >> 4);
        int32_t y_mag = y_base + static_cast<int32_t>(b0 & 0x0Fu);
        dx = (idx & 1) ? x_mag : -x_mag;
        dy = (idx & 2) ? y_mag : -y_mag;
        return true;
    }
    if (flag < 120) {
        if (glyph_pos + 2 > glyph_len) return false;
        int32_t b0 = glyph_data[glyph_pos++];
        int32_t b1 = glyph_data[glyph_pos++];
        int32_t idx = static_cast<int32_t>(flag) - 84;
        int32_t q = idx >> 2;
        int32_t x_base = (q / 3) * 256 + 1;
        int32_t y_base = (q % 3) * 256 + 1;
        int32_t x_mag = x_base + b0;
        int32_t y_mag = y_base + b1;
        dx = (idx & 1) ? x_mag : -x_mag;
        dy = (idx & 2) ? y_mag : -y_mag;
        return true;
    }
    if (flag < 124) {
        if (glyph_pos + 3 > glyph_len) return false;
        uint32_t b0 = glyph_data[glyph_pos++];
        uint32_t b1 = glyph_data[glyph_pos++];
        uint32_t b2 = glyph_data[glyph_pos++];
        int32_t idx = static_cast<int32_t>(flag) - 120;
        int32_t x_mag = static_cast<int32_t>((b0 << 4) | (b1 >> 4));
        int32_t y_mag = static_cast<int32_t>(((b1 & 0x0Fu) << 8) | b2);
        dx = (idx & 1) ? x_mag : -x_mag;
        dy = (idx & 2) ? y_mag : -y_mag;
        return true;
    }
    // 124..127: 16-bit x and 16-bit y
    if (glyph_pos + 4 > glyph_len) return false;
    int32_t x_mag = static_cast<int32_t>(abi::rd_be16(glyph_data + glyph_pos));
    int32_t y_mag = static_cast<int32_t>(abi::rd_be16(glyph_data + glyph_pos + 2));
    glyph_pos += 4;
    int32_t idx = static_cast<int32_t>(flag) - 124;
    dx = (idx & 1) ? x_mag : -x_mag;
    dy = (idx & 2) ? y_mag : -y_mag;
    return true;
}

// WOFF2 §5.1 Reconstruct TrueType glyf + loca tables from transformed glyf stream
inline bool reconstruct_glyf_loca(const uint8_t* data, size_t len,
                                  std::vector<uint8_t>& out_glyf,
                                  std::vector<uint8_t>& out_loca,
                                  std::vector<int16_t>& out_xmin,
                                  uint16_t& out_index_format) {
    if (len < 36) return false;
    uint16_t option_flags = abi::rd_be16(data + 2);
    uint16_t num_glyphs = abi::rd_be16(data + 4);
    uint16_t index_format = abi::rd_be16(data + 6);
    if (index_format > 1) return false;
    out_index_format = index_format;

    uint32_t ncontour_sz = abi::rd_be32(data + 8);
    uint32_t npoints_sz  = abi::rd_be32(data + 12);
    uint32_t flag_sz     = abi::rd_be32(data + 16);
    uint32_t glyph_sz    = abi::rd_be32(data + 20);
    uint32_t comp_sz     = abi::rd_be32(data + 24);
    uint32_t bbox_sz     = abi::rd_be32(data + 28);
    uint32_t instr_sz    = abi::rd_be32(data + 32);

    const bool has_overlap = (option_flags & 1u) != 0;
    const size_t overlap_sz = has_overlap ? ((static_cast<size_t>(num_glyphs) + 7u) >> 3) : 0u;

    uint64_t off = 36;
    auto slice = [&](uint32_t sz, const uint8_t*& ptr) -> bool {
        if (off + sz > len) return false;
        ptr = data + off;
        off += sz;
        return true;
    };

    const uint8_t* ncontour_ptr = nullptr;
    const uint8_t* npoints_ptr  = nullptr;
    const uint8_t* flag_ptr     = nullptr;
    const uint8_t* glyph_ptr    = nullptr;
    const uint8_t* comp_ptr     = nullptr;
    const uint8_t* bbox_ptr     = nullptr;
    const uint8_t* instr_ptr    = nullptr;
    const uint8_t* overlap_ptr  = nullptr;

    if (!slice(ncontour_sz, ncontour_ptr) ||
        !slice(npoints_sz, npoints_ptr) ||
        !slice(flag_sz, flag_ptr) ||
        !slice(glyph_sz, glyph_ptr) ||
        !slice(comp_sz, comp_ptr) ||
        !slice(bbox_sz, bbox_ptr) ||
        !slice(instr_sz, instr_ptr))
        return false;
    if (has_overlap) {
        if (off + overlap_sz > len) return false;
        overlap_ptr = data + off;
    }

    const size_t bbox_bitmap_sz = ((static_cast<size_t>(num_glyphs) + 31u) >> 5) * 4u;
    if (bbox_bitmap_sz > bbox_sz) return false;
    const uint8_t* bbox_bitmap = bbox_ptr;
    const uint8_t* bbox_data = bbox_ptr + bbox_bitmap_sz;
    const size_t bbox_data_sz = bbox_sz - bbox_bitmap_sz;

    size_t nc_pos = 0, np_pos = 0, fl_pos = 0, gl_pos = 0, cp_pos = 0, bb_pos = 0, in_pos = 0;

    out_glyf.clear();
    out_loca.clear();
    out_xmin.assign(num_glyphs, 0);

    std::vector<uint32_t> loca_offsets;
    loca_offsets.reserve(static_cast<size_t>(num_glyphs) + 1u);

    std::vector<uint16_t> end_pts;
    std::vector<int32_t> dxs, dys;
    std::vector<uint8_t> on_curves;
    std::vector<uint8_t> tt_flags, tt_x, tt_y;

    for (uint16_t g = 0; g < num_glyphs; ++g) {
        loca_offsets.push_back(static_cast<uint32_t>(out_glyf.size()));
        if (nc_pos + 2 > ncontour_sz) return false;
        int16_t n_contours = rd_be_s16(ncontour_ptr + nc_pos);
        nc_pos += 2;

        const bool has_bbox = (bbox_bitmap[g >> 3] & (0x80u >> (g & 7))) != 0;

        if (n_contours == 0) {
            if (has_bbox) return false; // WOFF2 §5.1: empty glyphs must not have explicit bbox
            out_xmin[g] = 0;
            continue;
        }

        if (n_contours < 0) {
            // Composite glyph (n_contours == -1)
            if (n_contours != -1 || !has_bbox) return false;
            if (bb_pos + 8 > bbox_data_sz) return false;
            int16_t x_min = rd_be_s16(bbox_data + bb_pos);
            int16_t y_min = rd_be_s16(bbox_data + bb_pos + 2);
            int16_t x_max = rd_be_s16(bbox_data + bb_pos + 4);
            int16_t y_max = rd_be_s16(bbox_data + bb_pos + 6);
            bb_pos += 8;
            out_xmin[g] = x_min;

            append_be16(out_glyf, static_cast<uint16_t>(n_contours));
            append_be16(out_glyf, static_cast<uint16_t>(x_min));
            append_be16(out_glyf, static_cast<uint16_t>(y_min));
            append_be16(out_glyf, static_cast<uint16_t>(x_max));
            append_be16(out_glyf, static_cast<uint16_t>(y_max));

            bool have_instructions = false;
            for (;;) {
                if (cp_pos + 4 > comp_sz) return false;
                uint16_t flags = abi::rd_be16(comp_ptr + cp_pos);
                size_t rec_sz = 4u;
                rec_sz += (flags & 0x0001u) ? 4u : 2u; // ARG_1_AND_2_ARE_WORDS
                if (flags & 0x0008u) rec_sz += 2u;     // WE_HAVE_A_SCALE
                else if (flags & 0x0040u) rec_sz += 4u; // WE_HAVE_AN_X_AND_Y_SCALE
                else if (flags & 0x0080u) rec_sz += 8u; // WE_HAVE_A_TWO_BY_TWO
                if (cp_pos + rec_sz > comp_sz) return false;

                out_glyf.insert(out_glyf.end(), comp_ptr + cp_pos, comp_ptr + cp_pos + rec_sz);
                cp_pos += rec_sz;

                if (flags & 0x0100u) have_instructions = true; // WE_HAVE_INSTRUCTIONS
                if (!(flags & 0x0020u)) break;                 // MORE_COMPONENTS
            }

            if (have_instructions) {
                uint16_t ilen = 0;
                if (!read_255_uint16(glyph_ptr, glyph_sz, gl_pos, ilen)) return false;
                if (in_pos + ilen > instr_sz) return false;
                append_be16(out_glyf, ilen);
                out_glyf.insert(out_glyf.end(), instr_ptr + in_pos, instr_ptr + in_pos + ilen);
                in_pos += ilen;
            }
            while (out_glyf.size() & 3u) out_glyf.push_back(0);
            continue;
        }

        // Simple glyph (n_contours > 0)
        end_pts.resize(static_cast<size_t>(n_contours));
        uint32_t total_pts = 0;
        for (int c = 0; c < n_contours; ++c) {
            uint16_t np = 0;
            if (!read_255_uint16(npoints_ptr, npoints_sz, np_pos, np)) return false;
            if (np == 0 || total_pts + np > 65535u) return false;
            total_pts += np;
            end_pts[static_cast<size_t>(c)] = static_cast<uint16_t>(total_pts - 1u);
        }

        dxs.resize(total_pts);
        dys.resize(total_pts);
        on_curves.resize(total_pts);

        int32_t cur_x = 0, cur_y = 0;
        int32_t min_x = 32767, min_y = 32767, max_x = -32768, max_y = -32768;

        for (uint32_t p = 0; p < total_pts; ++p) {
            if (fl_pos >= flag_sz) return false;
            uint8_t rf = flag_ptr[fl_pos++];
            bool on_c = false;
            int32_t dx = 0, dy = 0;
            if (!decode_triplet(rf, glyph_ptr, glyph_sz, gl_pos, on_c, dx, dy)) return false;
            cur_x += dx;
            cur_y += dy;
            dxs[p] = dx;
            dys[p] = dy;
            on_curves[p] = on_c ? 1u : 0u;
            if (p == 0) {
                min_x = max_x = cur_x;
                min_y = max_y = cur_y;
            } else {
                min_x = std::min(min_x, cur_x);
                min_y = std::min(min_y, cur_y);
                max_x = std::max(max_x, cur_x);
                max_y = std::max(max_y, cur_y);
            }
        }

        int16_t x_min = 0, y_min = 0, x_max = 0, y_max = 0;
        if (has_bbox) {
            if (bb_pos + 8 > bbox_data_sz) return false;
            x_min = rd_be_s16(bbox_data + bb_pos);
            y_min = rd_be_s16(bbox_data + bb_pos + 2);
            x_max = rd_be_s16(bbox_data + bb_pos + 4);
            y_max = rd_be_s16(bbox_data + bb_pos + 6);
            bb_pos += 8;
        } else if (total_pts > 0) {
            x_min = static_cast<int16_t>(std::clamp(min_x, -32768, 32767));
            y_min = static_cast<int16_t>(std::clamp(min_y, -32768, 32767));
            x_max = static_cast<int16_t>(std::clamp(max_x, -32768, 32767));
            y_max = static_cast<int16_t>(std::clamp(max_y, -32768, 32767));
        }
        out_xmin[g] = x_min;

        uint16_t ilen = 0;
        if (!read_255_uint16(glyph_ptr, glyph_sz, gl_pos, ilen)) return false;
        if (in_pos + ilen > instr_sz) return false;

        append_be16(out_glyf, static_cast<uint16_t>(n_contours));
        append_be16(out_glyf, static_cast<uint16_t>(x_min));
        append_be16(out_glyf, static_cast<uint16_t>(y_min));
        append_be16(out_glyf, static_cast<uint16_t>(x_max));
        append_be16(out_glyf, static_cast<uint16_t>(y_max));
        for (uint16_t ep : end_pts) append_be16(out_glyf, ep);
        append_be16(out_glyf, ilen);
        out_glyf.insert(out_glyf.end(), instr_ptr + in_pos, instr_ptr + in_pos + ilen);
        in_pos += ilen;

        tt_flags.clear();
        tt_x.clear();
        tt_y.clear();
        tt_flags.reserve(total_pts);
        tt_x.reserve(total_pts * 2u);
        tt_y.reserve(total_pts * 2u);

        const bool overlap_simple = has_overlap && ((overlap_ptr[g >> 3] & (0x80u >> (g & 7))) != 0);

        for (uint32_t p = 0; p < total_pts; ++p) {
            uint8_t f = on_curves[p] ? 0x01u : 0x00u;
            if (p == 0 && overlap_simple) f |= 0x40u;

            int32_t dx = dxs[p];
            if (dx == 0) {
                f |= 0x10u; // X_IS_SAME_OR_POSITIVE_X_SHORT_VECTOR
            } else if (dx >= -255 && dx <= 255) {
                f |= 0x02u; // X_SHORT_VECTOR
                if (dx > 0) f |= 0x10u;
                tt_x.push_back(static_cast<uint8_t>(dx > 0 ? dx : -dx));
            } else {
                append_be16(tt_x, static_cast<uint16_t>(static_cast<int16_t>(dx)));
            }

            int32_t dy = dys[p];
            if (dy == 0) {
                f |= 0x20u; // Y_IS_SAME_OR_POSITIVE_Y_SHORT_VECTOR
            } else if (dy >= -255 && dy <= 255) {
                f |= 0x04u; // Y_SHORT_VECTOR
                if (dy > 0) f |= 0x20u;
                tt_y.push_back(static_cast<uint8_t>(dy > 0 ? dy : -dy));
            } else {
                append_be16(tt_y, static_cast<uint16_t>(static_cast<int16_t>(dy)));
            }
            tt_flags.push_back(f);
        }

        out_glyf.insert(out_glyf.end(), tt_flags.begin(), tt_flags.end());
        out_glyf.insert(out_glyf.end(), tt_x.begin(), tt_x.end());
        out_glyf.insert(out_glyf.end(), tt_y.begin(), tt_y.end());
        while (out_glyf.size() & 3u) out_glyf.push_back(0);
    }

    loca_offsets.push_back(static_cast<uint32_t>(out_glyf.size()));

    if (index_format == 0) {
        out_loca.reserve(loca_offsets.size() * 2u);
        for (uint32_t off32 : loca_offsets) {
            if ((off32 & 1u) != 0 || (off32 >> 1) > 0xFFFFu) return false;
            append_be16(out_loca, static_cast<uint16_t>(off32 >> 1));
        }
    } else {
        out_loca.reserve(loca_offsets.size() * 4u);
        for (uint32_t off32 : loca_offsets) append_be32(out_loca, off32);
    }
    return true;
}

// Extract xMin for each glyph from untransformed glyf + loca tables (needed if only hmtx is transformed)
inline bool extract_xmins_from_glyf(const std::vector<uint8_t>& glyf,
                                    const std::vector<uint8_t>& loca,
                                    uint16_t num_glyphs, int16_t index_to_loc_fmt,
                                    std::vector<int16_t>& out_xmin) {
    out_xmin.assign(num_glyphs, 0);
    for (uint16_t g = 0; g < num_glyphs; ++g) {
        uint32_t g0 = 0, g1 = 0;
        if (index_to_loc_fmt == 0) {
            size_t p = static_cast<size_t>(g) * 2u;
            if (p + 4u > loca.size()) return false;
            g0 = static_cast<uint32_t>(abi::rd_be16(loca.data() + p)) * 2u;
            g1 = static_cast<uint32_t>(abi::rd_be16(loca.data() + p + 2u)) * 2u;
        } else {
            size_t p = static_cast<size_t>(g) * 4u;
            if (p + 8u > loca.size()) return false;
            g0 = abi::rd_be32(loca.data() + p);
            g1 = abi::rd_be32(loca.data() + p + 4u);
        }
        if (g1 < g0 || g1 > glyf.size()) return false;
        if (g1 - g0 >= 4u) {
            out_xmin[g] = rd_be_s16(glyf.data() + g0 + 2u);
        }
    }
    return true;
}

// WOFF2 §5.4 Reconstruct OpenType hmtx table from transformed hmtx stream
inline bool reconstruct_hmtx(const uint8_t* data, size_t len,
                             uint16_t num_glyphs, uint16_t num_hmetrics,
                             const std::vector<int16_t>& glyph_xmin,
                             std::vector<uint8_t>& out_hmtx) {
    if (len < 1 || num_hmetrics == 0 || num_hmetrics > num_glyphs) return false;
    uint8_t flags = data[0];
    if ((flags & 0xFCu) != 0 || (flags & 0x03u) == 0) return false;
    const bool omit_prop_lsb = (flags & 0x01u) != 0;
    const bool omit_mono_lsb = (flags & 0x02u) != 0;
    if ((omit_prop_lsb || omit_mono_lsb) && glyph_xmin.size() < num_glyphs) return false;

    size_t pos = 1;
    const size_t adv_bytes = static_cast<size_t>(num_hmetrics) * 2u;
    if (pos + adv_bytes > len) return false;
    const uint8_t* adv_ptr = data + pos;
    pos += adv_bytes;

    const uint8_t* prop_lsb_ptr = nullptr;
    if (!omit_prop_lsb) {
        if (pos + adv_bytes > len) return false;
        prop_lsb_ptr = data + pos;
        pos += adv_bytes;
    }

    const size_t mono_cnt = static_cast<size_t>(num_glyphs - num_hmetrics);
    const uint8_t* mono_lsb_ptr = nullptr;
    if (!omit_mono_lsb) {
        if (pos + mono_cnt * 2u > len) return false;
        mono_lsb_ptr = data + pos;
        pos += mono_cnt * 2u;
    }

    out_hmtx.clear();
    out_hmtx.reserve(static_cast<size_t>(num_hmetrics) * 4u + mono_cnt * 2u);
    for (uint16_t i = 0; i < num_hmetrics; ++i) {
        uint16_t adv = abi::rd_be16(adv_ptr + static_cast<size_t>(i) * 2u);
        int16_t lsb = omit_prop_lsb ? glyph_xmin[i] : rd_be_s16(prop_lsb_ptr + static_cast<size_t>(i) * 2u);
        append_be16(out_hmtx, adv);
        append_be16(out_hmtx, static_cast<uint16_t>(lsb));
    }
    for (size_t i = 0; i < mono_cnt; ++i) {
        int16_t lsb = omit_mono_lsb ? glyph_xmin[num_hmetrics + i] : rd_be_s16(mono_lsb_ptr + i * 2u);
        append_be16(out_hmtx, static_cast<uint16_t>(lsb));
    }
    return true;
}

inline uint32_t sfnt_checksum(const uint8_t* data, size_t len) {
    uint32_t sum = 0;
    size_t i = 0;
    for (; i + 4 <= len; i += 4) sum += abi::rd_be32(data + i);
    if (i < len) {
        uint8_t tail[4] = {0, 0, 0, 0};
        std::memcpy(tail, data + i, len - i);
        sum += abi::rd_be32(tail);
    }
    return sum;
}

} // namespace woff2_detail

// Decodes a W3C WOFF 2.0 ("wOF2") font buffer into a standard big-endian SFNT (TTF/OTF) buffer.
inline bool woff2_decode(const uint8_t* data, size_t len, std::vector<uint8_t>& out_sfnt) {
    using namespace woff2_detail;
    out_sfnt.clear();
    if (!data || len < 48) return false;
    if (abi::rd_be32(data + 0) != 0x774F4632u) return false; // "wOF2"

    const uint32_t flavor = abi::rd_be32(data + 4);
    if (flavor == 0x74746366u) return false; // TTC font collections not supported as single SFNT
    const uint32_t total_len = abi::rd_be32(data + 8);
    const uint16_t num_tables = abi::rd_be16(data + 12);
    const uint16_t reserved = abi::rd_be16(data + 14);
    const uint32_t total_compressed_size = abi::rd_be32(data + 20);

    if (reserved != 0 || num_tables == 0 || total_len < 48 || total_len > len || total_compressed_size == 0)
        return false;

    struct DirEntry {
        uint32_t tag = 0;
        uint32_t orig_len = 0;
        uint32_t stream_len = 0;
        size_t   stream_off = 0;
        bool     transformed = false;
    };

    std::vector<DirEntry> entries;
    entries.reserve(num_tables);

    size_t pos = 48;
    uint64_t total_stream_len = 0;
    int glyf_idx = -1, loca_idx = -1, hmtx_idx = -1, head_idx = -1, hhea_idx = -1, maxp_idx = -1;

    for (uint16_t i = 0; i < num_tables; ++i) {
        if (pos >= total_len) return false;
        uint8_t flags = data[pos++];
        uint8_t tag_idx = static_cast<uint8_t>(flags & 0x3Fu);
        uint8_t xform_ver = static_cast<uint8_t>((flags >> 6) & 0x03u);

        DirEntry ent;
        if (tag_idx == 63) {
            if (pos + 4 > total_len) return false;
            ent.tag = abi::rd_be32(data + pos);
            pos += 4;
        } else {
            ent.tag = kKnownTags[tag_idx];
        }

        if (!read_uint_base128(data, total_len, pos, ent.orig_len)) return false;

        if (ent.tag == kTagGlyf || ent.tag == kTagLoca) {
            if (xform_ver == 0) {
                ent.transformed = true;
                if (!read_uint_base128(data, total_len, pos, ent.stream_len)) return false;
                if (ent.tag == kTagLoca && ent.stream_len != 0) return false;
            } else if (xform_ver == 3) {
                ent.transformed = false;
                ent.stream_len = ent.orig_len;
            } else {
                return false;
            }
        } else if (ent.tag == kTagHmtx) {
            if (xform_ver == 1) {
                ent.transformed = true;
                if (!read_uint_base128(data, total_len, pos, ent.stream_len)) return false;
            } else if (xform_ver == 0) {
                ent.transformed = false;
                ent.stream_len = ent.orig_len;
            } else {
                return false;
            }
        } else {
            if (xform_ver != 0) return false;
            ent.transformed = false;
            ent.stream_len = ent.orig_len;
        }

        if (total_stream_len + ent.stream_len > SIZE_MAX) return false;
        ent.stream_off = static_cast<size_t>(total_stream_len);
        total_stream_len += ent.stream_len;

        if (ent.tag == kTagGlyf) glyf_idx = static_cast<int>(i);
        else if (ent.tag == kTagLoca) loca_idx = static_cast<int>(i);
        else if (ent.tag == kTagHmtx) hmtx_idx = static_cast<int>(i);
        else if (ent.tag == kTagHead) head_idx = static_cast<int>(i);
        else if (ent.tag == kTagHhea) hhea_idx = static_cast<int>(i);
        else if (ent.tag == kTagMaxp) maxp_idx = static_cast<int>(i);

        entries.push_back(ent);
    }

    if ((glyf_idx >= 0) != (loca_idx >= 0)) {
        if (glyf_idx >= 0 && entries[static_cast<size_t>(glyf_idx)].transformed) return false;
        if (loca_idx >= 0 && entries[static_cast<size_t>(loca_idx)].transformed) return false;
    } else if (glyf_idx >= 0 &&
               entries[static_cast<size_t>(glyf_idx)].transformed !=
               entries[static_cast<size_t>(loca_idx)].transformed) {
        return false;
    }

    if (pos > total_len || total_compressed_size > total_len - pos) return false;

    std::vector<uint8_t> decomp;
    if (!decompress_brotli(data + pos, total_compressed_size, decomp, static_cast<size_t>(total_stream_len)))
        return false;
    if (decomp.size() != static_cast<size_t>(total_stream_len)) return false;

    struct SfntTable {
        uint32_t tag = 0;
        std::vector<uint8_t> bytes;
    };
    std::vector<SfntTable> tables(num_tables);
    for (uint16_t i = 0; i < num_tables; ++i) {
        tables[i].tag = entries[i].tag;
        if (!entries[i].transformed) {
            const uint8_t* src = decomp.data() + entries[i].stream_off;
            tables[i].bytes.assign(src, src + entries[i].stream_len);
        }
    }

    std::vector<int16_t> glyph_xmin;
    if (glyf_idx >= 0 && entries[static_cast<size_t>(glyf_idx)].transformed) {
        const auto& ge = entries[static_cast<size_t>(glyf_idx)];
        uint16_t idx_fmt = 0;
        if (!reconstruct_glyf_loca(decomp.data() + ge.stream_off, ge.stream_len,
                                   tables[static_cast<size_t>(glyf_idx)].bytes,
                                   tables[static_cast<size_t>(loca_idx)].bytes,
                                   glyph_xmin, idx_fmt))
            return false;
        if (head_idx >= 0 && tables[static_cast<size_t>(head_idx)].bytes.size() >= 52) {
            abi::wr_be16(tables[static_cast<size_t>(head_idx)].bytes.data() + 50, idx_fmt);
        }
    }

    if (hmtx_idx >= 0 && entries[static_cast<size_t>(hmtx_idx)].transformed) {
        if (maxp_idx < 0 || hhea_idx < 0) return false;
        const auto& maxp = tables[static_cast<size_t>(maxp_idx)].bytes;
        const auto& hhea = tables[static_cast<size_t>(hhea_idx)].bytes;
        if (maxp.size() < 6 || hhea.size() < 36) return false;
        uint16_t num_glyphs = abi::rd_be16(maxp.data() + 4);
        uint16_t num_hmetrics = abi::rd_be16(hhea.data() + 34);

        if (glyph_xmin.empty() && glyf_idx >= 0 && loca_idx >= 0 && head_idx >= 0 &&
            tables[static_cast<size_t>(head_idx)].bytes.size() >= 52) {
            int16_t idx_fmt = rd_be_s16(tables[static_cast<size_t>(head_idx)].bytes.data() + 50);
            if (!extract_xmins_from_glyf(tables[static_cast<size_t>(glyf_idx)].bytes,
                                         tables[static_cast<size_t>(loca_idx)].bytes,
                                         num_glyphs, idx_fmt, glyph_xmin))
                return false;
        }
        const auto& he = entries[static_cast<size_t>(hmtx_idx)];
        if (!reconstruct_hmtx(decomp.data() + he.stream_off, he.stream_len,
                              num_glyphs, num_hmetrics, glyph_xmin,
                              tables[static_cast<size_t>(hmtx_idx)].bytes))
            return false;
    }

    // OpenType spec: SFNT table directory MUST be sorted by ascending tag
    std::sort(tables.begin(), tables.end(),
              [](const SfntTable& a, const SfntTable& b) { return a.tag < b.tag; });

    uint16_t search_range = 1, entry_selector = 0;
    while (static_cast<uint32_t>(search_range) * 2u <= num_tables) {
        search_range = static_cast<uint16_t>(search_range * 2u);
        ++entry_selector;
    }
    search_range = static_cast<uint16_t>(search_range * 16u);
    uint16_t range_shift = static_cast<uint16_t>(num_tables * 16u - search_range);

    const size_t dir_end = 12u + static_cast<size_t>(num_tables) * 16u;
    size_t total_out = dir_end;
    for (const auto& t : tables) {
        total_out += (t.bytes.size() + 3u) & ~size_t{3};
    }

    out_sfnt.assign(dir_end, 0);
    out_sfnt.reserve(total_out);
    abi::wr_be32(out_sfnt.data() + 0, flavor);
    abi::wr_be16(out_sfnt.data() + 4, num_tables);
    abi::wr_be16(out_sfnt.data() + 6, search_range);
    abi::wr_be16(out_sfnt.data() + 8, entry_selector);
    abi::wr_be16(out_sfnt.data() + 10, range_shift);

    size_t head_offset = 0;
    for (uint16_t i = 0; i < num_tables; ++i) {
        auto& t = tables[i];
        if (t.tag == kTagHead && t.bytes.size() >= 12) {
            abi::wr_be32(t.bytes.data() + 8, 0); // zero checkSumAdjustment before checksumming
        }
        uint32_t off = static_cast<uint32_t>(out_sfnt.size());
        uint32_t orig_sz = static_cast<uint32_t>(t.bytes.size());
        uint32_t csum = sfnt_checksum(t.bytes.data(), t.bytes.size());

        if (t.tag == kTagHead && t.bytes.size() >= 12) head_offset = off;

        out_sfnt.insert(out_sfnt.end(), t.bytes.begin(), t.bytes.end());
        while (out_sfnt.size() & 3u) out_sfnt.push_back(0);

        uint8_t* rec = out_sfnt.data() + 12u + static_cast<size_t>(i) * 16u;
        abi::wr_be32(rec + 0, t.tag);
        abi::wr_be32(rec + 4, csum);
        abi::wr_be32(rec + 8, off);
        abi::wr_be32(rec + 12, orig_sz);
    }

    if (head_offset > 0 && head_offset + 12 <= out_sfnt.size()) {
        uint32_t whole = sfnt_checksum(out_sfnt.data(), out_sfnt.size());
        abi::wr_be32(out_sfnt.data() + head_offset + 8, 0xB1B0AFBAu - whole);
    }
    return true;
}

} // namespace brwsr
