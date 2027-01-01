// Vector paths shared by SVG and canvas: parsing, flattening, stroking and coverage
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace brwsr {

struct Affine {
    float a = 1, b = 0, c = 0, d = 1, e = 0, f = 0;

    std::pair<float, float> apply(float x, float y) const {
        return {a * x + c * y + e, b * x + d * y + f};
    }
    Affine mul(const Affine& o) const {
        return {
            a * o.a + c * o.b, b * o.a + d * o.b,
            a * o.c + c * o.d, b * o.c + d * o.d,
            a * o.e + c * o.f + e, b * o.e + d * o.f + f
        };
    }
    float scale_factor() const { return std::sqrt(std::fabs(a * d - b * c)); }
    // Largest stretch along either axis.
    float max_scale() const { return std::max(std::hypot(a, b), std::hypot(c, d)); }
    bool invert(Affine& out) const {
        const float det = a * d - b * c;
        if (!(std::fabs(det) >= 1e-12f)) return false;
        const float inv = 1.0f / det;
        out = {d * inv, -b * inv, -c * inv, a * inv, (c * f - d * e) * inv, (b * e - a * f) * inv};
        return true;
    }
};

struct Subpath {
    std::vector<std::pair<float, float>> pts;
    bool closed = false;
};

enum class LineCap : uint8_t { Butt, Round, Square };
enum class LineJoin : uint8_t { Miter, Round, Bevel };

struct StrokeStyle {
    float width = 1.0f;
    LineCap cap = LineCap::Butt;
    LineJoin join = LineJoin::Miter;
    float miter_limit = 10.0f;
    std::vector<float> dash; // alternating on and off lengths, empty for a solid line
    float dash_offset = 0.0f;
};

struct PixelRect {
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    bool empty() const { return x1 <= x0 || y1 <= y0; }
    PixelRect intersect(const PixelRect& o) const {
        return {std::max(x0, o.x0), std::max(y0, o.y0), std::min(x1, o.x1), std::min(y1, o.y1)};
    }
};

// Append the points after the first one; `tol_sq` is the squared distance allowed to the curve.
void flatten_cubic(float x0, float y0, float x1, float y1, float x2, float y2, float x3, float y3,
                   float tol_sq, std::vector<std::pair<float, float>>& out, int depth = 0);
void flatten_quad(float x0, float y0, float x1, float y1, float x2, float y2,
                  float tol_sq, std::vector<std::pair<float, float>>& out, int depth = 0);
// Elliptical arc as in SVG path data; `scale` converts to pixels.
void flatten_arc(float x1, float y1, float rx, float ry, float rot_deg, bool large_arc, bool sweep,
                 float x2, float y2, float scale, std::vector<std::pair<float, float>>& out);
// Steps for an arc of `sweep` radians with a radius of `r_px` pixels.
int arc_segments(float r_px, float sweep);

// Parses SVG path data up to the first error. `ends` receives the point indices of the segment ends of every subpath.
void parse_path_d(std::string_view d, float scale, std::vector<Subpath>& polys, std::vector<std::vector<size_t>>* ends = nullptr);

// The same path with absolute commands and single spaces, as CSS shows it; empty if it has an error
std::string absolute_path_text(std::string_view d);

// Smallest pixel rectangle around the points.
PixelRect path_bounds(const std::vector<Subpath>& polys);

// Outline of a stroke as polygons of one orientation, to be filled with the nonzero rule. The pen is
// round in the coordinates of `polys`; the result is in pixels. Dashes outside `visible` are left out.
std::vector<Subpath> stroke_outline(const std::vector<Subpath>& polys, const StrokeStyle& style,
                                    const Affine& to_px, const PixelRect& visible);

// Receives the coverage of the pixels [x0, x1) of row y. Rows arrive from top to bottom, at most once.
using CoverageRow = std::function<void(int y, int x0, int x1, const uint8_t* cov)>;

// Scan-converts polygons with exact area coverage.
void fill_path(const std::vector<Subpath>& polys, bool evenodd, const PixelRect& clip, const CoverageRow& row);

// Places by their distance along a path, over all of its parts
class PathTrack {
public:
    struct Place { float x = 0.0f, y = 0.0f, cos = 1.0f, sin = 0.0f; }; // and the direction there
    explicit PathTrack(const std::vector<Subpath>& polys);
    float length() const { return _pieces.empty() ? 0.0f : static_cast<float>(_pieces.back().from + _pieces.back().len); }
    Place at(float distance) const; // the nearest end outside of the path

private:
    struct Piece { double from, len; Place start; };
    std::vector<Piece> _pieces;
    Place _start; // of a path without a length
};

bool point_in_path(const std::vector<Subpath>& polys, bool evenodd, float x, float y);

} // namespace brwsr
