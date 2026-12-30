// Shared RGBA8 pixel arithmetic for the software rasterizers (byte order, big-endian safe)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/color.h"

#include <cstdint>
#include <cstring>

namespace brwsr {

// Rounded x / 255 for x in 0..65025.
inline uint8_t div255_round(uint32_t x) {
    x += 128u;
    return static_cast<uint8_t>((x + (x >> 8)) >> 8);
}

inline void premultiply_px(const uint8_t* s, uint8_t* d) {
    const uint32_t a = s[3];
    if (a == 255u) { std::memcpy(d, s, 4); return; }
    d[0] = div255_round(s[0] * a);
    d[1] = div255_round(s[1] * a);
    d[2] = div255_round(s[2] * a);
    d[3] = static_cast<uint8_t>(a);
}

// Composites premultiplied `s`, scaled by `cov`, over premultiplied (or opaque) `d`.
inline void over_premul_px(uint8_t* d, const uint8_t* s, uint32_t cov = 255u) {
    uint32_t r = s[0], g = s[1], b = s[2], a = s[3];
    if (cov != 255u) {
        r = div255_round(r * cov);
        g = div255_round(g * cov);
        b = div255_round(b * cov);
        a = div255_round(a * cov);
    }
    if (a == 0u && (r | g | b) == 0u) return;
    const uint32_t inv = 255u - a;
    r += div255_round(d[0] * inv);
    g += div255_round(d[1] * inv);
    b += div255_round(d[2] * inv);
    a += div255_round(d[3] * inv);
    d[0] = static_cast<uint8_t>(r > 255u ? 255u : r);
    d[1] = static_cast<uint8_t>(g > 255u ? 255u : g);
    d[2] = static_cast<uint8_t>(b > 255u ? 255u : b);
    d[3] = static_cast<uint8_t>(a > 255u ? 255u : a);
}

} // namespace brwsr
