// Geometry shared by the software and GL renderers: rounded boxes, borders and shadows
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/shape_math.h"

namespace brwsr {

Rect snap_rect(const Rect& r) {
    if (r.empty()) return r;
    const float x0 = snap_px(r.x), y0 = snap_px(r.y);
    return {x0, y0, std::max(1.0f, snap_px(r.x + r.w) - x0), std::max(1.0f, snap_px(r.y + r.h) - y0)};
}

ImagePlacement place_image(const DrawCmd& cmd, const Rect& tile, const Rect& dst) {
    ImagePlacement p;
    if (!tile.empty()) {
        p.area = snap_rect(dst);
        p.cell = {snap_px(tile.x), snap_px(tile.y), tile.w, tile.h};
        return p;
    }
    p.area = p.cell = snap_rect(dst);
    if (cmd.object.empty() || cmd.rect.empty()) return p;
    const float kx = dst.w / cmd.rect.w, ky = dst.h / cmd.rect.h;
    const Rect whole{dst.x + (cmd.object.x - cmd.rect.x) * kx, dst.y + (cmd.object.y - cmd.rect.y) * ky, cmd.object.w * kx, cmd.object.h * ky};
    const float x0 = std::max(dst.x, whole.x), y0 = std::max(dst.y, whole.y);
    const float x1 = std::min(dst.x + dst.w, whole.x + whole.w), y1 = std::min(dst.y + dst.h, whole.y + whole.h);
    if (x1 <= x0 || y1 <= y0) {
        p.area = p.cell = {};
        return p;
    }
    p.u0 = (x0 - whole.x) / whole.w;
    p.v0 = (y0 - whole.y) / whole.h;
    p.u1 = (x1 - whole.x) / whole.w;
    p.v1 = (y1 - whole.y) / whole.h;
    p.area = p.cell = snap_rect({x0, y0, x1 - x0, y1 - y0});
    return p;
}

CornerRadii fit_radii(const CornerRadii& r, float w, float h) {
    CornerRadii o{std::max(0.0f, r.tl), std::max(0.0f, r.tr), std::max(0.0f, r.br), std::max(0.0f, r.bl)};
    float f = 1.0f;
    auto limit = [&](float sum, float len) {
        if (sum > len) f = std::min(f, len > 0.0f ? len / sum : 0.0f);
    };
    limit(o.tl + o.tr, w);
    limit(o.bl + o.br, w);
    limit(o.tl + o.bl, h);
    limit(o.tr + o.br, h);
    return {o.tl * f, o.tr * f, o.br * f, o.bl * f};
}

BorderInner border_inner(const Rect& r, const CornerRadii& outer, float bt, float br, float bb, float bl) {
    BorderInner in;
    const float w = std::max(0.0f, r.w - bl - br), h = std::max(0.0f, r.h - bt - bb);
    in.ox = (bl - br) * 0.5f;
    in.oy = (bt - bb) * 0.5f;
    in.hx = w * 0.5f;
    in.hy = h * 0.5f;
    in.radii = fit_radii({std::max(0.0f, outer.tl - std::max(bt, bl)), std::max(0.0f, outer.tr - std::max(bt, br)),
                          std::max(0.0f, outer.br - std::max(bb, br)), std::max(0.0f, outer.bl - std::max(bb, bl))},
                         w, h);
    return in;
}

bool border_needs_ring(const DrawCmd& cmd, const CornerRadii& radii) {
    if (radii.max_radius() >= 0.5f) return true;
    const Color* first = nullptr;
    const std::pair<float, const Color*> sides[4] = {{cmd.bt, &cmd.ct}, {cmd.br, &cmd.cr}, {cmd.bb, &cmd.cb}, {cmd.bl, &cmd.cl}};
    int visible = 0;
    for (const auto& [w, c] : sides) {
        if (w <= 0.0f) continue;
        ++visible;
        if (!first) first = c;
        else if (!(*first == *c)) return true;
    }
    return visible > 1 && first->a != 255;
}

Color border_color_at(const DrawCmd& cmd, float px, float py, float hx, float hy,
                      float bt, float br, float bb, float bl) {
    struct Side { float d, inv; const Color* c; };
    auto side = [](float dist, float w, const Color* c) -> Side {
        return w > 0.0f ? Side{dist / w, 1.0f / w, c} : Side{1e6f, 0.0f, c};
    };
    Side s[4] = {side(hy + py, bt, &cmd.ct), side(hx - px, br, &cmd.cr),
                 side(hy - py, bb, &cmd.cb), side(hx + px, bl, &cmd.cl)};
    int a = 0;
    for (int i = 1; i < 4; ++i) if (s[i].d < s[a].d) a = i;
    // Only a neighbouring side can share a miter with the nearest one.
    const int n0 = (a + 1) & 3, n1 = (a + 3) & 3;
    const Side& m = s[a];
    const Side& o = s[n0].d < s[n1].d ? s[n0] : s[n1];
    if (o.inv <= 0.0f || *o.c == *m.c) return *m.c;
    const float f = std::clamp(0.5f + (o.d - m.d) / std::sqrt(m.inv * m.inv + o.inv * o.inv), 0.0f, 1.0f);
    if (f >= 1.0f) return *m.c;
    const float am = m.c->a * f, ao = o.c->a * (1.0f - f), sum = am + ao;
    if (sum <= 0.0f) return Color::clear();
    return {clamp_u8((m.c->r * am + o.c->r * ao) / sum), clamp_u8((m.c->g * am + o.c->g * ao) / sum),
            clamp_u8((m.c->b * am + o.c->b * ao) / sum), clamp_u8(sum)};
}

std::vector<std::vector<RingPoint>> rounded_border_dashes(const Rect& r, const CornerRadii& radii, float width, bool dotted) {
    std::vector<std::vector<RingPoint>> dashes;
    if (r.empty() || width <= 0.0f) return dashes;
    constexpr float kHalfPi = 1.57079632679489661923f;
    const CornerRadii cr = fit_radii(radii, r.w, r.h);
    const Rect in{r.x + width, r.y + width, std::max(0.0f, r.w - 2.0f * width), std::max(0.0f, r.h - 2.0f * width)};
    const CornerRadii icr = fit_radii({std::max(0.0f, cr.tl - width), std::max(0.0f, cr.tr - width),
                                       std::max(0.0f, cr.br - width), std::max(0.0f, cr.bl - width)},
                                      in.w, in.h);
    const float rads[4] = {cr.tr, cr.br, cr.bl, cr.tl};
    const float irads[4] = {icr.tr, icr.br, icr.bl, icr.tl};
    const float corner[4][4] = {
        {r.x + r.w - rads[0], r.y + rads[0],       in.x + in.w - irads[0], in.y + irads[0]},
        {r.x + r.w - rads[1], r.y + r.h - rads[1], in.x + in.w - irads[1], in.y + in.h - irads[1]},
        {r.x + rads[2],       r.y + r.h - rads[2], in.x + irads[2],        in.y + in.h - irads[2]},
        {r.x + rads[3],       r.y + rads[3],       in.x + irads[3],        in.y + irads[3]},
    };
    std::vector<RingPoint> ring;
    for (int c = 0; c < 4; ++c) {
        if (rads[c] < 0.5f) {
            ring.push_back({corner[c][0], corner[c][1], corner[c][2], corner[c][3]});
            continue;
        }
        const int segs = std::clamp(static_cast<int>(std::ceil(std::sqrt(rads[c]) * 2.0f)), 4, 64);
        for (int s = 0; s <= segs; ++s) {
            const float a = kHalfPi * (static_cast<float>(c - 1) + static_cast<float>(s) / static_cast<float>(segs));
            const float ca = std::cos(a), sa = std::sin(a);
            ring.push_back({corner[c][0] + ca * rads[c], corner[c][1] + sa * rads[c],
                            corner[c][2] + ca * irads[c], corner[c][3] + sa * irads[c]});
        }
    }
    ring.push_back(ring.front());

    const float on = dotted ? std::max(1.5f, width) : std::max(4.0f, width * 3.0f);
    const float period = dotted ? std::max(3.0f, width * 2.5f) : std::max(7.0f, width * 5.0f);
    float phase = 0.0f;
    std::vector<RingPoint> cur;
    for (size_t i = 0; i + 1 < ring.size(); ++i) {
        const RingPoint& p = ring[i];
        const RingPoint& q = ring[i + 1];
        const float len = std::hypot(q.ox + q.ix - p.ox - p.ix, q.oy + q.iy - p.oy - p.iy) * 0.5f;
        if (!(len > 1e-4f) || !std::isfinite(len)) continue;
        auto at = [&](float d) -> RingPoint {
            const float t = d / len;
            return {p.ox + (q.ox - p.ox) * t, p.oy + (q.oy - p.oy) * t, p.ix + (q.ix - p.ix) * t, p.iy + (q.iy - p.iy) * t};
        };
        float pos = 0.0f;
        while (pos < len - 1e-4f) {
            const bool drawing = phase < on;
            const float take = std::min(drawing ? on - phase : period - phase, len - pos);
            if (drawing) {
                if (cur.empty()) cur.push_back(at(pos));
                cur.push_back(at(pos + take));
            }
            pos += std::max(take, 1e-3f);
            phase += std::max(take, 1e-3f);
            if (phase >= on - 1e-4f && !cur.empty()) {
                dashes.push_back(std::move(cur));
                cur.clear();
            }
            if (phase >= period - 1e-4f) phase = 0.0f;
        }
    }
    if (!cur.empty()) dashes.push_back(std::move(cur));
    return dashes;
}

float erf_approx(float x) {
    const float a = std::fabs(x);
    const float t = 1.0f + a * (0.278393f + a * (0.230389f + a * (0.000972f + a * 0.078108f)));
    const float t2 = t * t;
    const float v = 1.0f - 1.0f / (t2 * t2);
    return x < 0.0f ? -v : v;
}

bool shadow_visible(float w, float h, float blur, float alpha255) {
    const float norm = 0.79788456f / std::max(blur, 1e-3f); // 1 / (sigma * sqrt(2 * pi))
    return alpha255 * std::min(1.0f, w * norm) * std::min(1.0f, h * norm) >= 0.5f;
}

float shadow_coverage(float px, float py, float hx, float hy, const CornerRadii& radii, float sigma) {
    if (hx <= 0.0f || hy <= 0.0f) return 0.0f;
    if (sigma < 0.5f) return std::clamp(0.5f - sd_rounded_box(px, py, hx, hy, radii), 0.0f, 1.0f);
    const float inv = 0.70710678f / sigma;
    if (radii.max_radius() < 0.5f) {
        return 0.25f * (erf_approx((hx - px) * inv) + erf_approx((hx + px) * inv)) *
                       (erf_approx((hy - py) * inv) + erf_approx((hy + py) * inv));
    }
    // Integrates the horizontal profile over the rows that reach this pixel.
    constexpr int kRows = 8;
    const float lo = std::clamp(py - 3.0f * sigma, -hy, hy), hi = std::clamp(py + 3.0f * sigma, -hy, hy);
    const float step = (hi - lo) / kRows;
    if (step <= 1e-4f) return 0.0f;
    const float lim = std::min(hx, hy);
    const float rtl = std::min(radii.tl, lim), rtr = std::min(radii.tr, lim);
    const float rbr = std::min(radii.br, lim), rbl = std::min(radii.bl, lim);
    float acc = 0.0f;
    float below = erf_approx((lo - py) * inv);
    for (int k = 0; k < kRows; ++k) {
        const float y0 = lo + step * static_cast<float>(k);
        const float above = erf_approx((y0 + step - py) * inv);
        const float ym = y0 + step * 0.5f;
        const float rl = (ym > 0.0f) ? rbl : rtl;
        const float rr = (ym > 0.0f) ? rbr : rtr;
        const float aym = std::fabs(ym);
        const float cyl = std::max(0.0f, aym - (hy - rl));
        const float cyr = std::max(0.0f, aym - (hy - rr));
        const float ext_l = hx - rl + std::sqrt(std::max(0.0f, rl * rl - cyl * cyl));
        const float ext_r = hx - rr + std::sqrt(std::max(0.0f, rr * rr - cyr * cyr));
        acc += (above - below) * (erf_approx((ext_r - px) * inv) + erf_approx((ext_l + px) * inv));
        below = above;
    }
    return std::clamp(acc * 0.25f, 0.0f, 1.0f);
}

} // namespace brwsr
