// Vector outlines of glyphs, traced from their antialiased bitmaps
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "gfx/font.h"
#include "gfx/path_raster.h"

#include <vector>

namespace brwsr {

// Contours at half coverage in the pixels of the bitmap, relative to the pen position with y down.
std::vector<Subpath> trace_glyph(const GlyphBitmap& g);

} // namespace brwsr
