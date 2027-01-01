// OpenType layout: substitution (GSUB) and placement (GPOS) of the glyphs of a run
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "gfx/font_file.h"

#include <cstdint>
#include <vector>

namespace brwsr {

constexpr uint32_t font_tag(const char (&s)[5]) {
    return static_cast<uint32_t>(static_cast<uint8_t>(s[0])) << 24 | static_cast<uint32_t>(static_cast<uint8_t>(s[1])) << 16 |
           static_cast<uint32_t>(static_cast<uint8_t>(s[2])) << 8 | static_cast<uint8_t>(s[3]);
}

// A glyph of a run, in the order of the text. Distances are in font units, the offsets from its own place.
struct RunGlyph {
    uint32_t gid = 0;
    uint32_t from = 0;            // the first character of it
    uint32_t features = 1;        // which of the features with a bit of their own apply, bit 0 is for all
    uint32_t ligature = 0;        // number of the ligature it is, or whose mark it is
    uint32_t part = 0;            // of a mark: on which part, from 1; of a ligature: how many it has
    uint8_t  kind = 0;            // GDEF: 1 base, 2 ligature, 3 mark, 4 component
    bool     ignorable = false;   // looked through, as the zero width joiner is
    int32_t  x = 0, y = 0, advance = 0;
    int32_t  attached = -1;       // to this glyph of the run
};

struct FontLayoutTables { FontBytes gsub, gpos, gdef; };

// The lookups of a font for a script
struct LayoutPlan {
    struct Lookup { uint32_t index = 0, features = 1; };
    std::vector<std::vector<Lookup>> substitute; // one stage after the other
    std::vector<Lookup> place;
    bool marks = false; // the font places marks itself
    bool empty() const { return substitute.empty() && place.empty(); }
};

// Features in the same stage apply together, in the order of their lookups
struct LayoutFeature { uint32_t name = 0, bit = 1, stage = 0; };

LayoutPlan make_layout_plan(const FontLayoutTables& t, uint32_t script, const std::vector<LayoutFeature>& substitute, const std::vector<LayoutFeature>& place);

// Kind of a glyph by GDEF, 0 without an entry
uint8_t layout_glyph_kind(const FontLayoutTables& t, uint32_t gid);

void substitute_glyphs(const FontLayoutTables& t, const LayoutPlan& plan, std::vector<RunGlyph>& run);
// `advance` has to hold the widths of the glyphs; `right` is for runs from right to left
void place_glyphs(const FontLayoutTables& t, const LayoutPlan& plan, std::vector<RunGlyph>& run, bool right);

} // namespace brwsr
