// Geometry shared by the software and GL renderers: rounded boxes, borders and shadows
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "gfx/display_list.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace brwsr {

// Signed distance to a box of half size (hx, hy) around the origin with corner radius r.
inline float sd_rounded_box(float px, float py, float hx, float hy, float r) {
    const float qx = std::fabs(px) - hx + r;
    const float qy = std::fabs(py) - hy + r;
    const float mx = std::max(qx, 0.0f), my = std::max(qy, 0.0f);
    return std::min(std::max(qx, qy), 0.0f) + std::sqrt(mx * mx + my * my) - r;
}

inline float sd_rounded_box(float px, float py, float hx, float hy, const CornerRadii& r) {
    const float rad = px > 0.0f ? (py > 0.0f ? r.br : r.tr) : (py > 0.0f ? r.bl : r.tl);
    return sd_rounded_box(px, py, hx, hy, std::min(rad, std::min(hx, hy)));
}

// Moves the edges of `r` to whole pixels. Areas that are not empty keep at least one pixel.
// Nearest pixel border. Halves go up on both sides of zero, also with a rounding error, so that a shape does not
// move with the origin of the tile it is painted in.
inline float snap_px(float v) { return std::floor(v + 0.5f + 1.0f / 128.0f); }

Rect snap_rect(const Rect& r);
// Border width in whole pixels, at least one unless it is zero.
inline float snap_width(float w) { return w > 0.0f ? std::max(1.0f, std::floor(w + 0.001f)) : 0.0f; }

// Where an image command paints: `area` in pixels, showing an image whose part (u0, v0) .. (u1, v1)
// covers `cell`. `dst` and `tile` are the command's rects in pixels.
struct ImagePlacement {
    Rect  area, cell;
    float u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;
};
ImagePlacement place_image(const DrawCmd& cmd, const Rect& tile, const Rect& dst);

// Radii that fit into w x h, scaled down together as CSS Backgrounds 3 asks for.
CornerRadii fit_radii(const CornerRadii& r, float w, float h);

// Padding box of a border: its offset from the outer centre, half size and corner radii.
struct BorderInner {
    float ox = 0.0f, oy = 0.0f, hx = 0.0f, hy = 0.0f;
    CornerRadii radii;
};
BorderInner border_inner(const Rect& r, const CornerRadii& outer, float bt, float br, float bb, float bl);

// True if a solid border has to be drawn as a ring: round corners, or sides that meet in a miter.
bool border_needs_ring(const DrawCmd& cmd, const CornerRadii& radii);
inline bool border_needs_ring(const DrawCmd& cmd, float radius) {
    return border_needs_ring(cmd, CornerRadii::uniform(radius));
}

// Border colour at (px, py) from the box centre: straight colour, alpha without coverage.
// Sides meet along the line where their distances relative to their widths are equal.
Color border_color_at(const DrawCmd& cmd, float px, float py, float hx, float hy,
                      float bt, float br, float bb, float bl);

// Outline of the dashes of a rounded border: outer and inner edge points of every dash.
struct RingPoint { float ox, oy, ix, iy; };
std::vector<std::vector<RingPoint>> rounded_border_dashes(const Rect& r, const CornerRadii& radii, float width, bool dotted);
inline std::vector<std::vector<RingPoint>> rounded_border_dashes(const Rect& r, float radius, float width, bool dotted) {
    return rounded_border_dashes(r, CornerRadii::uniform(radius), width, dotted);
}

float erf_approx(float x);

// Blurred coverage of a rounded box (half size hx, hy) at (px, py) from its centre.
float shadow_coverage(float px, float py, float hx, float hy, const CornerRadii& radii, float sigma);
inline float shadow_coverage(float px, float py, float hx, float hy, float rad, float sigma) {
    return shadow_coverage(px, py, hx, hy, CornerRadii::uniform(rad), sigma);
}

// Width of the soft edge outside the box; CSS uses half the blur radius as sigma.
inline float shadow_extent(float blur) { return std::ceil(std::clamp(blur, 0.0f, 1e8f) * 1.5f) + 1.0f; }

// False if the blur spreads a w x h box so far that no pixel reaches half a step of 8-bit alpha.
bool shadow_visible(float w, float h, float blur, float alpha255);

} // namespace brwsr
