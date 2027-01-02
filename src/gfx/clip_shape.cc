// The shapes of clip-path, for boxes and for the elements of an SVG picture
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/clip_shape.h"

#include "core/str.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace brwsr {

namespace {

constexpr float kPi = 3.14159265358979323846f;

// What the percentages of a radius without an axis are of (CSS Shapes 1, 3.1)
float plain_size(float w, float h) { return std::hypot(w, h) / std::sqrt(2.0f); }

// Appends the points of a quarter or a whole ellipse
void add_arc(std::vector<std::pair<float, float>>& to, float cx, float cy, float rx, float ry, float from, float sweep, float scale) {
    if (!(rx > 0.0f) || !(ry > 0.0f)) { to.emplace_back(cx, cy); return; }
    const int n = std::max(2, arc_segments(std::max(rx, ry) * scale, sweep));
    for (int i = 0; i <= n; ++i) {
        const float a = from + sweep * static_cast<float>(i) / static_cast<float>(n);
        to.emplace_back(cx + std::cos(a) * rx, cy + std::sin(a) * ry);
    }
}

} // namespace

bool ClipOutline::contains(float x, float y) const {
    if (kind == Kind::Path) return point_in_path(parts, even_odd, x, y);
    const Rect& b = bounds;
    if (x < b.x || y < b.y || x > b.x + b.w || y > b.y + b.h) return false;
    const auto inside = [&](float cx, float cy, float rx, float ry) {
        if (!(rx > 0.0f) || !(ry > 0.0f)) return false;
        const float dx = (x - cx) / rx, dy = (y - cy) / ry;
        return dx * dx + dy * dy <= 1.0f;
    };
    if (kind == Kind::Ellipse) return inside(b.x + b.w * 0.5f, b.y + b.h * 0.5f, b.w * 0.5f, b.h * 0.5f);
    const float r = b.x + b.w, d = b.y + b.h;
    if (x < b.x + radii.tl && y < b.y + radii.tl_y) return inside(b.x + radii.tl, b.y + radii.tl_y, radii.tl, radii.tl_y);
    if (x > r - radii.tr && y < b.y + radii.tr_y) return inside(r - radii.tr, b.y + radii.tr_y, radii.tr, radii.tr_y);
    if (x > r - radii.br && y > d - radii.br_y) return inside(r - radii.br, d - radii.br_y, radii.br, radii.br_y);
    if (x < b.x + radii.bl && y > d - radii.bl_y) return inside(b.x + radii.bl, d - radii.bl_y, radii.bl, radii.bl_y);
    return true;
}

std::vector<Subpath> ClipOutline::polygons(float scale) const {
    if (kind == Kind::Path) return parts;
    const Rect& b = bounds;
    if (!(b.w > 0.0f) || !(b.h > 0.0f)) return {};
    Subpath sp;
    sp.closed = true;
    if (kind == Kind::Ellipse) {
        add_arc(sp.pts, b.x + b.w * 0.5f, b.y + b.h * 0.5f, b.w * 0.5f, b.h * 0.5f, 0.0f, 2.0f * kPi, scale);
        sp.pts.pop_back();
        return {std::move(sp)};
    }
    const float r = b.x + b.w, d = b.y + b.h, quarter = kPi * 0.5f;
    add_arc(sp.pts, b.x + radii.tl, b.y + radii.tl_y, radii.tl, radii.tl_y, kPi, quarter, scale);
    add_arc(sp.pts, r - radii.tr, b.y + radii.tr_y, radii.tr, radii.tr_y, -quarter, quarter, scale);
    add_arc(sp.pts, r - radii.br, d - radii.br_y, radii.br, radii.br_y, 0.0f, quarter, scale);
    add_arc(sp.pts, b.x + radii.bl, d - radii.bl_y, radii.bl, radii.bl_y, quarter, quarter, scale);
    return {std::move(sp)};
}

std::vector<ShapeStep> shape_steps(std::string_view d, float scale) {
    using Kind = ShapeStep::Kind;
    std::vector<ShapeStep> out;
    size_t i = 0;
    const auto next = [&] {
        while (i < d.size() && d[i] == ' ') ++i;
        const size_t start = i;
        while (i < d.size() && d[i] != ' ') ++i;
        float v = 0.0f;
        parse_float(d.substr(start, i - start), v);
        return v;
    };
    const auto len = [&] { return Length::px(next() * scale); };
    while (i < d.size()) {
        const char c = d[i++];
        if (c == ' ') continue;
        ShapeStep& s = out.emplace_back();
        s.kind = c == 'M' ? Kind::Move : c == 'L' ? Kind::Line : c == 'H' ? Kind::HLine : c == 'V' ? Kind::VLine : c == 'C' || c == 'Q' ? Kind::Curve :
                 c == 'S' || c == 'T' ? Kind::Smooth : c == 'A' ? Kind::Arc : Kind::Close;
        if (s.kind == Kind::Close) continue;
        for (int n = c == 'C' ? 2 : c == 'Q' || c == 'S' ? 1 : 0; n > 0; --n) {
            ShapeStep::Control& at = s.controls.emplace_back();
            at.x = len();
            at.y = len();
        }
        if (s.kind == Kind::Arc) {
            s.rx = len();
            s.ry = len();
            s.angle = next();
            s.large = next() != 0.0f;
            s.clockwise = next() != 0.0f;
        }
        if (s.kind != Kind::VLine) s.x = len();
        if (s.kind != Kind::HLine) s.y = len();
    }
    return out;
}

std::string shape_path(const std::vector<ShapeStep>& steps, float w, float h, float font_px) {
    using Kind = ShapeStep::Kind;
    std::string out;
    const auto add = [&](std::initializer_list<float> values) {
        for (const float v : values) {
            char buf[32];
            std::snprintf(buf, sizeof buf, " %.7g", static_cast<double>(v));
            out += buf;
        }
    };
    const auto at = [&](const Length& l, float ref) { return l.resolve(ref, font_px, 16.0f, w, h); };
    float x = 0.0f, y = 0.0f, sx = 0.0f, sy = 0.0f;
    for (const ShapeStep& s : steps) {
        if (!out.empty()) out += ' ';
        if (s.kind == Kind::Close) {
            out += 'Z';
            x = sx, y = sy;
            continue;
        }
        const float ex = s.kind == Kind::VLine ? x : at(s.x, w) + (s.by ? x : 0.0f), ey = s.kind == Kind::HLine ? y : at(s.y, h) + (s.by ? y : 0.0f);
        static constexpr char kNames[] = {'M', 'L', 'H', 'V', 'Q', 'T', 'A'};
        out += s.kind == Kind::Curve && s.controls.size() == 2 ? 'C' : s.kind == Kind::Smooth && !s.controls.empty() ? 'S' : kNames[static_cast<size_t>(s.kind)];
        for (const ShapeStep::Control& c : s.controls) {
            using From = ShapeStep::From;
            add({at(c.x, w) + (c.from == From::Start ? x : c.from == From::End ? ex : 0.0f), at(c.y, h) + (c.from == From::Start ? y : c.from == From::End ? ey : 0.0f)});
        }
        if (s.kind == Kind::Arc) {
            const bool one = s.ry.is_auto();
            add({at(s.rx, one ? plain_size(w, h) : w), one ? at(s.rx, plain_size(w, h)) : at(s.ry, h), s.angle, s.large ? 1.0f : 0.0f, s.clockwise ? 1.0f : 0.0f});
        }
        if (s.kind != Kind::VLine) add({ex});
        if (s.kind != Kind::HLine) add({ey});
        x = ex, y = ey;
        if (s.kind == Kind::Move) sx = x, sy = y;
    }
    return out;
}

ClipOutline clip_outline(const ClipPath& clip, const Rect& box, float font_px, float scale, const CornerRadii& box_radii) {
    using Kind = ClipPath::Kind;
    using Extent = ClipPath::Extent;
    ClipOutline out;
    out.even_odd = clip.even_odd;
    const auto at = [&](const Length& l, float ref) { return l.resolve(ref, font_px, 16.0f, box.w, box.h); };
    const auto across = [&](const Length& l) { return at(l, box.w); };
    const auto down = [&](const Length& l) { return at(l, box.h); };
    switch (clip.kind) {
    case Kind::None:
    case Kind::Url:
    case Kind::Box:
        out.bounds = box;
        out.radii = box_radii;
        break;
    case Kind::Inset: {
        const float t = down(clip.inset_t), r = across(clip.inset_r), b = down(clip.inset_b), l = across(clip.inset_l);
        out.bounds = {box.x + l, box.y + t, std::max(0.0f, box.w - l - r), std::max(0.0f, box.h - t - b)};
        const CornerStyle c = clip.inset_corners.get();
        out.radii = CornerRadii(across(c.x[0]), across(c.x[1]), across(c.x[2]), across(c.x[3]), down(c.y[0]), down(c.y[1]), down(c.y[2]), down(c.y[3]))
                        .fitted(out.bounds.w, out.bounds.h);
        break;
    }
    case Kind::Circle:
    case Kind::Ellipse: {
        out.kind = ClipOutline::Kind::Ellipse;
        const float cx = across(clip.cx), cy = down(clip.cy);
        const auto is_far = [](Extent e) { return e == Extent::FarthestSide || e == Extent::FarthestCorner; };
        const auto side = [](float c, float size, bool far) {
            const float a = std::fabs(c), b = std::fabs(size - c);
            return far ? std::max(a, b) : std::min(a, b);
        };
        const auto corner = [](Extent e) { return e == Extent::ClosestCorner || e == Extent::FarthestCorner; };
        float rx = 0.0f, ry = 0.0f;
        if (clip.kind == Kind::Circle) {
            const bool far = is_far(clip.extent_x);
            const float dx = side(cx, box.w, far), dy = side(cy, box.h, far);
            rx = !clip.rx.is_auto() ? at(clip.rx, plain_size(box.w, box.h)) : corner(clip.extent_x) ? std::hypot(dx, dy) : far ? std::max(dx, dy) : std::min(dx, dy);
            ry = rx;
        } else {
            // Through a corner it keeps the ratio that it has to the sides
            const auto radius = [&](const Length& l, Extent e, float c, float size) {
                return !l.is_auto() ? at(l, size) : side(c, size, is_far(e)) * (corner(e) ? std::sqrt(2.0f) : 1.0f);
            };
            rx = radius(clip.rx, clip.extent_x, cx, box.w);
            ry = radius(clip.ry, clip.extent_y, cy, box.h);
        }
        rx = std::max(0.0f, rx), ry = std::max(0.0f, ry);
        out.bounds = {box.x + cx - rx, box.y + cy - ry, rx * 2.0f, ry * 2.0f};
        break;
    }
    case Kind::Polygon:
    case Kind::Path:
    case Kind::Shape: {
        out.kind = ClipOutline::Kind::Path;
        if (clip.kind == Kind::Polygon) {
            Subpath& sp = out.parts.emplace_back();
            sp.closed = true;
            for (const auto& [x, y] : clip.points) sp.pts.emplace_back(across(x), down(y));
        } else if (clip.kind == Kind::Path) {
            parse_path_d(clip.path, scale * clip.path_scale, out.parts);
            if (clip.path_scale != 1.0f)
                for (Subpath& sp : out.parts) for (auto& pt : sp.pts) pt = {pt.first * clip.path_scale, pt.second * clip.path_scale};
        } else {
            parse_path_d(shape_path(clip.steps, box.w, box.h, font_px), scale, out.parts);
        }
        float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
        for (Subpath& sp : out.parts) {
            for (auto& [x, y] : sp.pts) {
                x += box.x, y += box.y;
                x0 = std::min(x0, x), y0 = std::min(y0, y), x1 = std::max(x1, x), y1 = std::max(y1, y);
            }
        }
        out.bounds = x1 < x0 ? Rect{box.x, box.y, 0.0f, 0.0f} : Rect{x0, y0, x1 - x0, y1 - y0};
        break;
    }
    }
    return out;
}

} // namespace brwsr
