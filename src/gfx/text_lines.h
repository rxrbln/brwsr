// Underlines, overlines and lines through text: where they are, their patterns, and the gaps around descenders
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "gfx/display_list.h"
#include "gfx/font.h"

#include <vector>

namespace brwsr {

struct LinePiece {
    Rect  rect;
    Color color;
    float radius = 0.0f;
};

// Where a renderer draws the text, in its pixels
struct TextPlace {
    float x = 0.0f, baseline = 0.0f, ascent = 0.0f;
    float font_px = 0.0f;
    float scale = 1.0f; // pixels for each CSS px
    bool  whole = true; // lines begin at whole pixels
};

struct TextLinePieces {
    std::vector<LinePiece> below, above; // the text
};
TextLinePieces text_line_pieces(const DrawCmd& cmd, const TextPlace& at, FontEngine& fonts);

} // namespace brwsr
