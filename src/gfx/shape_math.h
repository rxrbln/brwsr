// Geometry shared by the software and GL renderers: pixel snapping and image placement
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "gfx/display_list.h"

namespace brwsr {

// Moves the edges of `r` to whole pixels. Areas that are not empty keep at least one pixel.
Rect snap_rect(const Rect& r);

// Where an image command paints: `area` in pixels, showing an image whose part (u0, v0) .. (u1, v1)
// covers `cell`. `dst` and `tile` are the command's rects in pixels.
struct ImagePlacement {
    Rect  area, cell;
    float u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;
};
ImagePlacement place_image(const DrawCmd& cmd, const Rect& tile, const Rect& dst);

} // namespace brwsr
