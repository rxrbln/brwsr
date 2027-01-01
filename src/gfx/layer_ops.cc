// CSS filters and blend modes on premultiplied RGBA8 layers
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/layer_ops.h"
#include "gfx/blur.h"
#include "gfx/pixel_ops.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace brwsr {

namespace {

// out = m * rgb + bias. On premultiplied colours the bias is scaled by alpha.
struct ColorMatrix {
    float m[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    float bias = 0.0f;
};

ColorMatrix color_matrix(const FilterOp& op) {
    ColorMatrix c;
    const float a = op.amount;
    auto diagonal = [&](float v) { c.m[0] = c.m[4] = c.m[8] = v; };
    // Rows of the luminance-preserving matrices in Filter Effects 1.
    auto saturate = [&](float s) {
        const float t[9] = {0.213f + 0.787f * s, 0.715f - 0.715f * s, 0.072f - 0.072f * s,
                            0.213f - 0.213f * s, 0.715f + 0.285f * s, 0.072f - 0.072f * s,
                            0.213f - 0.213f * s, 0.715f - 0.715f * s, 0.072f + 0.928f * s};
        std::copy(t, t + 9, c.m);
    };
    switch (op.kind) {
    case FilterOp::Kind::Brightness: diagonal(a); break;
    case FilterOp::Kind::Contrast:   diagonal(a); c.bias = 0.5f - 0.5f * a; break;
    case FilterOp::Kind::Invert:     diagonal(1.0f - 2.0f * a); c.bias = a; break;
    case FilterOp::Kind::Saturate:   saturate(a); break;
    case FilterOp::Kind::Grayscale: {
        const float s = 1.0f - a;
        const float t[9] = {0.2126f + 0.7874f * s, 0.7152f - 0.7152f * s, 0.0722f - 0.0722f * s,
                            0.2126f - 0.2126f * s, 0.7152f + 0.2848f * s, 0.0722f - 0.0722f * s,
                            0.2126f - 0.2126f * s, 0.7152f - 0.7152f * s, 0.0722f + 0.9278f * s};
        std::copy(t, t + 9, c.m);
        break;
    }
    case FilterOp::Kind::Sepia: {
        const float s = 1.0f - a;
        const float t[9] = {0.393f + 0.607f * s, 0.769f - 0.769f * s, 0.189f - 0.189f * s,
                            0.349f - 0.349f * s, 0.686f + 0.314f * s, 0.168f - 0.168f * s,
                            0.272f - 0.272f * s, 0.534f - 0.534f * s, 0.131f + 0.869f * s};
        std::copy(t, t + 9, c.m);
        break;
    }
    case FilterOp::Kind::HueRotate: {
        const float r = a * 0.017453292519943295f, co = std::cos(r), si = std::sin(r);
        const float t[9] = {0.213f + co * 0.787f - si * 0.213f, 0.715f - co * 0.715f - si * 0.715f, 0.072f - co * 0.072f + si * 0.928f,
                            0.213f - co * 0.213f + si * 0.143f, 0.715f + co * 0.285f + si * 0.140f, 0.072f - co * 0.072f - si * 0.283f,
                            0.213f - co * 0.213f - si * 0.787f, 0.715f - co * 0.715f + si * 0.715f, 0.072f + co * 0.928f + si * 0.072f};
        std::copy(t, t + 9, c.m);
        break;
    }
    case FilterOp::Kind::Blur:
    case FilterOp::Kind::Opacity:
    case FilterOp::Kind::DropShadow:
        break;
    }
    return c;
}

// The color matrix of all but those that spread
gfx::Matrix matrix_of(const FilterOp& op) {
    gfx::Matrix m;
    if (op.kind == FilterOp::Kind::Opacity) {
        m.m[18] = op.amount;
        return m;
    }
    const ColorMatrix c = color_matrix(op);
    for (size_t k = 0; k < 3; ++k) {
        std::copy(c.m + k * 3, c.m + k * 3 + 3, m.m + k * 5);
        m.m[k * 5 + 4] = c.bias;
    }
    return m;
}

gfx::Offset shadow_offset(const FilterOp& op, float scale) {
    const auto px = [scale](float v) { return static_cast<int>(std::round(std::clamp(v * scale, -1e8f, 1e8f))); };
    return {px(op.dx), px(op.dy)};
}

void drop_shadow(uint8_t* px, int w, int h, const FilterOp& op, float scale) {
    const auto [dx, dy] = shadow_offset(op, scale);
    // Room for content that moves out of the buffer but still blurs back into it.
    const int m = std::min(gfx::blur_reach(op.amount * scale), std::max(w, h));
    const int left = std::clamp(-dx, 0, m), top = std::clamp(-dy, 0, m);
    const int aw = w + left + std::clamp(dx, 0, m), ah = h + top + std::clamp(dy, 0, m);
    std::vector<uint8_t> a(static_cast<size_t>(aw) * static_cast<size_t>(ah));
    for (int y = std::max(0, top + dy); y < std::min(ah, h + top + dy); ++y) {
        const uint8_t* from = px + static_cast<size_t>(y - top - dy) * static_cast<size_t>(w) * 4u + 3u;
        for (int x = std::max(0, left + dx); x < std::min(aw, w + left + dx); ++x)
            a[static_cast<size_t>(y) * static_cast<size_t>(aw) + static_cast<size_t>(x)] = from[static_cast<size_t>(x - left - dx) * 4u];
    }
    gfx::blur(gfx::Surface::memory(a.data(), aw, ah, gfx::Format::A8), {op.amount * scale, op.amount * scale, gfx::Edge::Zero});
    const uint8_t straight[4] = {op.color.r, op.color.g, op.color.b, op.color.a};
    uint8_t c[4];
    premultiply_px(straight, c);
    for (int y = 0; y < h; ++y) {
        const uint8_t* cov = a.data() + static_cast<size_t>(y + top) * static_cast<size_t>(aw) + left;
        for (int x = 0; x < w; ++x, px += 4) {
            if (!cov[x] || px[3] == 255) continue;
            uint8_t s[4];
            for (int k = 0; k < 4; ++k) s[k] = div255_round(static_cast<uint32_t>(c[k]) * cov[x]);
            over_premul_px(s, px);
            std::memcpy(px, s, 4);
        }
    }
}

float lum(const float* c) { return 0.3f * c[0] + 0.59f * c[1] + 0.11f * c[2]; }

void set_lum(const float* c, float l, float* o) {
    const float d = l - lum(c);
    for (int k = 0; k < 3; ++k) o[k] = c[k] + d;
    const float y = lum(o), n = std::min({o[0], o[1], o[2]}), x = std::max({o[0], o[1], o[2]});
    if (n < 0.0f && y > n) for (int k = 0; k < 3; ++k) o[k] = y + (o[k] - y) * y / (y - n);
    if (x > 1.0f && x > y) for (int k = 0; k < 3; ++k) o[k] = y + (o[k] - y) * (1.0f - y) / (x - y);
}

float sat(const float* c) { return std::max({c[0], c[1], c[2]}) - std::min({c[0], c[1], c[2]}); }

void set_sat(const float* c, float s, float* o) {
    const float mn = std::min({c[0], c[1], c[2]}), d = sat(c);
    for (int k = 0; k < 3; ++k) o[k] = d > 0.0f ? (c[k] - mn) * s / d : 0.0f;
}

float blend_channel(float b, float s, BlendMode mode) {
    switch (mode) {
    case BlendMode::Multiply:   return b * s;
    case BlendMode::Screen:     return b + s - b * s;
    case BlendMode::Overlay:    return blend_channel(s, b, BlendMode::HardLight);
    case BlendMode::Darken:     return std::min(b, s);
    case BlendMode::Lighten:    return std::max(b, s);
    case BlendMode::ColorDodge: return b <= 0.0f ? 0.0f : (s >= 1.0f ? 1.0f : std::min(1.0f, b / (1.0f - s)));
    case BlendMode::ColorBurn:  return b >= 1.0f ? 1.0f : (s <= 0.0f ? 0.0f : 1.0f - std::min(1.0f, (1.0f - b) / s));
    case BlendMode::HardLight:  return s <= 0.5f ? b * 2.0f * s : b + (2.0f * s - 1.0f) - b * (2.0f * s - 1.0f);
    case BlendMode::SoftLight: {
        if (s <= 0.5f) return b - (1.0f - 2.0f * s) * b * (1.0f - b);
        const float d = b <= 0.25f ? ((16.0f * b - 12.0f) * b + 4.0f) * b : std::sqrt(b);
        return b + (2.0f * s - 1.0f) * (d - b);
    }
    case BlendMode::Difference: return std::fabs(b - s);
    case BlendMode::Exclusion:  return b + s - 2.0f * b * s;
    case BlendMode::Normal:
    case BlendMode::Hue:
    case BlendMode::Saturation:
    case BlendMode::Color:
    case BlendMode::Luminosity:
    case BlendMode::PlusLighter:
        break;
    }
    return s;
}

void blend_color(const float* b, const float* s, BlendMode mode, float* o) {
    float t[3];
    switch (mode) {
    case BlendMode::Hue:        set_sat(s, sat(b), t); set_lum(t, lum(b), o); return;
    case BlendMode::Saturation: set_sat(b, sat(s), t); set_lum(t, lum(b), o); return;
    case BlendMode::Color:      set_lum(s, lum(b), o); return;
    case BlendMode::Luminosity: set_lum(b, lum(s), o); return;
    default: break;
    }
    for (int k = 0; k < 3; ++k) o[k] = blend_channel(b[k], s[k], mode);
}

} // namespace

float filter_outset(const FilterList& filters) {
    float out = 0.0f;
    for (const FilterOp& f : filters) {
        if (f.kind == FilterOp::Kind::Blur) out += static_cast<float>(gfx::blur_reach(f.amount));
        else if (f.kind == FilterOp::Kind::DropShadow)
            out += static_cast<float>(gfx::blur_reach(f.amount)) + std::min(std::ceil(std::max(std::fabs(f.dx), std::fabs(f.dy))), 1e8f);
    }
    return out;
}

int filter_spreads(const FilterList& filters) {
    return static_cast<int>(std::count_if(filters.begin(), filters.end(), [](const FilterOp& f) {
        return f.kind == FilterOp::Kind::Blur || f.kind == FilterOp::Kind::DropShadow;
    }));
}

int filter_reduction(const FilterList& filters, float scale) {
    constexpr float kKeepSigma = 4.0f; // with this much blur left, scaling up again adds no visible error
    constexpr float kMaxCell = 64.0f; // the surface is padded by a few cells
    float sigma = 0.0f;
    for (const FilterOp& f : filters) if (f.kind == FilterOp::Kind::Blur) sigma = std::max(sigma, f.amount * scale);
    return static_cast<int>(std::clamp(sigma / kKeepSigma, 1.0f, kMaxCell));
}

float total_blur(const FilterList& filters) {
    float sum = 0.0f;
    for (const FilterOp& f : filters) if (f.kind == FilterOp::Kind::Blur) sum += f.amount * f.amount;
    return std::sqrt(sum);
}

void filter_chain(const FilterList& filters, float scale, bool repeat_edge, std::vector<gfx::Effect>& out) {
    for (const FilterOp& f : filters) {
        const gfx::Blur blur{f.amount * scale, f.amount * scale, repeat_edge ? gfx::Edge::Repeat : gfx::Edge::Zero};
        if (f.kind == FilterOp::Kind::Blur) {
            if (blur.sigma_x > gfx::kNoBlur) out.push_back(gfx::Effect::of(blur));
        } else if (f.kind != FilterOp::Kind::DropShadow) {
            out.push_back(gfx::Effect::of(matrix_of(f)));
        } else if (!repeat_edge) { // a backdrop has no holes, the shadow is behind it
            const int content = static_cast<int>(out.size()) - 1; // the last step, or the source
            gfx::Matrix shade;
            std::fill(std::begin(shade.m), std::end(shade.m), 0.0f);
            const uint8_t c[3] = {f.color.r, f.color.g, f.color.b};
            for (size_t k = 0; k < 3; ++k) shade.m[k * 5 + 4] = static_cast<float>(c[k]) / 255.0f;
            shade.m[18] = static_cast<float>(f.color.a) / 255.0f;
            out.push_back(gfx::Effect::of(shade));
            out.push_back(gfx::Effect::of(shadow_offset(f, scale)));
            if (blur.sigma_x > gfx::kNoBlur) out.push_back(gfx::Effect::of(blur));
            out.push_back(gfx::Effect::of(gfx::Composite{}));
            out.back().in = content, out.back().in2 = gfx::Effect::kBefore;
        }
    }
}

void apply_filters(uint8_t* px, int w, int h, const FilterList& filters, float scale, bool repeat_edge) {
    const gfx::Surface all = gfx::Surface::memory(px, w, h, gfx::Format::Rgba8);
    for (const FilterOp& f : filters) {
        switch (f.kind) {
        case FilterOp::Kind::Blur:
            gfx::blur(all, {f.amount * scale, f.amount * scale, repeat_edge ? gfx::Edge::Repeat : gfx::Edge::Zero});
            break;
        case FilterOp::Kind::DropShadow:
            drop_shadow(px, w, h, f, scale);
            break;
        default:
            gfx::apply(all, matrix_of(f));
            break;
        }
    }
}

void blend_row(uint8_t* dst, const uint8_t* src, const uint8_t* cov, int n, BlendMode mode) {
    constexpr float k255 = 1.0f / 255.0f;
    for (int i = 0; i < n; ++i, dst += 4, src += 4) {
        const float c = cov[i] * k255;
        const float as = src[3] * k255 * c;
        if (as <= 0.0f && mode != BlendMode::PlusLighter) continue;
        const float ab = dst[3] * k255;
        if (mode == BlendMode::PlusLighter) {
            for (int k = 0; k < 4; ++k) dst[k] = clamp_u8(dst[k] + src[k] * c);
            continue;
        }
        float cs[3], cb[3], o[3];
        for (int k = 0; k < 3; ++k) {
            cs[k] = std::min(1.0f, static_cast<float>(src[k]) / src[3]);
            cb[k] = dst[3] ? std::min(1.0f, static_cast<float>(dst[k]) / dst[3]) : 0.0f;
        }
        blend_color(cb, cs, mode, o);
        for (int k = 0; k < 3; ++k)
            dst[k] = clamp_u8(255.0f * (as * (1.0f - ab) * cs[k] + ab * (1.0f - as) * cb[k] + as * ab * o[k]));
        dst[3] = clamp_u8(255.0f * (as + ab - as * ab));
    }
}

} // namespace brwsr
