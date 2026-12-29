// Dependency-free, big-endian-safe TrueType (.ttf) outline parser & antialiased rasterizer
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace brwsr {

struct TtfGlyph {
    int   width = 0;
    int   height = 0;
    int   bearing_x = 0;
    int   bearing_y = 0;
    float advance = 0.0f;
    std::vector<uint8_t> alpha;
};

class TtfFont {
public:
    bool load_file(const std::string& path);
    bool load_memory(std::vector<uint8_t> data);
    bool loaded() const { return _loaded; }

    float scale_for_pixel_height(float px) const;
    void  vmetrics(float scale, float& ascent, float& descent, float& line_gap) const;
    uint32_t glyph_index(uint32_t codepoint) const;
    bool  rasterize(uint32_t codepoint, float size_px, TtfGlyph& out) const;

private:
    struct ContourPt { float x, y; bool on_curve; };
    struct Edge { float x0, y0, x1, y1; int dir; };

    uint32_t find_table(const char tag[4]) const;
    bool     glyph_offset_len(uint32_t gid, uint32_t& off, uint32_t& len) const;
    void     collect_contours(uint32_t gid, float m00, float m01, float m10, float m11,
                              float tx, float ty, int depth,
                              std::vector<std::vector<ContourPt>>& contours) const;

    std::vector<uint8_t> _data;
    bool     _loaded = false;
    uint32_t _cmap = 0, _loca = 0, _glyf = 0, _head = 0, _hhea = 0, _hmtx = 0, _maxp = 0;
    uint16_t _units_per_em = 1000;
    int16_t  _ascent = 800, _descent = -200, _line_gap = 0;
    uint16_t _num_glyphs = 0;
    uint16_t _num_hmetrics = 0;
    int16_t  _index_to_loc_fmt = 0;
    uint32_t _cmap_sub_fmt4 = 0;
    uint32_t _cmap_sub_fmt12 = 0;
};

} // namespace brwsr
