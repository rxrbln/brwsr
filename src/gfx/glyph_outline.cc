// Vector outlines of glyphs, traced from their antialiased bitmaps
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/glyph_outline.h"

#include <cmath>
#include <cstdint>

namespace brwsr {

namespace {

constexpr float kLevel = 127.5f;
constexpr float kTolerance = 0.04f; // px of the traced bitmap

float distance(const std::pair<float, float>& p, const std::pair<float, float>& a, const std::pair<float, float>& b) {
    const float dx = b.first - a.first, dy = b.second - a.second, len = std::hypot(dx, dy);
    if (len < 1e-6f) return std::hypot(p.first - a.first, p.second - a.second);
    return std::fabs((p.first - a.first) * dy - (p.second - a.second) * dx) / len;
}

// Drops points that lie on a straight line between the ones that stay.
std::vector<std::pair<float, float>> simplify(const std::vector<std::pair<float, float>>& in) {
    constexpr size_t kReach = 64;
    std::vector<std::pair<float, float>> out;
    for (size_t a = 0; a < in.size();) {
        out.push_back(in[a]);
        size_t next = a + 1;
        for (size_t b = a + 2; b < in.size() && b - a <= kReach; ++b) {
            bool ok = true;
            for (size_t k = a + 1; ok && k < b; ++k) ok = distance(in[k], in[a], in[b]) <= kTolerance;
            if (!ok) break;
            next = b;
        }
        a = next;
    }
    return out;
}

} // namespace

std::vector<Subpath> trace_glyph(const GlyphBitmap& g) {
    std::vector<Subpath> out;
    if (g.width <= 0 || g.height <= 0 || g.alpha.size() < static_cast<size_t>(g.width) * static_cast<size_t>(g.height)) return out;
    // Marching squares over the pixel centres with a border of empty pixels.
    const int w = g.width + 2, h = g.height + 2;
    auto value = [&](int x, int y) -> float {
        if (x < 1 || y < 1 || x > g.width || y > g.height) return 0.0f;
        return g.alpha[static_cast<size_t>(y - 1) * g.width + static_cast<size_t>(x - 1)];
    };
    // Every grid edge has at most one crossing: 2 * i is the edge to the right of point i, 2 * i + 1 the one down.
    auto right = [&](int x, int y) { return (y * w + x) * 2; };
    auto down = [&](int x, int y) { return (y * w + x) * 2 + 1; };
    std::vector<int32_t> next(static_cast<size_t>(w) * static_cast<size_t>(h) * 2u, -1);
    for (int y = 0; y + 1 < h; ++y) {
        for (int x = 0; x + 1 < w; ++x) {
            const float v[4] = {value(x, y), value(x + 1, y), value(x + 1, y + 1), value(x, y + 1)};
            const int edge[4] = {right(x, y), down(x + 1, y), right(x, y + 1), down(x, y)};
            int in = 0;
            for (int k = 0; k < 4; ++k) in |= v[k] > kLevel ? 1 << k : 0;
            if (in == 0 || in == 15) continue;
            // Clockwise around the cell, the contour enters where inside ends and leaves where it starts again.
            const bool joined = (v[0] + v[1] + v[2] + v[3]) * 0.25f > kLevel;
            for (int k = 0; k < 4; ++k) {
                if (!(in >> k & 1) || (in >> ((k + 1) & 3) & 1)) continue;
                int j = joined ? (k + 1) & 3 : (k + 3) & 3;
                while (!(!(in >> j & 1) && (in >> ((j + 1) & 3) & 1))) j = joined ? (j + 1) & 3 : (j + 3) & 3;
                next[static_cast<size_t>(edge[k])] = edge[j];
            }
        }
    }
    auto point = [&](int32_t e) {
        const int x = (e / 2) % w, y = (e / 2) / w;
        const float a = value(x, y), b = e & 1 ? value(x, y + 1) : value(x + 1, y);
        const float t = (kLevel - a) / (b - a);
        return std::pair<float, float>{static_cast<float>(x) - 0.5f + (e & 1 ? 0.0f : t) + static_cast<float>(g.bearing_x),
                                       static_cast<float>(y) - 0.5f + (e & 1 ? t : 0.0f) - static_cast<float>(g.bearing_y)};
    };
    for (size_t e = 0; e < next.size(); ++e) {
        if (next[e] < 0) continue;
        std::vector<std::pair<float, float>> pts;
        for (int32_t c = static_cast<int32_t>(e); c >= 0 && next[static_cast<size_t>(c)] >= 0;) {
            pts.push_back(point(c));
            const int32_t n = next[static_cast<size_t>(c)];
            next[static_cast<size_t>(c)] = -1;
            c = n;
        }
        Subpath sp;
        sp.closed = true;
        sp.pts = simplify(pts);
        if (sp.pts.size() >= 3) out.push_back(std::move(sp));
    }
    return out;
}

} // namespace brwsr
