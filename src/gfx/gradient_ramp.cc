// Premultiplied colour ramp shared by CSS, canvas and SVG gradients
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/gradient_ramp.h"
#include "gfx/pixel_ops.h"

#include <algorithm>
#include <cmath>

namespace brwsr {

GradientRamp::GradientRamp(const std::vector<Stop>& stops, Spread spread, float length_px)
    : _spread(spread) {
    if (stops.empty()) return;
    _t0 = stops.front().position;
    _span = stops.back().position - _t0;
    if (!(_span > 1e-6f)) { _span = 0.0f; _spread = Spread::Pad; }
    // Two entries per pixel keep hard stops sharp; the cap bounds the table for huge gradients.
    _count = _span > 0.0f
        ? static_cast<size_t>(std::clamp(std::isfinite(length_px) ? length_px * 2.0f * _span : 0.0f, 256.0f, 16384.0f))
        : 0u;
    _scale = _span > 0.0f ? static_cast<float>(_count) / _span : 0.0f;
    _lut.resize((_count + 2u) * 4u);
    _opaque = true;
    auto put = [&](size_t i, const Color& c) {
        const uint8_t s[4] = {c.r, c.g, c.b, c.a};
        premultiply_px(s, _lut.data() + i * 4u);
        if (c.a != 255) _opaque = false;
    };
    put(0, stops.front().color);
    put(_count + 1u, stops.back().color);
    size_t seg = 0;
    for (size_t i = 0; i < _count; ++i) {
        const float t = _t0 + (static_cast<float>(i) + 0.5f) / _scale;
        while (seg + 2 < stops.size() && t >= stops[seg + 1].position) ++seg;
        const Stop& a = stops[seg];
        const Stop& b = stops[std::min(seg + 1, stops.size() - 1)];
        const float d = b.position - a.position;
        const float f = d > 1e-9f ? std::clamp((t - a.position) / d, 0.0f, 1.0f) : 1.0f;
        const float wa = (1.0f - f) * a.color.a / 255.0f, wb = f * b.color.a / 255.0f;
        uint8_t* o = _lut.data() + (i + 1u) * 4u;
        o[0] = clamp_u8(a.color.r * wa + b.color.r * wb);
        o[1] = clamp_u8(a.color.g * wa + b.color.g * wb);
        o[2] = clamp_u8(a.color.b * wa + b.color.b * wb);
        o[3] = clamp_u8((wa + wb) * 255.0f);
        if (o[3] != 255) _opaque = false;
    }
}

const uint8_t* GradientRamp::at(float t) const {
    float p = t - _t0;
    if (_spread == Spread::Repeat) {
        p -= std::floor(p / _span) * _span;
    } else if (_spread == Spread::Reflect) {
        p -= std::floor(p / (_span * 2.0f)) * _span * 2.0f;
        if (p > _span) p = _span * 2.0f - p;
    } else if (!(p >= 0.0f)) {
        return _lut.data();
    } else if (p >= _span) {
        return _lut.data() + (_count + 1u) * 4u;
    }
    const size_t i = std::min(static_cast<size_t>(std::max(0.0f, p) * _scale), _count - 1u);
    return _lut.data() + (i + 1u) * 4u;
}

} // namespace brwsr
