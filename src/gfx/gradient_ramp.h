// Premultiplied colour ramp shared by CSS, canvas and SVG gradients
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/color.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace brwsr {

class GradientRamp {
public:
    enum class Spread : uint8_t { Pad, Repeat, Reflect };

    struct Stop {
        float position = 0.0f;
        Color color;
    };

    GradientRamp() = default;
    // `stops` are ordered by position. `length_px` is the length of the gradient in output pixels.
    GradientRamp(const std::vector<Stop>& stops, Spread spread, float length_px);

    bool empty() const { return _lut.empty(); }
    bool opaque() const { return _opaque; }
    // Premultiplied RGBA8 colour at gradient position `t`.
    const uint8_t* at(float t) const;

private:
    std::vector<uint8_t> _lut; // one entry before, the ramp, one entry after
    size_t _count = 0;
    float  _t0 = 0.0f, _span = 0.0f, _scale = 0.0f;
    Spread _spread = Spread::Pad;
    bool   _opaque = false;
};

} // namespace brwsr
