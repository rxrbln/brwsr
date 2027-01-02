// The shapes of clip-path, for boxes and for the elements of an SVG picture
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "css/style.h"
#include "gfx/display_list.h"
#include "gfx/path_raster.h"

#include <string>
#include <string_view>
#include <vector>

namespace brwsr {

// What a clip-path leaves, in the coordinates of its reference box
struct ClipOutline {
    enum class Kind : uint8_t { Box, Ellipse, Path };
    Kind        kind = Kind::Box;
    Rect        bounds;
    CornerRadii radii; // of a Box
    std::vector<Subpath> parts; // of a Path
    bool        even_odd = false;

    bool contains(float x, float y) const;
    // The same as polygons, fine enough for a picture of this scale
    std::vector<Subpath> polygons(float scale = 1.0f) const;
};

// `radii` are those of the reference box itself. Not for a Url or None.
ClipOutline clip_outline(const ClipPath& clip, const Rect& box, float font_px, float scale = 1.0f, const CornerRadii& radii = {});

// Path data with absolute commands as the steps of shape(), with lengths times `scale`, and back for a box at the origin
std::vector<ShapeStep> shape_steps(std::string_view path, float scale = 1.0f);
std::string shape_path(const std::vector<ShapeStep>& steps, float w, float h, float font_px);

} // namespace brwsr
