// Premultiplied bilinear image sampling with box-filtered levels for minification
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "gfx/image.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace brwsr {

// Reads rows of premultiplied pixels from an image. Interpolation runs on premultiplied
// values, so transparent texels never bleed their hidden colour into the result.
class ImageSampler {
public:
    enum class Edge : uint8_t { Clamp, Repeat, Transparent };

    ImageSampler() = default;
    // `src_per_dst` is the largest number of source pixels one output pixel covers on either axis.
    ImageSampler(const Image& img, double src_per_dst);
    // Uses caller-owned pixels, which have to outlive the sampler.
    ImageSampler(const uint8_t* rgba, int w, int h, bool premultiplied);

    bool valid() const { return _px != nullptr; }
    void set_edges(Edge x, Edge y) { _edge_x = x; _edge_y = y; }
    void set_nearest(bool on) { _nearest = on; }
    // Keeps samples inside [x0, x1) x [y0, y1) of the full-size image.
    void set_bounds(double x0, double y0, double x1, double y1);

    // Writes `n` pixels for the source positions (u + i * du, v + i * dv), given in full-size image
    // pixels with pixel centres at .5. Returns true if all of them are opaque.
    bool row(double u, double v, double du, double dv, int n, uint8_t* out) const;

    static int level_for(double src_per_dst);

private:
    const uint8_t* texel(int x, int y) const;

    const uint8_t* _px = nullptr;
    std::shared_ptr<const std::vector<uint8_t>> _hold;
    int    _w = 0, _h = 0;
    int    _x0 = 0, _y0 = 0, _x1 = 0, _y1 = 0;
    double _sx = 1.0, _sy = 1.0;
    bool   _premul = false;
    bool   _nearest = false;
    Edge   _edge_x = Edge::Clamp, _edge_y = Edge::Clamp;
};

// Bilinear sum of the four channels of the texels `top`, `top + 4`, `bottom` and `bottom + 4`
// with the weights of the two columns and of the two rows, each pair summing to 256. bilerp()
// may use SIMD; bilerp_scalar() is the reference it must match bit for bit.
void bilerp(const uint8_t* top, const uint8_t* bottom, uint32_t wx0, uint32_t wx1,
            uint32_t wy0, uint32_t wy1, uint8_t* out);
void bilerp_scalar(const uint8_t* top, const uint8_t* bottom, uint32_t wx0, uint32_t wx1,
                   uint32_t wy0, uint32_t wy1, uint8_t* out);

// Area-averages straight or premultiplied RGBA8 to a smaller premultiplied RGBA8 image.
std::vector<uint8_t> area_downscale_premul(const uint8_t* rgba, int w, int h, bool premultiplied,
                                           int dst_w, int dst_h);

} // namespace brwsr
