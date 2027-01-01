// SVG <filter> effects
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/color.h"
#include "gfx/display_list.h"
#include "gfx/path_raster.h"
#include "html/dom.h"

#include <cstdint>
#include <functional>
#include <vector>

namespace brwsr {

// Where the filtered element lies.
struct SvgFilterFrame {
    Affine to_px;                             // from the element's user space to pixels of the layer
    float  x = 0, y = 0, w = 0, h = 0;        // bounding box of the element in user space
    float  view_w = 0, view_h = 0;            // what percentages refer to with userSpaceOnUse
    Color  current_color = Color::black();
    // Draws what an <feImage> refers to into `at` of user space, on a transparent layer of straight RGBA8
    std::function<void(const Node& image, const Rect& at, std::vector<uint8_t>& rgba)> picture = {};
};

// The pixels that the filter can draw to, not limited to any picture.
PixelRect svg_filter_area(const Node& filter, const SvgFilterFrame& frame);

// Applies `filter` to a w x h layer of straight RGBA8. Returns false and leaves the layer alone if
// the filter needs too much memory.
bool apply_svg_filter(const Node& filter, const SvgFilterFrame& frame, uint8_t* rgba, int w, int h);

} // namespace brwsr
