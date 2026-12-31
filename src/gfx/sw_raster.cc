// Fast antialiased software 2D DisplayList rasterizer implementation
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/sw_raster.h"
#include "gfx/blur.h"
#include "gfx/display_index.h"
#include "gfx/gradient_ramp.h"
#include "gfx/image_sampler.h"
#include "gfx/layer_ops.h"
#include "gfx/pixel_ops.h"
#include "gfx/shape_math.h"
#include "gfx/svg.h"
#include "gfx/text_lines.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace brwsr {

namespace {

struct IClip {
    int x0, y0, x1, y1;
    IClip intersect(const IClip& o) const {
        return {std::max(x0, o.x0), std::max(y0, o.y0), std::min(x1, o.x1), std::min(y1, o.y1)};
    }
    bool empty() const { return x0 >= x1 || y0 >= y1; }
};

// Pixels touched by `r`; far-away coordinates saturate instead of overflowing.
IClip pixel_bounds(const Rect& r) {
    auto px = [](float v) { return v > -1e9f ? static_cast<int>(std::min(v, 1e9f)) : -1000000000; };
    return {px(std::floor(r.x)), px(std::floor(r.y)), px(std::ceil(r.x + r.w)), px(std::ceil(r.y + r.h))};
}

// Endian-safe byte-order RGBA8 opaque span fill (auto-vectorizes to SSE2/AVX2/NEON/AltiVec).
inline void fill_span_opaque(uint8_t* dst, int count, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (count <= 0) return;
    const uint8_t px[4] = {r, g, b, a};
    uint32_t word;
    std::memcpy(&word, px, 4);
    int i = 0;
    for (; i + 4 <= count; i += 4, dst += 16) {
        std::memcpy(dst + 0,  &word, 4);
        std::memcpy(dst + 4,  &word, 4);
        std::memcpy(dst + 8,  &word, 4);
        std::memcpy(dst + 12, &word, 4);
    }
    for (; i < count; ++i, dst += 4) {
        std::memcpy(dst, &word, 4);
    }
}

// Fast division-free solid-color span alpha blend (byte-order RGBA8, big-endian safe).
inline void blend_span_solid(uint8_t* dst, int count, uint8_t sr, uint8_t sg, uint8_t sb, uint8_t sa) {
    if (count <= 0 || sa == 0) return;
    if (sa == 255) {
        fill_span_opaque(dst, count, sr, sg, sb, 255);
        return;
    }
    const uint32_t a = sa;
    const uint32_t inv = 255u - a;
    const uint32_t sr_a = static_cast<uint32_t>(sr) * a;
    const uint32_t sg_a = static_cast<uint32_t>(sg) * a;
    const uint32_t sb_a = static_cast<uint32_t>(sb) * a;
    for (int i = 0; i < count; ++i, dst += 4) {
        dst[0] = div255_round(sr_a + static_cast<uint32_t>(dst[0]) * inv);
        dst[1] = div255_round(sg_a + static_cast<uint32_t>(dst[1]) * inv);
        dst[2] = div255_round(sb_a + static_cast<uint32_t>(dst[2]) * inv);
        dst[3] = static_cast<uint8_t>(a + div255_round(static_cast<uint32_t>(dst[3]) * inv));
    }
}

inline void blend_px(uint8_t* dst, uint8_t sr, uint8_t sg, uint8_t sb, uint8_t sa) {
    if (sa == 0) return;
    if (sa == 255) {
        dst[0] = sr; dst[1] = sg; dst[2] = sb; dst[3] = 255;
        return;
    }
    const uint32_t a = sa;
    const uint32_t inv = 255u - a;
    dst[0] = div255_round(static_cast<uint32_t>(sr) * a + static_cast<uint32_t>(dst[0]) * inv);
    dst[1] = div255_round(static_cast<uint32_t>(sg) * a + static_cast<uint32_t>(dst[1]) * inv);
    dst[2] = div255_round(static_cast<uint32_t>(sb) * a + static_cast<uint32_t>(dst[2]) * inv);
    dst[3] = static_cast<uint8_t>(a + div255_round(static_cast<uint32_t>(dst[3]) * inv));
}

inline void clear_area(uint8_t* fb, int w, const PixelRect& area, Color c) {
    const uint8_t r = (c.a == 255) ? c.r : div255_round(static_cast<uint32_t>(c.r) * c.a);
    const uint8_t g = (c.a == 255) ? c.g : div255_round(static_cast<uint32_t>(c.g) * c.a);
    const uint8_t b = (c.a == 255) ? c.b : div255_round(static_cast<uint32_t>(c.b) * c.a);
    for (int y = area.y0; y < area.y1; ++y) {
        fill_span_opaque(fb + (static_cast<size_t>(y) * w + area.x0) * 4, area.x1 - area.x0, r, g, b, c.a);
    }
}

inline void clear_rows(uint8_t* fb, int w, int y0, int y1, Color c) { clear_area(fb, w, {0, y0, w, y1}, c); }

struct RClip {
    ClipShape shape = ClipShape::Rect;
    float cx = 0.0f, cy = 0.0f, hx = 0.0f, hy = 0.0f;
    CornerRadii radii{};
    std::shared_ptr<const ClipGeo> geo; // pixel-space polygon vertices for Polygon
};

// Visible part of one pixel row: coverage comes from the rounded clips and, optionally, the
// rounded shape being drawn. Pixels in [f0, f1) are fully covered, so callers fill them as a span.
class RowClipper {
public:
    int x0 = 0, x1 = 0, f0 = 0, f1 = 0;

    RowClipper(const IClip& area, const std::vector<RClip>& clips, const RClip* shape = nullptr)
        : _area(area), _clips(clips), _shape(shape) {
        if ((shape || !clips.empty()) && !area.empty()) _cov.resize(static_cast<size_t>(area.x1 - area.x0));
    }

    bool row(int y) {
        x0 = f0 = _area.x0;
        x1 = f1 = _area.x1;
        if (_shape && !apply(*_shape, y)) return false;
        for (const RClip& c : _clips)
            if (!apply(c, y)) return false;
        return true;
    }
    // Coverage of a pixel in [x0, x1).
    uint32_t cov(int x) const { return (x >= f0 && x < f1) ? 255u : _cov[static_cast<size_t>(x - _area.x0)]; }

private:
    // Evaluates `coverage` outside [in0, in1) and merges it with what earlier shapes left.
    template <class F>
    bool merge(int out0, int out1, int in0, int in1, F coverage) {
        x0 = std::max(x0, out0);
        x1 = std::min(x1, out1);
        if (x0 >= x1) return false;
        const int of0 = std::clamp(f0, x0, x1), of1 = std::clamp(f1, of0, x1);
        int nf0 = std::clamp(std::max(of0, in0), x0, x1);
        int nf1 = std::clamp(std::min(of1, in1), x0, x1);
        if (nf0 >= nf1) nf0 = nf1 = of0;
        auto run = [&](int a, int b) {
            for (int x = a; x < b; ++x) {
                if (x >= in0 && x < in1) continue;
                uint8_t& c = _cov[static_cast<size_t>(x - _area.x0)];
                const uint8_t v = static_cast<uint8_t>(std::clamp(coverage(x), 0.0f, 1.0f) * 255.0f + 0.5f);
                c = (x >= of0 && x < of1) ? v : std::min(c, v);
            }
        };
        run(x0, nf0);
        run(nf1, x1);
        f0 = nf0;
        f1 = nf1;
        return true;
    }

    bool apply(const RClip& c, int y) {
        const float py = static_cast<float>(y) + 0.5f - c.cy;
        auto lo = [](float v) { return static_cast<int>(std::floor(std::clamp(v, -1e9f, 1e9f))); };
        auto hi = [](float v) { return static_cast<int>(std::ceil(std::clamp(v, -1e9f, 1e9f))); };
        switch (c.shape) {
        case ClipShape::Rect:
        case ClipShape::Circle: {
            const bool circle = c.shape == ClipShape::Circle;
            const float hx = c.hx, hy = circle ? c.hx : c.hy;
            const CornerRadii cr = circle ? CornerRadii::uniform(c.hx) : c.radii;
            const float ay = std::fabs(py);
            if (ay >= hy + 0.5f) return false;
            float out_l = -hx - 0.5f, in_l = -hx + 0.5f, out_r = hx + 0.5f, in_r = hx - 0.5f;
            bool none = ay > hy - 0.5f;
            const auto corner = [&](bool left, float rx, float ry, float y) {
                const float dy = y - (hy - ry); // > 0 in the rows of this corner
                if (!(dy > 0.0f && rx > 0.0f && ry > 0.0f)) return;
                const float mid = hx - rx, more = rx == ry ? 0.5f : 1.5f, less = rx == ry ? 0.5f : 1.0f;
                const auto extent = [&](float a, float b) { return mid + a * std::sqrt(std::max(0.0f, 1.0f - (dy * dy) / (b * b))); };
                const float o = extent(rx + more, ry + more);
                const float in = rx > less && ry - less > dy ? extent(rx - less, ry - less) : -1e9f;
                none = none || in <= -1e9f;
                if (left) {
                    out_l = std::max(out_l, -o);
                    in_l = std::max(in_l, -in);
                } else {
                    out_r = std::min(out_r, o);
                    in_r = std::min(in_r, in);
                }
            };
            corner(true, cr.tl, cr.tl_y, -py);
            corner(true, cr.bl, cr.bl_y, py);
            corner(false, cr.tr, cr.tr_y, -py);
            corner(false, cr.br, cr.br_y, py);
            return merge(lo(c.cx + out_l), hi(c.cx + out_r),
                         none ? 0 : hi(c.cx + in_l), none ? 0 : lo(c.cx + in_r), [&](int x) {
                return 0.5f - sd_rounded_box(static_cast<float>(x) + 0.5f - c.cx, py, hx, hy, cr);
            });
        }
        case ClipShape::Ellipse: {
            if (c.hx <= 1e-4f || c.hy <= 1e-4f || std::fabs(py) >= c.hy + 0.5f) return false;
            auto extent = [&](float grow) {
                const float rx = c.hx + grow, ry = c.hy + grow;
                if (rx <= 0.0f || ry <= 0.0f || std::fabs(py) >= ry) return -1.0f;
                return rx * std::sqrt(1.0f - (py * py) / (ry * ry));
            };
            const float in = extent(-1.0f), out = std::max(extent(1.5f), 1.0f);
            return merge(lo(c.cx - out), hi(c.cx + out),
                         in <= 0.0f ? 0 : hi(c.cx - in), in <= 0.0f ? 0 : lo(c.cx + in), [&](int x) {
                return 0.5f - ellipse_distance(static_cast<float>(x) + 0.5f - c.cx, py, c.hx, c.hy);
            });
        }
        case ClipShape::Polygon:
            if (!c.geo) return true;
            if (!polygon_row(*c.geo, y)) return false;
            return merge(_poly_x0, _poly_x1, 0, 0, [&](int x) { return _poly[static_cast<size_t>(x - _area.x0)]; });
        }
        return true;
    }

    // Exact horizontal coverage of four sample lines per row.
    bool polygon_row(const ClipGeo& g, int y) {
        constexpr int kLines = 4;
        const size_t n = g.poly.size();
        _poly.assign(_cov.size(), 0.0f);
        _poly_x0 = _area.x1;
        _poly_x1 = _area.x0;
        for (int s = 0; s < kLines; ++s) {
            const float sy = static_cast<float>(y) + (static_cast<float>(s) + 0.5f) / kLines;
            _xs.clear();
            for (size_t i = 0, j = n - 1; i < n; j = i++) {
                const auto& a = g.poly[j];
                const auto& b = g.poly[i];
                if ((a.second <= sy) == (b.second <= sy)) continue;
                _xs.emplace_back(a.first + (sy - a.second) / (b.second - a.second) * (b.first - a.first),
                                 b.second > a.second ? 1 : -1);
            }
            std::sort(_xs.begin(), _xs.end());
            int wind = 0;
            for (size_t i = 0; i + 1 < _xs.size(); ++i) {
                wind += g.even_odd ? 1 : _xs[i].second;
                if (g.even_odd ? !(wind & 1) : wind == 0) continue;
                const float a = std::max(_xs[i].first, static_cast<float>(_area.x0));
                const float b = std::min(_xs[i + 1].first, static_cast<float>(_area.x1));
                if (a >= b) continue;
                const int ia = static_cast<int>(a), ib = static_cast<int>(std::ceil(b));
                _poly_x0 = std::min(_poly_x0, ia);
                _poly_x1 = std::max(_poly_x1, ib);
                for (int x = ia; x < ib; ++x) {
                    const float l = std::max(a, static_cast<float>(x)), r = std::min(b, static_cast<float>(x + 1));
                    _poly[static_cast<size_t>(x - _area.x0)] += (r - l) / kLines;
                }
            }
        }
        return _poly_x0 < _poly_x1;
    }

    IClip _area;
    const std::vector<RClip>& _clips;
    const RClip* _shape;
    std::vector<uint8_t> _cov;
    std::vector<float> _poly;
    std::vector<std::pair<float, int>> _xs;
    int _poly_x0 = 0, _poly_x1 = 0;
};

RClip rounded_shape(const Rect& r, CornerRadii radii) {
    return {ClipShape::Rect, r.x + r.w * 0.5f, r.y + r.h * 0.5f, r.w * 0.5f, r.h * 0.5f, radii, nullptr};
}

RClip clip_shape(const Rect& box, const CornerRadii& radii, const ClipGeo* from, float scale, float shift_x, float shift_y) {
    if (!from) return rounded_shape(box, radii);
    RClip rc;
    rc.shape = from->shape;
    if (rc.shape == ClipShape::Polygon) {
        auto geo = std::make_shared<ClipGeo>();
        geo->shape = ClipShape::Polygon;
        geo->even_odd = from->even_odd;
        geo->poly.reserve(from->poly.size());
        for (const auto& pt : from->poly) geo->poly.emplace_back(pt.first * scale + shift_x, pt.second * scale + shift_y);
        rc.geo = std::move(geo);
    } else {
        rc.cx = from->cx * scale + shift_x;
        rc.cy = from->cy * scale + shift_y;
        rc.hx = from->rx * scale;
        rc.hy = from->ry * scale;
    }
    return rc;
}

// A pixel buffer with its clip stack. The colours are premultiplied, or opaque in the base surface.
struct Surface {
    uint8_t* fb = nullptr;
    int w = 0, h = 0;
    std::vector<uint8_t> own;
    // Maps command coordinates to pixels: x * scale + shift_x, y * scale + shift_y.
    float scale = 1.0f, shift_x = 0.0f, shift_y = 0.0f;
    std::vector<IClip> clips;
    std::vector<RClip> rclips;
    std::vector<bool>  clip_has_rc;
    // Where a finished offscreen surface goes in its parent.
    IClip  target{0, 0, 0, 0};
    double inv[9] = {1, 0, 0, 1, 0, 0, 0, 0, 1}; // parent pixel -> own pixel, as in Planar
    std::shared_ptr<const LayerParams> layer; // effects for the finished surface
    Rect   box; // the border box in command coordinates, for a <filter>
    int    reduce = 1; // factor by which the surface is larger than the output needs

    uint8_t* px_row(int y) { return fb + static_cast<size_t>(y) * static_cast<size_t>(w) * 4u; }
    const IClip& clip() const { return clips.back(); }
    Rect map(const Rect& r) const {
        return {r.x * scale + shift_x, r.y * scale + shift_y, r.w * scale, r.h * scale};
    }
};

void solid_row(uint8_t* row, const RowClipper& rc, Color c, uint8_t a) {
    auto edge = [&](int from, int to) {
        for (int x = from; x < to; ++x)
            blend_px(row + static_cast<size_t>(x) * 4u, c.r, c.g, c.b, div255_round(a * rc.cov(x)));
    };
    edge(rc.x0, rc.f0);
    blend_span_solid(row + static_cast<size_t>(rc.f0) * 4u, rc.f1 - rc.f0, c.r, c.g, c.b, a);
    edge(rc.f1, rc.x1);
}

// Composites premultiplied pixels `src`, whose first pixel belongs to rc.x0.
void premul_row(uint8_t* row, const RowClipper& rc, const uint8_t* src, uint32_t opacity, bool opaque) {
    auto edge = [&](int from, int to) {
        for (int x = from; x < to; ++x)
            over_premul_px(row + static_cast<size_t>(x) * 4u, src + static_cast<size_t>(x - rc.x0) * 4u,
                           div255_round(opacity * rc.cov(x)));
    };
    edge(rc.x0, rc.f0);
    const uint8_t* s = src + static_cast<size_t>(rc.f0 - rc.x0) * 4u;
    uint8_t* d = row + static_cast<size_t>(rc.f0) * 4u;
    const int n = rc.f1 - rc.f0;
    if (opaque && opacity == 255u) {
        if (n > 0) std::memcpy(d, s, static_cast<size_t>(n) * 4u);
    } else {
        for (int i = 0; i < n; ++i, s += 4, d += 4) over_premul_px(d, s, opacity);
    }
    edge(rc.f1, rc.x1);
}

// CSS `backdrop-filter`: replaces the shape by a filtered copy of what is below it.
void draw_backdrop(Surface& sf, const DrawCmd& cmd, Rect r, CornerRadii radii) {
    const uint32_t op = clamp_u8(std::clamp(cmd.opacity, 0.0f, 1.0f) * 255.0f);
    const float sigma = cmd.blur * sf.scale;
    if (r.empty() || (!cmd.layer && !(sigma >= 0.25f)) || op == 0) return;
    const IClip area = sf.clip().intersect(pixel_bounds(r));
    if (area.empty()) return;
    // CSS samples only inside the element, repeating its edge pixels.
    const int m = cmd.layer && has_svg_filter(cmd.layer->filters) ? static_cast<int>(std::ceil(filter_outset(cmd.layer->filters) * sf.scale)) : gfx::blur_reach(sigma);
    const IClip box = pixel_bounds(r).intersect({0, 0, sf.w, sf.h});
    const IClip src = box.intersect({area.x0 - m, area.y0 - m, area.x1 + m, area.y1 + m});
    const int bw = src.x1 - src.x0, bh = src.y1 - src.y0;
    std::vector<uint8_t> buf(static_cast<size_t>(bw) * static_cast<size_t>(bh) * 4u);
    for (int y = 0; y < bh; ++y)
        std::memcpy(buf.data() + static_cast<size_t>(y) * bw * 4u,
                    sf.px_row(src.y0 + y) + static_cast<size_t>(src.x0) * 4u, static_cast<size_t>(bw) * 4u);
    if (cmd.layer) apply_filters(buf.data(), bw, bh, cmd.layer->filters, Affine{sf.scale, 0, 0, sf.scale, -static_cast<float>(src.x0), -static_cast<float>(src.y0)}, true,
                                 {r.x / sf.scale, r.y / sf.scale, r.w / sf.scale, r.h / sf.scale});
    else gfx::blur(gfx::Surface::memory(buf.data(), bw, bh, gfx::Format::Rgba8), {sigma, sigma, gfx::Edge::Repeat});

    const CornerRadii cr = radii.fitted(r.w, r.h);
    const RClip shape = rounded_shape(r, cr);
    RowClipper rc(area, sf.rclips, cr.max_radius() >= 0.5f ? &shape : nullptr);
    for (int y = area.y0; y < area.y1; ++y) {
        if (!rc.row(y)) continue;
        uint8_t* d = sf.px_row(y) + static_cast<size_t>(rc.x0) * 4u;
        const uint8_t* s = buf.data() + (static_cast<size_t>(y - src.y0) * bw + static_cast<size_t>(rc.x0 - src.x0)) * 4u;
        for (int x = rc.x0; x < rc.x1; ++x, d += 4, s += 4) {
            const uint32_t c = div255_round(op * rc.cov(x));
            for (int k = 0; k < 4; ++k) d[k] = div255_round(s[k] * c + d[k] * (255u - c));
        }
    }
}

void draw_fill_rect(Surface& sf, Rect r, Color c, CornerRadii radii, float opacity) {
    const uint8_t a = clamp_u8(static_cast<float>(c.a) * opacity);
    if (a == 0 || r.empty()) return;
    const IClip area = sf.clip().intersect(pixel_bounds(r));
    if (area.empty()) return;
    const CornerRadii cr = radii.fitted(r.w, r.h);
    const RClip shape = rounded_shape(r, cr);
    RowClipper rc(area, sf.rclips, cr.max_radius() >= 0.5f ? &shape : nullptr);
    for (int y = area.y0; y < area.y1; ++y)
        if (rc.row(y)) solid_row(sf.px_row(y), rc, c, a);
}

void draw_shadow_rect(Surface& sf, const DrawCmd& cmd, Rect r, CornerRadii radii, float blur) {
    const float sigma = std::max(0.0f, blur) * 0.5f;
    const float base_a = static_cast<float>(cmd.color.a) * cmd.opacity;
    auto to_px = [](float v) { return static_cast<int>(std::clamp(v, -1e9f, 1e9f)); };

    if (cmd.shadow_inset) {
        const IClip area = sf.clip().intersect(pixel_bounds(r));
        if (area.empty() || base_a < 0.5f || r.empty()) return;
        const CornerRadii cr = radii.fitted(r.w, r.h);
        const float spread = cmd.shadow_spread * sf.scale;
        const float hole_w = std::max(0.0f, r.w - spread * 2.0f);
        const float hole_h = std::max(0.0f, r.h - spread * 2.0f);
        const float hole_hx = hole_w * 0.5f, hole_hy = hole_h * 0.5f;
        const float hole_cx = r.x + r.w * 0.5f + cmd.shadow_dx * sf.scale;
        const float hole_cy = r.y + r.h * 0.5f + cmd.shadow_dy * sf.scale;
        const CornerRadii hole_cr = cr.grown(-spread).fitted(hole_w, hole_h);

        const RClip shape = rounded_shape(r, cr);
        RowClipper rc(area, sf.rclips, cr.max_radius() >= 0.5f ? &shape : nullptr);

        const float reach = hole_cr.max_radius() + 3.0f * sigma + 1.0f;
        const int clear_x0 = std::clamp(to_px(std::ceil(hole_cx - hole_hx + reach)), area.x0, area.x1);
        const int clear_x1 = std::clamp(to_px(std::floor(hole_cx + hole_hx - reach)), clear_x0, area.x1);
        const int clear_y0 = to_px(std::ceil(hole_cy - hole_hy + reach));
        const int clear_y1 = to_px(std::floor(hole_cy + hole_hy - reach));
        const bool has_hole = (hole_hx > 0.0f && hole_hy > 0.0f);

        for (int y = area.y0; y < area.y1; ++y) {
            if (!rc.row(y)) continue;
            const bool y_clear = has_hole && y >= clear_y0 && y < clear_y1;
            const float py = static_cast<float>(y) + 0.5f - hole_cy;
            uint8_t* d = sf.px_row(y);
            for (int x = rc.x0; x < rc.x1; ++x) {
                if (y_clear && x >= clear_x0 && x < clear_x1) {
                    x = std::min(rc.x1, clear_x1) - 1;
                    continue;
                }
                const float hole_cov = has_hole
                    ? shadow_coverage(static_cast<float>(x) + 0.5f - hole_cx, py, hole_hx, hole_hy, hole_cr, sigma)
                    : 0.0f;
                const uint8_t a = clamp_u8(base_a * (1.0f - hole_cov));
                if (a > 0) {
                    blend_px(d + static_cast<size_t>(x) * 4u, cmd.color.r, cmd.color.g, cmd.color.b,
                             div255_round(a * rc.cov(x)));
                }
            }
        }
        return;
    }

    const float ext = shadow_extent(blur);
    const IClip area = sf.clip().intersect(pixel_bounds({r.x - ext, r.y - ext, r.w + ext * 2.0f, r.h + ext * 2.0f}));
    if (area.empty() || !shadow_visible(r.w, r.h, blur, base_a)) return;

    const float cx = r.x + r.w * 0.5f, cy = r.y + r.h * 0.5f;
    const float hx = r.w * 0.5f, hy = r.h * 0.5f;
    const CornerRadii cr = radii.fitted(r.w, r.h);
    const float reach = cr.max_radius() + 3.0f * sigma + 1.0f; // beyond this from an edge the coverage is constant
    const int flat0 = std::clamp(to_px(std::ceil(r.x + reach)), area.x0, area.x1);
    const int flat1 = std::clamp(to_px(std::floor(r.x + r.w - reach)), flat0, area.x1);
    const int flat_y0 = to_px(std::ceil(r.y + reach)), flat_y1 = to_px(std::floor(r.y + r.h - reach));

    RowClipper rc(area, sf.rclips);
    std::vector<uint8_t> line(static_cast<size_t>(area.x1 - area.x0));
    bool line_flat = false; // `line` holds a row from the middle, which all look the same

    // The box itself: its coverage only changes along a row next to the sides
    const Rect cut = snap_rect(sf.map(cmd.shadow_cut));
    const CornerRadii cut_r = cmd.shadow_cut_radii.scaled(sf.scale).fitted(cut.w, cut.h);
    const IClip cut_px = area.intersect(pixel_bounds(cut));
    const float cut_side = cut_r.max_radius() + 1.0f;
    const int cut_mid0 = std::clamp(to_px(std::ceil(cut.x + cut_side)), cut_px.x0, std::max(cut_px.x0, cut_px.x1));
    const int cut_mid1 = std::clamp(to_px(std::floor(cut.x + cut.w - cut_side)), cut_mid0, std::max(cut_mid0, cut_px.x1));
    std::vector<uint8_t> cut_line;
    for (int y = area.y0; y < area.y1; ++y) {
        if (!rc.row(y)) continue;
        const bool flat = y >= flat_y0 && y < flat_y1;
        if (!flat || !line_flat) {
            const float py = static_cast<float>(y) + 0.5f - cy;
            auto eval = [&](int from, int to) {
                for (int x = from; x < to; ++x)
                    line[static_cast<size_t>(x - area.x0)] =
                        clamp_u8(base_a * shadow_coverage(static_cast<float>(x) + 0.5f - cx, py, hx, hy, cr, sigma));
            };
            eval(area.x0, flat0);
            if (flat1 > flat0) {
                eval(flat0, flat0 + 1);
                std::fill(line.begin() + (flat0 - area.x0), line.begin() + (flat1 - area.x0),
                          line[static_cast<size_t>(flat0 - area.x0)]);
            }
            eval(flat1, area.x1);
            line_flat = flat;
        }
        const bool is_cut = !cut.empty() && !cut_px.empty() && y >= cut_px.y0 && y < cut_px.y1;
        if (is_cut) {
            cut_line = line;
            const float py = static_cast<float>(y) + 0.5f - (cut.y + cut.h * 0.5f);
            auto left = [&](int x) {
                return 1.0f - shadow_coverage(static_cast<float>(x) + 0.5f - (cut.x + cut.w * 0.5f), py, cut.w * 0.5f, cut.h * 0.5f, cut_r, 0.0f);
            };
            const float mid = cut_mid1 > cut_mid0 ? left(cut_mid0) : 0.0f;
            for (int x = cut_px.x0; x < cut_px.x1; ++x) {
                uint8_t& v = cut_line[static_cast<size_t>(x - area.x0)];
                v = clamp_u8(static_cast<float>(v) * (x >= cut_mid0 && x < cut_mid1 ? mid : left(x)));
            }
        }
        uint8_t* d = sf.px_row(y);
        const int s0 = std::max(flat0, rc.f0), s1 = is_cut ? s0 : std::min(flat1, rc.f1);
        for (int x = rc.x0; x < rc.x1; ++x) {
            const uint8_t a = (is_cut ? cut_line : line)[static_cast<size_t>(x - area.x0)];
            if (!a) continue;
            if (x == s0 && s1 > s0) {
                blend_span_solid(d + static_cast<size_t>(x) * 4u, s1 - s0, cmd.color.r, cmd.color.g, cmd.color.b, a);
                x = s1 - 1;
                continue;
            }
            blend_px(d + static_cast<size_t>(x) * 4u, cmd.color.r, cmd.color.g, cmd.color.b, div255_round(a * rc.cov(x)));
        }
    }
}

void draw_gradient(Surface& sf, const DrawCmd& cmd, Rect r, CornerRadii radii) {
    if (!cmd.gradient || cmd.gradient->stops.empty() || r.empty()) return;
    const uint32_t op = clamp_u8(std::clamp(cmd.opacity, 0.0f, 1.0f) * 255.0f);
    const IClip area = sf.clip().intersect(pixel_bounds(r));
    if (area.empty() || op == 0) return;
    const GpuGradientParams& gp = *cmd.gradient;
    std::vector<GradientRamp::Stop> stops;
    for (const GpuGradientStop& st : gp.stops) stops.push_back({st.position, st.color});

    const float inv_scale = 1.0f / std::max(1e-4f, sf.scale);
    const float ldx = gp.x1 - gp.x0, ldy = gp.y1 - gp.y0;
    float length = std::hypot(ldx, ldy);
    if (gp.kind == GpuGradientKind::Radial) length = std::max(gp.x1, gp.y1);
    else if (gp.kind == GpuGradientKind::Conic) length = 3.2f * (std::fabs(r.w) + std::fabs(r.h)) * inv_scale;
    const GradientRamp ramp(stops, gp.repeating ? GradientRamp::Spread::Repeat : GradientRamp::Spread::Pad,
                            length * sf.scale);

    const float inv_len2 = 1.0f / std::max(ldx * ldx + ldy * ldy, 1e-6f);
    const float dt = ldx * inv_len2 * inv_scale;
    const float inv_rx = 1.0f / std::max(gp.x1, 1e-4f), inv_ry = 1.0f / std::max(gp.y1, 1e-4f);
    constexpr float kInvTwoPi = 0.15915494309189535f;

    const CornerRadii cr = radii.fitted(r.w, r.h);
    const RClip shape = rounded_shape(r, cr);
    RowClipper rc(area, sf.rclips, cr.max_radius() >= 0.5f ? &shape : nullptr);
    std::vector<uint8_t> line(static_cast<size_t>(area.x1 - area.x0) * 4u);
    // A gradient without vertical change has the same colours in every row.
    const bool same_rows = gp.kind == GpuGradientKind::Linear && std::fabs(ldy) < 1e-6f;
    int have0 = 0, have1 = 0;

    for (int y = area.y0; y < area.y1; ++y) {
        if (!rc.row(y)) continue;
        const float ly = (static_cast<float>(y) + 0.5f - r.y) * inv_scale;
        uint8_t* s = line.data();
        const int cnt = rc.x1 - rc.x0;
        const float lx0 = (static_cast<float>(rc.x0) + 0.5f - r.x) * inv_scale;
        if (gp.kind == GpuGradientKind::Linear) {
            const float t0 = ((lx0 - gp.x0) * ldx + (ly - gp.y0) * ldy) * inv_len2;
            if (std::fabs(dt) * static_cast<float>(cnt) < 1e-6f) {
                const uint8_t* c = ramp.at(t0);
                fill_span_opaque(s, cnt, c[0], c[1], c[2], c[3]);
            } else if (!same_rows || have0 != rc.x0 || have1 != rc.x1) {
                for (int i = 0; i < cnt; ++i) std::memcpy(s + static_cast<size_t>(i) * 4u, ramp.at(t0 + dt * static_cast<float>(i)), 4);
                have0 = rc.x0;
                have1 = rc.x1;
            }
        } else {
            const float dy = ly - gp.y0;
            for (int i = 0; i < cnt; ++i) {
                const float dx = lx0 + static_cast<float>(i) * inv_scale - gp.x0;
                float t;
                if (gp.kind == GpuGradientKind::Radial) {
                    t = std::sqrt(dx * inv_rx * dx * inv_rx + dy * inv_ry * dy * inv_ry);
                } else {
                    t = (std::atan2(dx, -dy) - gp.x1) * kInvTwoPi;
                    t -= std::floor(t);
                }
                std::memcpy(s + static_cast<size_t>(i) * 4u, ramp.at(t), 4);
            }
        }
        premul_row(sf.px_row(y), rc, s, op, ramp.opaque());
    }
}

// Half width of the row `py` from the centre of a box (half size hx, hy, corner radius r)
// that keeps at least 2 pixels to its edge, or a negative value.
float inside_half_width(float hx, float hy, float r, float py) {
    constexpr float kMargin = 2.0f;
    const float ex = hx - kMargin, ey = hy - kMargin, er = std::max(0.0f, std::min(r, std::min(hx, hy)) - kMargin);
    const float ay = std::fabs(py);
    if (ex <= 0.0f || ay >= ey) return -1.0f;
    const float dy = ay - (ey - er);
    return ex - er + (dy > 0.0f ? std::sqrt(std::max(0.0f, er * er - dy * dy)) : er);
}

void draw_border_ring(Surface& sf, const DrawCmd& cmd, Rect r, CornerRadii radii, float bt, float br, float bb, float bl) {
    const IClip area = sf.clip().intersect(pixel_bounds(r));
    if (area.empty()) return;
    const float hx = r.w * 0.5f, hy = r.h * 0.5f, cx = r.x + hx, cy = r.y + hy;
    const BorderInner in = border_inner(r, radii, bt, br, bb, bl);
    auto to_px = [](float v) { return static_cast<int>(std::clamp(v, -1e9f, 1e9f)); };
    // Between these columns only the top and bottom sides are visible, in one colour per row.
    const float max_l = std::max({radii.tl, radii.bl, bl});
    const float max_r = std::max({radii.tr, radii.br, br});
    const float max_t = std::max({radii.tl_y, radii.tr_y, bt});
    const float max_b = std::max({radii.bl_y, radii.br_y, bb});
    const int flat0 = std::clamp(to_px(std::ceil(r.x + max_l + 1.0f)), area.x0, area.x1);
    const int flat1 = std::clamp(to_px(std::floor(r.x + r.w - max_r - 1.0f)), flat0, area.x1);
    const int flat_y0 = to_px(std::ceil(r.y + max_t + 1.0f));
    const int flat_y1 = to_px(std::floor(r.y + r.h - max_b - 1.0f));

    // With one radius for all corners, outside and inside, both distances are exact, and
    // points 2 pixels inside both shapes are covered by both, which leaves no border.
    auto uniform = [](const CornerRadii& c) { return c.tl == c.tr && c.tl == c.br && c.tl == c.bl; };
    const bool hollow = in.hx > 0.0f && in.hy > 0.0f && uniform(radii) && uniform(in.radii);

    RowClipper rc(area, sf.rclips);
    for (int y = area.y0; y < area.y1; ++y) {
        if (!rc.row(y)) continue;
        uint8_t* d = sf.px_row(y);
        const float py = static_cast<float>(y) + 0.5f - cy;
        auto color_at = [&](int x) -> Color {
            const float px = static_cast<float>(x) + 0.5f - cx;
            float cov = std::clamp(0.5f - sd_rounded_box(px, py, hx, hy, radii), 0.0f, 1.0f);
            if (cov > 0.0f && in.hx > 0.0f && in.hy > 0.0f)
                cov -= std::clamp(0.5f - sd_rounded_box(px - in.ox, py - in.oy, in.hx, in.hy, in.radii), 0.0f, 1.0f);
            if (cov <= 0.0f) return Color::clear();
            Color c = border_color_at(cmd, px, py, hx, hy, bt, br, bb, bl);
            c.a = clamp_u8(static_cast<float>(c.a) * std::min(cov, 1.0f) * cmd.opacity);
            return c;
        };
        // Pixels well inside the padding box have no border: skip them.
        int hole0 = 0, hole1 = 0;
        if (hollow) {
            const float lo = std::max(-inside_half_width(hx, hy, radii.tl, py), in.ox - inside_half_width(in.hx, in.hy, in.radii.tl, py - in.oy));
            const float hi = std::min(inside_half_width(hx, hy, radii.tl, py), in.ox + inside_half_width(in.hx, in.hy, in.radii.tl, py - in.oy));
            if (lo < hi) {
                hole0 = to_px(std::floor(lo + cx - 0.5f)) + 1;
                hole1 = to_px(std::ceil(hi + cx - 0.5f));
            }
        }
        auto run = [&](int from, int to) {
            for (int x = std::max(from, rc.x0); x < std::min(to, rc.x1); ++x) {
                if (x >= hole0 && x < hole1) {
                    x = hole1 - 1;
                    continue;
                }
                const Color c = color_at(x);
                if (c.a) blend_px(d + static_cast<size_t>(x) * 4u, c.r, c.g, c.b, div255_round(c.a * rc.cov(x)));
            }
        };
        run(area.x0, flat0);
        const int s0 = std::max(flat0, rc.x0), s1 = std::min(flat1, rc.x1);
        if (s0 < s1 && (y < flat_y0 || y >= flat_y1)) {
            const Color c = color_at(flat0);
            const int f0 = std::clamp(rc.f0, s0, s1), f1 = std::clamp(rc.f1, f0, s1);
            for (int x = s0; x < s1; ++x) {
                if (x == f0 && f1 > f0) {
                    blend_span_solid(d + static_cast<size_t>(x) * 4u, f1 - f0, c.r, c.g, c.b, c.a);
                    x = f1 - 1;
                    continue;
                }
                blend_px(d + static_cast<size_t>(x) * 4u, c.r, c.g, c.b, div255_round(c.a * rc.cov(x)));
            }
        }
        run(flat1, area.x1);
    }
}

void draw_border_rect(Surface& sf, const DrawCmd& cmd, Rect r, CornerRadii radii) {
    if (cmd.border_style == BorderStyle::None || r.empty() || cmd.opacity <= 0.0f) return;
    const float bt = snap_width(cmd.bt * sf.scale), br = snap_width(cmd.br * sf.scale);
    const float bb = snap_width(cmd.bb * sf.scale), bl = snap_width(cmd.bl * sf.scale);
    const bool visible = (bt > 0.0f && !cmd.ct.transparent()) || (br > 0.0f && !cmd.cr.transparent()) ||
                         (bb > 0.0f && !cmd.cb.transparent()) || (bl > 0.0f && !cmd.cl.transparent());
    if (!visible) return;
    const CornerRadii cr = radii.fitted(r.w, r.h);
    if (cmd.border_style == BorderStyle::Solid) {
        if (border_needs_ring(cmd, cr)) {
            draw_border_ring(sf, cmd, r, cr, bt, br, bb, bl);
            return;
        }
        const float mid = std::max(0.0f, r.h - bt - bb);
        draw_fill_rect(sf, {r.x, r.y, r.w, bt}, cmd.ct, CornerRadii::zero(), cmd.opacity);
        draw_fill_rect(sf, {r.x, r.y + r.h - bb, r.w, bb}, cmd.cb, CornerRadii::zero(), cmd.opacity);
        draw_fill_rect(sf, {r.x, r.y + bt, bl, mid}, cmd.cl, CornerRadii::zero(), cmd.opacity);
        draw_fill_rect(sf, {r.x + r.w - br, r.y + bt, br, mid}, cmd.cr, CornerRadii::zero(), cmd.opacity);
        return;
    }

    const bool dotted = cmd.border_style == BorderStyle::Dotted;
    const bool uniform = bt > 0.0f && std::fabs(bt - br) < 0.25f && std::fabs(bt - bb) < 0.25f &&
                         std::fabs(bt - bl) < 0.25f && cmd.ct == cmd.cr && cmd.ct == cmd.cb && cmd.ct == cmd.cl;
    if (cr.max_radius() >= 0.5f && uniform) {
        const uint8_t a = clamp_u8(static_cast<float>(cmd.ct.a) * cmd.opacity);
        for (const auto& dash : rounded_border_dashes(r, cr, bt, dotted)) {
            auto geo = std::make_shared<ClipGeo>();
            float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
            auto add = [&](float x, float y) {
                geo->poly.emplace_back(x, y);
                x0 = std::min(x0, x); x1 = std::max(x1, x);
                y0 = std::min(y0, y); y1 = std::max(y1, y);
            };
            for (const RingPoint& p : dash) add(p.ox, p.oy);
            for (size_t i = dash.size(); i-- > 0;) add(dash[i].ix, dash[i].iy);
            const IClip area = sf.clip().intersect(pixel_bounds({x0, y0, x1 - x0, y1 - y0}));
            if (area.empty()) continue;
            RClip shape;
            shape.shape = ClipShape::Polygon;
            shape.geo = std::move(geo);
            RowClipper rc(area, sf.rclips, &shape);
            for (int y = area.y0; y < area.y1; ++y)
                if (rc.row(y)) solid_row(sf.px_row(y), rc, cmd.ct, a);
        }
        return;
    }
    if (cr.max_radius() >= 0.5f) sf.rclips.push_back(rounded_shape(r, cr));
    const IClip& clip = sf.clip();
    auto draw_edge = [&](Rect er, Color ec, bool horiz, float bw) {
        if (bw <= 0.0f || ec.transparent()) return;
        const float seg = dotted ? std::max(1.5f, bw) : std::max(4.0f, bw * 3.0f);
        const float step = dotted ? std::max(3.0f, bw * 2.5f) : std::max(7.0f, bw * 5.0f);
        const float len = horiz ? er.w : er.h;
        if (!std::isfinite(len) || len <= 0.0f) return;
        // Starts at the first visible dash, so huge boxes cost no more than what is on screen.
        const float vis_lo = horiz ? (static_cast<float>(clip.x0) - er.x) : (static_cast<float>(clip.y0) - er.y);
        const float vis_hi = horiz ? (static_cast<float>(clip.x1) - er.x) : (static_cast<float>(clip.y1) - er.y);
        const float end_p = std::min(len, vis_hi);
        if (end_p <= 0.0f || vis_lo >= len) return;
        for (float p = vis_lo > 0.0f ? std::floor(vis_lo / step) * step : 0.0f; p < end_p; p += step) {
            if (p + step <= p) break;
            const float d = std::min(seg, len - p);
            const Rect dr = horiz ? Rect{er.x + p, er.y, d, er.h} : Rect{er.x, er.y + p, er.w, d};
            draw_fill_rect(sf, dr, ec, dotted ? CornerRadii::uniform(bw * 0.5f) : CornerRadii::zero(), cmd.opacity);
        }
    };
    draw_edge({r.x, r.y, r.w, bt}, cmd.ct, true, bt);
    draw_edge({r.x, r.y + r.h - bb, r.w, bb}, cmd.cb, true, bb);
    draw_edge({r.x, r.y, bl, r.h}, cmd.cl, false, bl);
    draw_edge({r.x + r.w - br, r.y, br, r.h}, cmd.cr, false, br);
    if (cr.max_radius() >= 0.5f) sf.rclips.pop_back();
}

// Draws a glyph `k` times as large, with its origin at (x, y).
void draw_scaled_glyph(Surface& sf, const GlyphBitmap& g, float x, float y, float k, Color c, uint8_t text_a) {
    const Rect r{x + static_cast<float>(g.bearing_x) * k, y - static_cast<float>(g.bearing_y) * k, static_cast<float>(g.width) * k,
                 static_cast<float>(g.height) * k};
    const IClip area = sf.clip().intersect(pixel_bounds(r));
    if (area.empty() || g.alpha.empty()) return;
    std::vector<uint8_t> pixels, row(static_cast<size_t>(area.x1 - area.x0) * 4u);
    const uint8_t* src = g.color ? g.color->rgba.data() : nullptr;
    if (!src) {
        pixels.resize(g.alpha.size() * 4u);
        for (size_t i = 0; i < g.alpha.size(); ++i) {
            const uint8_t px[4] = {c.r, c.g, c.b, g.alpha[i]};
            std::memcpy(pixels.data() + i * 4u, px, 4);
        }
        src = pixels.data();
    }
    ImageSampler sampler(src, g.width, g.height, false);
    sampler.set_edges(ImageSampler::Edge::Transparent, ImageSampler::Edge::Transparent);
    const double step = 1.0 / static_cast<double>(k);
    RowClipper rc(area, sf.rclips);
    for (int py = area.y0; py < area.y1; ++py) {
        if (!rc.row(py)) continue;
        sampler.row((rc.x0 + 0.5 - r.x) * step, (py + 0.5 - r.y) * step, step, 0.0, rc.x1 - rc.x0, row.data());
        uint8_t* dst = sf.px_row(py) + static_cast<size_t>(rc.x0) * 4u;
        const uint8_t* s = row.data();
        for (int px = rc.x0; px < rc.x1; ++px, dst += 4, s += 4) {
            const uint32_t cov = div255_round(static_cast<uint32_t>(text_a) * rc.cov(px));
            if (!s[3] || !cov) continue;
            const uint32_t rest = 255u - div255_round(s[3] * cov);
            for (int i = 0; i < 4; ++i) dst[i] = static_cast<uint8_t>(std::min<uint32_t>(255u, div255_round(s[i] * cov) + div255_round(dst[i] * rest)));
        }
    }
}

void draw_text(Surface& sf, const DrawCmd& cmd, FontEngine& fonts, Rect r, float font_size) {
    const uint8_t text_a = clamp_u8(static_cast<float>(cmd.color.a) * cmd.opacity);
    if (text_a == 0 || cmd.text.empty()) return;
    const IClip& clip = sf.clip();

    const FontMetrics fm = fonts.metrics(cmd.font_family, font_size, cmd.font_weight, cmd.font_italic,
                                         cmd.font_families.get());
    float leading = (r.h - (fm.ascent + fm.descent)) * 0.5f;
    if (sf.scale == 1.0f) leading = std::floor(leading); // as in the layout
    const float baseline = r.y + leading + fm.ascent;
    const int baseline_i = static_cast<int>(snap_px(baseline));
    const bool has_rclip = !sf.rclips.empty();
    const TextLinePieces lines = text_line_pieces(cmd, {r.x, baseline, fm.ascent, font_size, sf.scale, true}, fonts);
    for (const LinePiece& p : lines.below) draw_fill_rect(sf, p.rect, p.color, CornerRadii::uniform(p.radius), cmd.opacity);
    const float k = font_size / std::clamp(font_size, kMinGlyphPx, kMaxGlyphPx);

    auto glyphs = fonts.shape_text(cmd.text, cmd.font_family, font_size, cmd.font_weight, cmd.font_italic, cmd.font_families.get(), cmd.flow);
    space_glyphs(glyphs, cmd.text, cmd.spacing(), sf.scale);
    for (const ShapedGlyph& sg : glyphs) {
        const GlyphBitmap& g = fonts.glyph(sg.codepoint, cmd.font_family, font_size, cmd.font_weight, cmd.font_italic,
                                           cmd.font_families.get());
        const float pen_x = r.x + sg.x + sg.dx;
        const int up = static_cast<int>(snap_px(sg.dy));
        if (k != 1.0f) {
            draw_scaled_glyph(sf, g, snap_px(pen_x), static_cast<float>(baseline_i - up), k, cmd.color, text_a);
            continue;
        }
        const int gx = static_cast<int>(snap_px(pen_x)) + g.bearing_x;
        const int gy = baseline_i - up - g.bearing_y;
        const IClip area = clip.intersect({gx, gy, gx + g.width, gy + g.height});
        if (area.empty() || g.alpha.empty()) continue;

        RowClipper rc(area, sf.rclips);
        for (int y = area.y0; y < area.y1; ++y) {
            if (!rc.row(y)) continue;
            const size_t row = static_cast<size_t>(y - gy) * static_cast<size_t>(g.width);
            uint8_t* dst = sf.px_row(y) + static_cast<size_t>(rc.x0) * 4u;
            for (int x = rc.x0; x < rc.x1; ++x, dst += 4) {
                const size_t i = row + static_cast<size_t>(x - gx);
                uint32_t a = g.alpha[i];
                if (!a) continue;
                if (text_a != 255) a = div255_round(a * text_a);
                if (has_rclip) a = div255_round(a * rc.cov(x));
                if (!a) continue;
                const uint8_t* own = g.color ? g.color->rgba.data() + i * 4u : nullptr;
                if (own) blend_px(dst, own[0], own[1], own[2], a);
                else blend_px(dst, cmd.color.r, cmd.color.g, cmd.color.b, a);
            }
        }
    }

    for (const LinePiece& p : lines.above) draw_fill_rect(sf, p.rect, p.color, CornerRadii::uniform(p.radius), cmd.opacity);
}

// Applies the per-image colour filters to premultiplied pixels.
void filter_image_row(const DrawCmd& cmd, uint8_t* px, int n) {
    for (int i = 0; i < n; ++i, px += 4) {
        const float a = px[3];
        if (a <= 0.0f) continue;
        float c[3] = {static_cast<float>(px[0]), static_cast<float>(px[1]), static_cast<float>(px[2])};
        for (float& v : c) v += (a - 2.0f * v) * cmd.filter_invert;
        const float lum = 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
        for (int k = 0; k < 3; ++k) {
            const float v = (c[k] + (lum - c[k]) * cmd.filter_grayscale) * cmd.filter_brightness;
            px[k] = clamp_u8(std::min(v, a));
        }
    }
}

void draw_image(Surface& sf, const DrawCmd& cmd, Rect dst, CornerRadii radii) {
    if (!cmd.image || dst.empty()) return;
    const Image& img = *cmd.image;
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(img.pixels_mu);
#endif
    img.stamp_paint();
    if (!img.restore_unlocked()) return;
    const uint32_t op = clamp_u8(std::clamp(cmd.opacity, 0.0f, 1.0f) * 255.0f);
    if (op == 0) return;
    const ImagePlacement pl = place_image(cmd, sf.map(cmd.tile), dst);
    if (pl.area.empty() || pl.cell.empty()) return;
    const IClip area = sf.clip().intersect(pixel_bounds(pl.area));
    if (area.empty()) return;

    const double iw = img.width, ih = img.height;
    const double du = (pl.u1 - pl.u0) * iw / pl.cell.w, dv = (pl.v1 - pl.v0) * ih / pl.cell.h;
    ImageSampler smp(img, std::max(du, dv));
    if (!smp.valid()) return;
    smp.set_edges(cmd.repeat_x ? ImageSampler::Edge::Repeat : ImageSampler::Edge::Clamp,
                  cmd.repeat_y ? ImageSampler::Edge::Repeat : ImageSampler::Edge::Clamp);
    const bool filtered = cmd.filter_invert > 0.001f || cmd.filter_grayscale > 0.001f ||
                          std::fabs(cmd.filter_brightness - 1.0f) > 0.01f;

    const CornerRadii cr = radii.fitted(pl.area.w, pl.area.h);
    const RClip shape = rounded_shape(pl.area, cr);
    RowClipper rc(area, sf.rclips, cr.max_radius() >= 0.5f ? &shape : nullptr);
    std::vector<uint8_t> line(static_cast<size_t>(area.x1 - area.x0) * 4u);
    for (int y = area.y0; y < area.y1; ++y) {
        if (!rc.row(y)) continue;
        const double u = pl.u0 * iw + (rc.x0 + 0.5 - pl.cell.x) * du;
        const double v = pl.v0 * ih + (y + 0.5 - pl.cell.y) * dv;
        const bool opaque = smp.row(u, v, du, 0.0, rc.x1 - rc.x0, line.data());
        if (filtered) filter_image_row(cmd, line.data(), rc.x1 - rc.x0);
        premul_row(sf.px_row(y), rc, line.data(), op, opaque);
    }
}

void luminance_to_alpha(uint8_t* px, size_t n) {
    for (size_t i = 0; i < n; ++i, px += 4) {
        const uint32_t y = (px[0] * 13933u + px[1] * 46871u + px[2] * 4732u + 32768u) >> 16;
        px[0] = px[1] = px[2] = 0;
        px[3] = static_cast<uint8_t>(std::min(y, 255u));
    }
}

// Porter-Duff operators for a premultiplied row; partly covered pixels keep a part of what they were.
void composite_row(uint8_t* row, const RowClipper& rc, const uint8_t* src, uint32_t opacity, LayerComposite op) {
    for (int x = rc.x0; x < rc.x1; ++x) {
        const uint32_t cov = rc.cov(x);
        if (cov == 0) continue;
        const uint8_t* s = src + static_cast<size_t>(x - rc.x0) * 4u;
        uint8_t* d = row + static_cast<size_t>(x) * 4u;
        const uint32_t sa = div255_round(s[3] * opacity), inv_da = 255u - d[3];
        for (int c = 0; c < 4; ++c) {
            const uint32_t sc = div255_round(s[c] * opacity);
            uint32_t v = 0;
            if (op != LayerComposite::DstIn) v = div255_round(sc * inv_da);
            if (op == LayerComposite::DstIn) v = div255_round(d[c] * sa);
            else if (op == LayerComposite::Xor) v = std::min(255u, v + div255_round(d[c] * (255u - sa)));
            d[c] = static_cast<uint8_t>(cov == 255u ? v : div255_round(v * cov + d[c] * (255u - cov)));
        }
    }
}

// Reads premultiplied pixels seen in perspective. Farther parts come from smaller copies.
class TiltedSampler {
public:
    TiltedSampler(const std::vector<uint8_t>& px, int w, int h, const double inv[9]) : _inv(inv) { _levels.push_back({&px, {}, w, h}); }

    bool row(double px, double py, int n, uint8_t* out) {
        constexpr int kSpan = 16; // straight between its ends, after a check
        bool opaque = true;
        for (int i = 0; i < n;) {
            int len = std::min(kSpan, n - i);
            Point a, b, mid;
            const bool seen = at(px + i, py, a);
            while (len > 1 && seen) {
                if (at(px + i + len, py, b) && at(px + i + len * 0.5, py, mid) &&
                    std::fabs((a.x + b.x) * 0.5 - mid.x) < 0.1 && std::fabs((a.y + b.y) * 0.5 - mid.y) < 0.1) break;
                len /= 2;
            }
            uint8_t* to = out + static_cast<size_t>(i) * 4u;
            if (!seen) {
                std::memset(to, 0, 4);
                opaque = false;
                ++i;
                continue;
            }
            if (len == 1 && !at(px + i + 1, py, b)) b = a;
            const double dx = (b.x - a.x) / len, dy = (b.y - a.y) / len;
            Point down;
            double step = std::hypot(dx, dy);
            if (at(px + i, py + 1.0, down)) step = std::max(step, std::hypot(down.x - a.x, down.y - a.y));
            const Level& l = level(ImageSampler::level_for(step));
            const double fx = static_cast<double>(l.w) / _levels[0].w, fy = static_cast<double>(l.h) / _levels[0].h;
            ImageSampler smp(l.px->data(), l.w, l.h, true);
            smp.set_edges(ImageSampler::Edge::Transparent, ImageSampler::Edge::Transparent);
            opaque &= smp.row(a.x * fx, a.y * fy, dx * fx, dy * fy, len, to);
            i += len;
        }
        return opaque;
    }

private:
    struct Point { double x = 0.0, y = 0.0; };
    struct Level {
        const std::vector<uint8_t>* px = nullptr;
        std::shared_ptr<const std::vector<uint8_t>> own;
        int w = 0, h = 0;
    };

    bool at(double x, double y, Point& p) const {
        const double w = _inv[6] * x + _inv[7] * y + _inv[8];
        if (!(w > 0.0)) return false; // behind the viewer
        p = {(_inv[0] * x + _inv[2] * y + _inv[4]) / w, (_inv[1] * x + _inv[3] * y + _inv[5]) / w};
        return std::fabs(p.x) < 1e6 && std::fabs(p.y) < 1e6;
    }

    const Level& level(int n) {
        while (static_cast<int>(_levels.size()) <= n && (_levels.back().w > 1 || _levels.back().h > 1)) {
            const Level& last = _levels.back();
            const int w = std::max(1, last.w / 2), h = std::max(1, last.h / 2);
            auto px = std::make_shared<const std::vector<uint8_t>>(area_downscale_premul(last.px->data(), last.w, last.h, true, w, h));
            const auto* raw = px.get();
            _levels.push_back({raw, std::move(px), w, h});
        }
        return _levels[std::min(static_cast<size_t>(n), _levels.size() - 1)];
    }

    const double* _inv;
    std::vector<Level> _levels;
};

// Rasterises command lists. Offscreen groups live on a heap stack, so nesting depth is unlimited.
class Interpreter {
public:
    Interpreter(const std::vector<DrawCmd>& cmds, const DisplayIndex& index, FontEngine* fonts)
        : _cmds(cmds), _index(index), _fonts(fonts) {}

    // Composites this layer without its opacity and blend mode, which the caller applies.
    void set_plain_layer(const LayerParams* layer) { _plain = layer; }

    void run(uint8_t* fb, int w, int h, const IClip& clip, float scale, float shift_x, float shift_y,
             size_t begin = 0, size_t end = SIZE_MAX) {
        if (!fb || w <= 0 || h <= 0) return;
        _surfaces.emplace_back();
        Surface& base = _surfaces.back();
        base.fb = fb;
        base.w = w;
        base.h = h;
        base.scale = scale;
        base.shift_x = shift_x;
        base.shift_y = shift_y;
        base.clips.push_back(clip.intersect({0, 0, w, h}));
        base.clip_has_rc.push_back(false);
        end = std::min(end, _cmds.size());
        for (size_t i = begin; i < end; ++i) {
            const DrawCmd& cmd = _cmds[i];
            if (_culled_clips > 0) {
                if (cmd.op == DrawOp::PushClip) ++_culled_clips;
                else if (cmd.op == DrawOp::PopClip) --_culled_clips;
                else if (cmd.op == DrawOp::PushTransform || cmd.op == DrawOp::PushLayer) i = _index.group_at(i)->end;
                else if (cmd.op == DrawOp::PopTransform || cmd.op == DrawOp::PopLayer) { _culled_clips = 0; pop_group(); }
                continue;
            }
            switch (cmd.op) {
            case DrawOp::PushTransform: {
                const GroupInfo& g = *_index.group_at(i);
                if (!push_transform(cmd, g)) i = g.end;
                break;
            }
            case DrawOp::PushLayer: {
                const GroupInfo& g = *_index.group_at(i);
                if (!push_layer(cmd, g)) i = g.end;
                break;
            }
            case DrawOp::PopTransform:
            case DrawOp::PopLayer:     pop_group(); break;
            case DrawOp::PushClip:     push_clip(cmd); break;
            case DrawOp::PopClip:      pop_clip(); break;
            default:                   draw(cmd); break;
            }
        }
        while (!_groups.empty()) pop_group();
    }

private:
    struct Group {
        bool   offscreen = false;
        size_t clip_depth = 0;
        float  scale = 1.0f, shift_x = 0.0f, shift_y = 0.0f; // of the parent, for direct groups
    };

    // 256 MiB per command list. Groups that would exceed it are drawn at a lower resolution.
    static constexpr size_t kSurfaceBudgetPx = size_t{64} << 20;

    Surface& top() { return _surfaces.back(); }

    void unwind_clips(Surface& sf, size_t depth) {
        while (sf.clips.size() > depth) {
            sf.clips.pop_back();
            if (sf.clip_has_rc.back()) sf.rclips.pop_back();
            sf.clip_has_rc.pop_back();
        }
    }

    // Whole cells of a reduced copy that cover [a, b]. Their grid starts at the origin of the coordinates, so
    // neither the painted part nor a child that moves the edge of the group changes the pixels elsewhere.
    struct CellSpan { double start, size; };
    static CellSpan cell_span(double a, double b, double origin, int cell) {
        const double from = std::floor(origin);
        const double start = from + std::floor((std::floor(a) - from) / cell) * cell;
        return {start, std::max(1.0, std::ceil((std::ceil(b) - start) / cell)) * cell};
    }

    bool push_transform(const DrawCmd& cmd, const GroupInfo& g) {
        Surface& sf = top();
        const float* m = cmd.transform.v;
        Planar to_local;
        if (!cmd.transform.finite() || !cmd.transform.invert(to_local) || g.content.empty() || sf.clip().empty()) return false;
        const Rect mapped = cmd.transform.bounds(g.content);
        if (mapped.empty()) return false;
        const Rect dst = sf.map(mapped);
        IClip target = sf.clip().intersect(pixel_bounds({dst.x - 1.0f, dst.y - 1.0f, dst.w + 2.0f, dst.h + 2.0f}));
        if (target.empty()) return false;

        Group grp;
        grp.clip_depth = sf.clips.size();
        grp.scale = sf.scale;
        grp.shift_x = sf.shift_x;
        grp.shift_y = sf.shift_y;
        const bool uniform = cmd.transform.affine() && m[0] > 0.0f && std::fabs(m[1]) < 1e-6f && std::fabs(m[2]) < 1e-6f &&
                             std::fabs(m[0] - m[3]) < 1e-6f * m[0];
        const float direct = m[0] * sf.scale;
        const bool text_fits = g.max_font <= 0.0f ||
                               (g.max_font * direct <= kMaxGlyphPx && g.min_font * direct >= kMinGlyphPx);
        if (uniform && text_fits) {
            sf.shift_x += m[4] * sf.scale;
            sf.shift_y += m[5] * sf.scale;
            sf.scale *= m[0];
            _groups.push_back(grp);
            return true;
        }

        // Only the part of the content that ends up inside the target is rasterised.
        const Rect parent{(static_cast<float>(target.x0) - sf.shift_x) / sf.scale,
                          (static_cast<float>(target.y0) - sf.shift_y) / sf.scale,
                          static_cast<float>(target.x1 - target.x0) / sf.scale,
                          static_cast<float>(target.y1 - target.y0) / sf.scale};
        const Rect local = rect_intersect(to_local.bounds(parent), g.content);
        if (local.empty()) return false;

        const double output = sf.scale * cmd.transform.stretch(local);
        double s = output;
        if (g.max_font > 0.0f) {
            s = std::max(s, static_cast<double>(kMinGlyphPx / g.min_font));
            s = std::min(s, static_cast<double>(kMaxGlyphPx / g.max_font));
        }
        const double room = surface_room();
        const double want = (local.w * s + 6.0) * (local.h * s + 6.0);
        if (want > room) s *= std::sqrt(room / want);
        const int reduce = static_cast<int>(std::clamp(s / output, 1.0, 1e6));
        const double pad = 2.0 * reduce;
        const CellSpan sx = cell_span(local.x * s - pad, (local.x + local.w) * s + pad, 0.0, reduce);
        const CellSpan sy = cell_span(local.y * s - pad, (local.y + local.h) * s + pad, 0.0, reduce);
        const double ox = sx.start, oy = sy.start, ow = sx.size, oh = sy.size;
        if (!(ow >= 1.0) || !(oh >= 1.0) || ow * oh > room * 2.0 + 4096.0) return false;

        Surface off;
        off.w = static_cast<int>(ow);
        off.h = static_cast<int>(oh);
        off.scale = static_cast<float>(s);
        off.shift_x = static_cast<float>(-ox);
        off.shift_y = static_cast<float>(-oy);
        off.target = target;
        off.reduce = reduce;
        // Parent pixel -> parent coordinates -> local coordinates -> pixel of the surface
        const double row_x[3] = {to_local.v[0] * s - to_local.v[6] * ox, to_local.v[2] * s - to_local.v[7] * ox, to_local.v[4] * s - to_local.v[8] * ox};
        const double row_y[3] = {to_local.v[1] * s - to_local.v[6] * oy, to_local.v[3] * s - to_local.v[7] * oy, to_local.v[5] * s - to_local.v[8] * oy};
        const double row_w[3] = {to_local.v[6], to_local.v[7], to_local.v[8]};
        const double* rows[3] = {row_x, row_y, row_w};
        const int at[3][3] = {{0, 2, 4}, {1, 3, 5}, {6, 7, 8}};
        for (int i = 0; i < 3; ++i) {
            off.inv[at[i][0]] = rows[i][0] / sf.scale;
            off.inv[at[i][1]] = rows[i][1] / sf.scale;
            off.inv[at[i][2]] = rows[i][2] - (rows[i][0] * sf.shift_x + rows[i][1] * sf.shift_y) / sf.scale;
        }
        push_surface(std::move(off));
        return true;
    }

    // Pixels a new surface may use: half of what is left, so deeper groups always get some.
    double surface_room() const {
        return static_cast<double>((kSurfaceBudgetPx - std::min(_used_px, kSurfaceBudgetPx - 1)) / 2 + 1);
    }

    // Opens a surface with the visible content of a layer and the part of its effect that is visible.
    bool push_layer(const DrawCmd& cmd, const GroupInfo& g) {
        Surface& sf = top();
        if (!cmd.layer || sf.clip().empty()) return false;
        if (cmd.layer->covers_group()) return push_covering_layer(cmd, g);
        if (cmd.layer->opacity <= 0.0f || g.content.empty()) return false;
        const float o = filter_outset(cmd.layer->filters) * sf.scale;
        const Rect c = sf.map(g.content);
        const IClip content = pixel_bounds({c.x - 1.0f, c.y - 1.0f, c.w + 2.0f, c.h + 2.0f});
        const IClip target = sf.clip().intersect(pixel_bounds({c.x - o - 1.0f, c.y - o - 1.0f,
                                                               c.w + o * 2.0f + 2.0f, c.h + o * 2.0f + 2.0f}));
        if (target.empty()) return false;
        const int m = static_cast<int>(std::ceil(std::min(o, 1e8f)));
        const IClip src = content.intersect({target.x0 - m, target.y0 - m, target.x1 + m, target.y1 + m});
        if (src.empty()) return false;
        IClip area{std::min(src.x0, target.x0), std::min(src.y0, target.y0),
                   std::max(src.x1, target.x1), std::max(src.y1, target.y1)};
        // A second blur also reads what the first one spread beyond the visible part.
        int pad = 0;
        if (filter_spreads(cmd.layer->filters) > 1)
            pad = std::min(m, std::max(area.x1 - area.x0, area.y1 - area.y0));
        const double want = static_cast<double>(area.x1 - area.x0 + pad * 2.0) * (area.y1 - area.y0 + pad * 2.0);
        const double k = want > surface_room() ? std::sqrt(surface_room() / want) : 1.0;

        Surface off;
        off.scale = static_cast<float>(sf.scale * k);
        off.reduce = filter_reduction(cmd.layer->filters, off.scale);
        // Keeps the soft edge of the resampled surface outside the visible part.
        if (k < 1.0 || off.reduce > 1) pad += static_cast<int>(std::ceil(2.0 * off.reduce / k));
        area = {area.x0 - pad, area.y0 - pad, area.x1 + pad, area.y1 + pad};
        const CellSpan sx = cell_span(area.x0 * k, area.x1 * k, snap_px(sf.shift_x) * k, off.reduce);
        const CellSpan sy = cell_span(area.y0 * k, area.y1 * k, snap_px(sf.shift_y) * k, off.reduce);
        const double ox = sx.start, oy = sy.start;
        off.w = static_cast<int>(sx.size);
        off.h = static_cast<int>(sy.size);
        off.shift_x = static_cast<float>(sf.shift_x * k - ox);
        off.shift_y = static_cast<float>(sf.shift_y * k - oy);
        off.target = target;
        off.layer = cmd.layer;
        off.box = cmd.rect;
        const double inv[6] = {k, 0, 0, k, -ox, -oy};
        std::copy(inv, inv + 6, off.inv);
        push_surface(std::move(off));
        return true;
    }

    // Like push_layer(), for a layer that also acts on the visible part of its group outside of its content.
    bool push_covering_layer(const DrawCmd& cmd, const GroupInfo& g) {
        Surface& sf = top();
        const Rect c = sf.map(g.content);
        IClip area = sf.clip().intersect(pixel_bounds({c.x - 1.0f, c.y - 1.0f, c.w + 2.0f, c.h + 2.0f}));
        if (g.content.empty() || area.empty()) area = {sf.clip().x0, sf.clip().y0, sf.clip().x0 + 1, sf.clip().y0 + 1};
        const double want = static_cast<double>(area.x1 - area.x0) * (area.y1 - area.y0);
        const double k = want > surface_room() ? std::sqrt(surface_room() / want) : 1.0;
        Surface off;
        off.scale = static_cast<float>(sf.scale * k);
        off.w = std::max(1, static_cast<int>(std::ceil((area.x1 - area.x0) * k)));
        off.h = std::max(1, static_cast<int>(std::ceil((area.y1 - area.y0) * k)));
        off.shift_x = static_cast<float>((sf.shift_x - area.x0) * k);
        off.shift_y = static_cast<float>((sf.shift_y - area.y0) * k);
        off.target = sf.clip();
        off.layer = cmd.layer;
        const double inv[6] = {k, 0, 0, k, -area.x0 * k, -area.y0 * k};
        std::copy(inv, inv + 6, off.inv);
        push_surface(std::move(off));
        return true;
    }

    void push_surface(Surface&& off) {
        Group grp;
        grp.offscreen = true;
        off.own.resize(static_cast<size_t>(off.w) * static_cast<size_t>(off.h) * 4u);
        off.fb = off.own.data();
        off.clips.push_back({0, 0, off.w, off.h});
        off.clip_has_rc.push_back(false);
        _used_px += static_cast<size_t>(off.w) * static_cast<size_t>(off.h);
        _groups.push_back(grp);
        _surfaces.push_back(std::move(off));
    }

    void pop_group() {
        if (_groups.empty()) return;
        const Group grp = _groups.back();
        _groups.pop_back();
        if (!grp.offscreen) {
            Surface& sf = top();
            unwind_clips(sf, grp.clip_depth);
            sf.scale = grp.scale;
            sf.shift_x = grp.shift_x;
            sf.shift_y = grp.shift_y;
            return;
        }
        Surface off = std::move(_surfaces.back());
        _surfaces.pop_back();
        _used_px -= static_cast<size_t>(off.w) * static_cast<size_t>(off.h);
        Surface& sf = top();
        if (off.reduce > 1) {
            const int rw = std::max(1, off.w / off.reduce), rh = std::max(1, off.h / off.reduce);
            off.own = area_downscale_premul(off.own.data(), off.w, off.h, true, rw, rh);
            for (int i = 0; i < 6; ++i) off.inv[i] *= (i & 1) ? static_cast<double>(rh) / off.h : static_cast<double>(rw) / off.w;
            off.scale *= static_cast<float>(rw) / static_cast<float>(off.w);
            off.w = rw;
            off.h = rh;
        }
        ImageSampler smp(off.own.data(), off.w, off.h, true);
        smp.set_edges(ImageSampler::Edge::Transparent, ImageSampler::Edge::Transparent);
        const bool flat = off.inv[6] == 0.0 && off.inv[7] == 0.0;
        TiltedSampler tilted(off.own, off.w, off.h, off.inv);
        RowClipper rc(off.target, sf.rclips);
        uint32_t opacity = 255u;
        BlendMode blend = BlendMode::Normal;
        if (off.layer) {
            apply_filters(off.own.data(), off.w, off.h, off.layer->filters, Affine{off.scale, 0, 0, off.scale, off.shift_x, off.shift_y}, false, off.box);
            if (off.layer.get() != _plain) {
                opacity = clamp_u8(off.layer->opacity * 255.0f);
                blend = off.layer->blend;
            }
        }
        if (off.layer && off.layer->luminance) luminance_to_alpha(off.own.data(), off.own.size() / 4u);
        const LayerComposite composite = off.layer ? off.layer->composite : LayerComposite::SrcOver;
        std::vector<uint8_t> line(static_cast<size_t>(off.target.x1 - off.target.x0) * 4u);
        std::vector<uint8_t> cov(blend != BlendMode::Normal ? line.size() / 4u : 0u);
        for (int y = off.target.y0; y < off.target.y1; ++y) {
            if (!rc.row(y)) continue;
            const double px = rc.x0 + 0.5, py = y + 0.5;
            const bool opaque = flat ? smp.row(off.inv[0] * px + off.inv[2] * py + off.inv[4],
                                               off.inv[1] * px + off.inv[3] * py + off.inv[5],
                                               off.inv[0], off.inv[1], rc.x1 - rc.x0, line.data())
                                     : tilted.row(px, py, rc.x1 - rc.x0, line.data());
            if (composite != LayerComposite::SrcOver) {
                composite_row(sf.px_row(y), rc, line.data(), opacity, composite);
                continue;
            }
            if (blend == BlendMode::Normal) {
                premul_row(sf.px_row(y), rc, line.data(), opacity, opaque);
                continue;
            }
            for (int x = rc.x0; x < rc.x1; ++x) cov[static_cast<size_t>(x - rc.x0)] = div255_round(opacity * rc.cov(x));
            blend_row(sf.px_row(y) + static_cast<size_t>(rc.x0) * 4u, line.data(), cov.data(), rc.x1 - rc.x0, blend);
        }
    }

    void push_clip(const DrawCmd& cmd) {
        Surface& sf = top();
        const Rect sr = sf.map(cmd.rect);
        const CornerRadii cr = cmd.effective_radii().scaled(sf.scale).fitted(sr.w, sr.h);
        const bool round = cmd.clip_geo || (cr.max_radius() >= 0.5f && !sr.empty());
        const Rect box = cmd.clip_geo ? sr : snap_rect(sr);
        const IClip next = sf.clip().intersect(pixel_bounds(box));
        if (next.empty() || box.empty()) {
            _culled_clips = 1;
            return;
        }
        sf.clips.push_back(next);
        sf.clip_has_rc.push_back(round);
        if (!round) return;
        sf.rclips.push_back(clip_shape(box, cr, cmd.clip_geo.get(), sf.scale, sf.shift_x, sf.shift_y));
    }

    void pop_clip() {
        Surface& sf = top();
        const size_t base = (_groups.empty() || _groups.back().offscreen) ? 1u : _groups.back().clip_depth;
        if (sf.clips.size() > base) unwind_clips(sf, sf.clips.size() - 1);
    }

    void draw(const DrawCmd& cmd) {
        Surface& sf = top();
        const IClip& c = sf.clip();
        const Rect r = sf.map(cmd.rect);
        float pad = 1.0f;
        if (cmd.op == DrawOp::ShadowRect) pad = cmd.shadow_inset ? 1.0f : (shadow_extent(cmd.blur * sf.scale) + 1.0f);
        else if (cmd.op == DrawOp::Text) pad = std::max(8.0f, cmd.font_size * sf.scale * 0.75f);
        if (r.y + r.h + pad <= static_cast<float>(c.y0) || r.y - pad >= static_cast<float>(c.y1)) return;
        const CornerRadii cr = cmd.effective_radii().scaled(sf.scale);
        switch (cmd.op) {
        case DrawOp::FillRect:
            draw_fill_rect(sf, snap_rect(r), cmd.color, cr, cmd.opacity);
            break;
        case DrawOp::BorderRect:
            draw_border_rect(sf, cmd, snap_rect(r), cr);
            break;
        case DrawOp::ShadowRect:
            draw_shadow_rect(sf, cmd, (cmd.shadow_inset || cmd.blur * sf.scale < 1.0f) ? snap_rect(r) : r,
                             cr, cmd.blur * sf.scale);
            break;
        case DrawOp::Backdrop:
            draw_backdrop(sf, cmd, snap_rect(r), cr);
            break;
        case DrawOp::Gradient:
            draw_gradient(sf, cmd, snap_rect(r), cr);
            break;
        case DrawOp::Text:
            if (_fonts) draw_text(sf, cmd, *_fonts, r, std::max(1.0f, cmd.font_size * sf.scale));
            break;
        case DrawOp::Image:
            if (_fonts && cmd.image && cmd.image->has_deferred_svg.load(std::memory_order_acquire))
                materialize_deferred_svg(*cmd.image, *_fonts);
            draw_image(sf, cmd, r, cr);
            break;
        case DrawOp::PushClip:
        case DrawOp::PopClip:
        case DrawOp::PushTransform:
        case DrawOp::PopTransform:
        case DrawOp::PushLayer:
        case DrawOp::PopLayer:
        case DrawOp::PushMove:
        case DrawOp::PopMove:
            break;
        }
    }

    const std::vector<DrawCmd>& _cmds;
    const LayerParams* _plain = nullptr;
    const DisplayIndex& _index;
    FontEngine* _fonts;
    std::vector<Surface> _surfaces;
    std::vector<Group> _groups;
    size_t _used_px = 0;
    int _culled_clips = 0;
};

void render_cmds(const std::vector<DrawCmd>& cmds, FontEngine* fonts,
                 uint8_t* fb, int w, int h, float shift_y, const IClip& clip,
                 float scale = 1.0f, float shift_x = 0.0f) {
    if (cmds.empty()) return;
    const DisplayIndex index(cmds);
    Interpreter(cmds, index, fonts).run(fb, w, h, clip, scale, shift_x, shift_y);
}

} // namespace

std::vector<ClipRun> clip_runs(const Rect& box, const CornerRadii& radii, const ClipGeo* geo, float scale, float shift_x, float shift_y, const PixelRect& area) {
    std::vector<ClipRun> out;
    const std::vector<RClip> shape{clip_shape(box, radii, geo, scale, shift_x, shift_y)};
    RowClipper rc({area.x0, area.y0, area.x1, area.y1}, shape);
    for (int y = area.y0; y < area.y1; ++y) {
        if (!rc.row(y)) {
            out.push_back({y, area.x0, area.x1, 0});
            continue;
        }
        const auto edge = [&](int from, int to) {
            for (int x = from; x < to; ++x) {
                const uint8_t left = static_cast<uint8_t>(rc.cov(x));
                if (left == 255u) continue;
                if (!out.empty() && out.back().y == y && out.back().x1 == x && out.back().left == left) ++out.back().x1;
                else out.push_back({y, x, x + 1, left});
            }
        };
        if (area.x0 < rc.x0) out.push_back({y, area.x0, rc.x0, 0});
        edge(rc.x0, rc.f0);
        edge(rc.f1, rc.x1);
        if (rc.x1 < area.x1) out.push_back({y, rc.x1, area.x1, 0});
    }
    return out;
}

std::shared_ptr<Image> SoftwareRenderer::image() const {
    auto img = std::make_shared<Image>();
    img->width = _w;
    img->height = _h;
    img->rgba = {_fb.begin(), _fb.end()};
    uint8_t* px = img->rgba.data();
    for (size_t i = 0; i + 4u <= img->rgba.size(); i += 4u) {
        const uint32_t a = px[i + 3u];
        if (a == 0u || a == 255u) continue;
        for (size_t k = i; k < i + 3u; ++k) px[k] = static_cast<uint8_t>(std::min<uint32_t>(255u, (static_cast<uint32_t>(px[k]) * 255u + (a >> 1)) / a));
    }
    return img;
}

void SoftwareRenderer::resize(int width, int height) {
    _w = std::max(1, width);
    _h = std::max(1, height);
    const size_t need = static_cast<size_t>(_w) * static_cast<size_t>(_h) * 4u;
    if (!_fb.empty() && _fb.size() != need) {
        _fb.clear();
        _fb.shrink_to_fit();
    }
}

void SoftwareRenderer::ensure_fb() {
    if (_w <= 0 || _h <= 0) return;
    const size_t need = static_cast<size_t>(_w) * static_cast<size_t>(_h) * 4u;
    if (_fb.size() != need) {
        _fb.assign(need, 255);
    }
}

void SoftwareRenderer::render_band(const DisplayList& dl, FontEngine* fonts,
                                   uint8_t* dst_rgba, int dst_w, int dst_h, float origin_y,
                                   float scale) {
    if (!dst_rgba || dst_w <= 0 || dst_h <= 0) return;
    const float s = std::clamp(scale, 0.2f, 4.0f);
    clear_rows(dst_rgba, dst_w, 0, dst_h, dl.clear_color);
    render_cmds(dl.cmds, fonts, dst_rgba, dst_w, dst_h, -origin_y * s, {0, 0, dst_w, dst_h}, s, 0.0f);
}

void SoftwareRenderer::render_area(const DisplayList& dl, const DisplayIndex& index, FontEngine& fonts,
                                   uint8_t* dst_rgba, int dst_w, const PixelRect& area,
                                   float shift_x, float shift_y, float scale) {
    if (!dst_rgba || area.empty()) return;
    clear_area(dst_rgba, dst_w, area, dl.clear_color);
    Interpreter(dl.cmds, index, &fonts).run(dst_rgba, dst_w, area.y1, {area.x0, area.y0, area.x1, area.y1}, scale, shift_x, shift_y);
}

bool SoftwareRenderer::render_layer(const std::vector<DrawCmd>& cmds, const DisplayIndex& index, size_t push,
                                    FontEngine& fonts, float scale, const Rect& visible, LayerBitmap& out, bool filters) {
    const GroupInfo* g = index.group_at(push);
    if (!g || !cmds[push].layer || visible.empty() || !(scale > 0.0f)) return false;
    const IClip px = pixel_bounds({visible.x * scale, visible.y * scale, visible.w * scale, visible.h * scale});
    out.x = px.x0;
    out.y = px.y0;
    out.w = px.x1 - px.x0;
    out.h = px.y1 - px.y0;
    out.rgba.assign(static_cast<size_t>(out.w) * static_cast<size_t>(out.h) * 4u, 0);
    Interpreter in(cmds, index, &fonts);
    in.set_plain_layer(cmds[push].layer.get());
    in.run(out.rgba.data(), out.w, out.h, {0, 0, out.w, out.h}, scale,
           static_cast<float>(-px.x0), static_cast<float>(-px.y0), filters ? push : push + 1, filters ? g->end + 1 : g->end);
    return true;
}

std::shared_ptr<Image> rasterize_gradient(const DrawCmd& cmd, int w, int h) {
    auto img = std::make_shared<Image>();
    img->width = w;
    img->height = h;
    img->rgba.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0);
    Surface sf;
    sf.fb = img->rgba.data();
    sf.w = w;
    sf.h = h;
    sf.clips.push_back({0, 0, w, h});
    sf.clip_has_rc.push_back(false);
    draw_gradient(sf, cmd, {0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h)}, {});
    for (size_t i = 0; i < img->rgba.size(); i += 4) {
        uint8_t* p = img->rgba.data() + i;
        if (p[3] == 0 || p[3] == 255) continue;
        for (int c = 0; c < 3; ++c) p[c] = static_cast<uint8_t>(std::min(255u, (p[c] * 255u + p[3] / 2u) / p[3]));
    }
    return img;
}

void SoftwareRenderer::render(const DisplayList& dl, FontEngine& fonts, float scroll_y) {
    if (_w <= 0 || _h <= 0) return;
    ensure_fb();
    clear_rows(_fb.data(), _w, 0, _h, dl.clear_color);
    const IClip full{0, 0, _w, _h};
    render_cmds(dl.cmds, &fonts, _fb.data(), _w, _h, -scroll_y, full);
    const auto draw_layer = [&](const MovingLayer& sl) {
        IClip sclip = full;
        if (sl.has_clip) {
            sclip = full.intersect({static_cast<int>(std::floor(sl.clip_rect.x)),
                                    static_cast<int>(std::floor(sl.clip_rect.y - scroll_y)),
                                    static_cast<int>(std::ceil(sl.clip_rect.x + sl.clip_rect.w)),
                                    static_cast<int>(std::ceil(sl.clip_rect.y - scroll_y + sl.clip_rect.h))});
            if (sclip.empty()) return;
        }
        render_cmds(sl.cmds, &fonts, _fb.data(), _w, _h, sl.shift(scroll_y), sclip);
    };
    for (const auto& sl : dl.layers) draw_layer(sl);
    render_cmds(dl.chrome_cmds, &fonts, _fb.data(), _w, _h, 0.0f, full);
}

void SoftwareRenderer::render_tiled(TileCache& cache, const DisplayList& dl, FontEngine& fonts,
                                    float scroll_y, float chrome_y, int scroll_dir) {
    ViewTransform vt;
    vt.scroll_y = scroll_y;
    vt.chrome_y = chrome_y;
    vt.scroll_dir = scroll_dir;
    vt.layout_w = static_cast<float>(_w);
    render_tiled(cache, dl, fonts, vt);
}

void SoftwareRenderer::render_tiled(TileCache& cache, const DisplayList& dl, FontEngine& fonts,
                                    const ViewTransform& vt,
                                    const std::vector<DrawCmd>* chrome_override) {
    if (_w <= 0 || _h <= 0) return;
    ensure_fb();

    const float zoom = std::clamp(vt.zoom, 0.2f, 6.0f);
    const float tscale = std::clamp(vt.tile_scale, 0.2f, 4.0f);
    const float layout_w = (vt.layout_w > 0.0f) ? vt.layout_w : static_cast<float>(_w);
    const int tile_w = std::max(1, static_cast<int>(std::ceil(layout_w * tscale)));
    const int page_y0 = std::clamp(static_cast<int>(std::round(vt.chrome_y)), 0, _h);
    const int page_h = _h - page_y0;

    if (page_y0 > 0) {
        clear_rows(_fb.data(), _w, 0, page_y0, dl.clear_color);
    }

    if (page_h > 0) {
        const float vis_css_h = static_cast<float>(page_h) / zoom;
        const bool is_first_paint_top = (vt.scroll_y <= 0.5f && cache.tile_count() == 0 &&
                                         vis_css_h * tscale > static_cast<float>(TileCache::kTileHeight));
        const int overscan_budget = (std::fabs(zoom - tscale) > 0.01f || is_first_paint_top) ? 0 : 1;
        cache.prepare(dl, fonts, tile_w, vt.scroll_y, vis_css_h, vt.scroll_dir, overscan_budget, tscale);

        const bool fast_1to1 = (tile_w == _w &&
                                std::fabs(zoom - tscale) < 1e-3f &&
                                std::fabs(vt.scroll_x) < 0.25f &&
                                std::fabs(vt.overscroll_x) < 0.25f &&
                                std::fabs(vt.overscroll_y) < 0.25f);
        if (fast_1to1) {
            const int iscroll = static_cast<int>(std::round(vt.scroll_y * tscale));
            const size_t row_bytes = static_cast<size_t>(_w) * 4;
            int screen_y = page_y0;

            while (screen_y < _h) {
                const int tile_doc_y = iscroll + (screen_y - page_y0);
                if (tile_doc_y < 0) {
                    const int fill_rows = std::min(-tile_doc_y, _h - screen_y);
                    clear_rows(_fb.data(), _w, screen_y, screen_y + fill_rows, dl.clear_color);
                    screen_y += fill_rows;
                    continue;
                }

                const int tile_idx = tile_doc_y / TileCache::kTileHeight;
                const int tile_row = tile_doc_y - tile_idx * TileCache::kTileHeight;
                const SurfaceTile* tile = cache.find_tile(tile_idx, dl.generation, tile_w, tscale);

                if (tile && tile->width == _w && tile_row < tile->height &&
                    tile->rgba.size() >= static_cast<size_t>(tile->height) * row_bytes) {
                    const int copy_rows = std::min(tile->height - tile_row, _h - screen_y);
                    const uint8_t* src = tile->rgba.data() + static_cast<size_t>(tile_row) * row_bytes;
                    uint8_t* dst = _fb.data() + static_cast<size_t>(screen_y) * row_bytes;
                    std::memcpy(dst, src, static_cast<size_t>(copy_rows) * row_bytes);
                    screen_y += copy_rows;
                } else {
                    const int fill_rows = std::min(TileCache::kTileHeight - tile_row, _h - screen_y);
                    clear_rows(_fb.data(), _w, screen_y, screen_y + fill_rows, dl.clear_color);
                    screen_y += fill_rows;
                }
            }
        } else {
            // Fast 16.16 fixed-point scaled blit from cached tiles (zero re-rasterization during active pinch!)
            const float step_t = tscale / zoom;
            const int32_t step_fp = static_cast<int32_t>(std::round(step_t * 65536.0f));
            const float base_tx = (vt.scroll_x - vt.overscroll_x / zoom) * tscale;
            const int32_t base_tx_fp = static_cast<int32_t>(std::round(base_tx * 65536.0f));
            const uint8_t cr = dl.clear_color.r, cg = dl.clear_color.g, cb = dl.clear_color.b;
            const size_t tile_row_bytes = static_cast<size_t>(tile_w) * 4;

            for (int sy = page_y0; sy < _h; ++sy) {
                uint8_t* dst = _fb.data() + static_cast<size_t>(sy) * static_cast<size_t>(_w) * 4;
                const float doc_y = vt.scroll_y + (static_cast<float>(sy - page_y0) - vt.overscroll_y) / zoom;
                const int ty = static_cast<int>(std::floor(doc_y * tscale));
                if (ty < 0) {
                    clear_rows(_fb.data(), _w, sy, sy + 1, dl.clear_color);
                    continue;
                }
                const int tile_idx = ty / TileCache::kTileHeight;
                const int tile_row = ty - tile_idx * TileCache::kTileHeight;
                const SurfaceTile* tile = cache.find_tile(tile_idx, dl.generation, tile_w, tscale);
                if (!tile || tile->width != tile_w || tile_row < 0 || tile_row >= tile->height ||
                    tile->rgba.size() < static_cast<size_t>(tile->height) * tile_row_bytes) {
                    clear_rows(_fb.data(), _w, sy, sy + 1, dl.clear_color);
                    continue;
                }
                const uint8_t* src_row = tile->rgba.data() + static_cast<size_t>(tile_row) * tile_row_bytes;
                int32_t tx_fp = base_tx_fp;
                for (int sx = 0; sx < _w; ++sx, tx_fp += step_fp, dst += 4) {
                    const int tx = tx_fp >> 16;
                    if (tx < 0 || tx >= tile_w) {
                        dst[0] = cr; dst[1] = cg; dst[2] = cb; dst[3] = 255;
                    } else {
                        const uint8_t* sp = src_row + static_cast<size_t>(tx) * 4;
                        dst[0] = sp[0]; dst[1] = sp[1]; dst[2] = sp[2]; dst[3] = 255;
                    }
                }
            }
        }

        const auto draw_layer = [&](const MovingLayer& sl) {
            IClip sclip{0, page_y0, _w, _h};
            if (sl.has_clip) {
                float sx0 = sl.clip_rect.x * zoom - vt.scroll_x * zoom + vt.overscroll_x;
                float sy0 = (sl.clip_rect.y - vt.scroll_y) * zoom + vt.chrome_y + vt.overscroll_y;
                sclip = sclip.intersect({static_cast<int>(std::floor(sx0)),
                                         static_cast<int>(std::floor(sy0)),
                                         static_cast<int>(std::ceil(sx0 + sl.clip_rect.w * zoom)),
                                         static_cast<int>(std::ceil(sy0 + sl.clip_rect.h * zoom))});
                if (sclip.empty()) return;
            }
            float sticky_shift_y = sl.shift(vt.scroll_y) * zoom + vt.chrome_y + vt.overscroll_y;
            render_cmds(sl.cmds, &fonts, _fb.data(), _w, _h, sticky_shift_y,
                        sclip, zoom, -vt.scroll_x * zoom + vt.overscroll_x);
        };
        for (const auto& sl : dl.layers) draw_layer(sl);
    }

    const std::vector<DrawCmd>& chrome_list = chrome_override ? *chrome_override : dl.chrome_cmds;
    render_cmds(chrome_list, &fonts, _fb.data(), _w, _h, 0.0f, {0, 0, _w, _h});
}

} // namespace brwsr
