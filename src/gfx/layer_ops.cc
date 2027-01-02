// CSS filters and blend modes on premultiplied RGBA8 layers
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/layer_ops.h"
#include "gfx/blur.h"
#include "gfx/pixel_ops.h"
#include "gfx/svg_filter.h"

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
    case FilterOp::Kind::Url:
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

gfx::Offset shadow_offset(const FilterOp& op, const Affine& to_px) {
    const auto px = [](float v) { return static_cast<int>(std::round(std::clamp(v, -1e8f, 1e8f))); };
    return {px(to_px.a * op.dx + to_px.c * op.dy), px(to_px.b * op.dx + to_px.d * op.dy)};
}

gfx::Blur blur_of(const FilterOp& op, const Affine& to_px, gfx::Edge edge) {
    return {op.amount * std::hypot(to_px.a, to_px.b), op.amount * std::hypot(to_px.c, to_px.d), edge};
}

void drop_shadow(uint8_t* px, int w, int h, const FilterOp& op, const Affine& to_px) {
    const auto [dx, dy] = shadow_offset(op, to_px);
    const gfx::Blur blur = blur_of(op, to_px, gfx::Edge::Zero);
    // Room for content that moves out of the buffer but still blurs back into it.
    const int m = std::min(gfx::blur_reach(std::max(blur.sigma_x, blur.sigma_y)), std::max(w, h));
    const int left = std::clamp(-dx, 0, m), top = std::clamp(-dy, 0, m);
    const int aw = w + left + std::clamp(dx, 0, m), ah = h + top + std::clamp(dy, 0, m);
    std::vector<uint8_t> a(static_cast<size_t>(aw) * static_cast<size_t>(ah));
    for (int y = std::max(0, top + dy); y < std::min(ah, h + top + dy); ++y) {
        const uint8_t* from = px + static_cast<size_t>(y - top - dy) * static_cast<size_t>(w) * 4u + 3u;
        for (int x = std::max(0, left + dx); x < std::min(aw, w + left + dx); ++x)
            a[static_cast<size_t>(y) * static_cast<size_t>(aw) + static_cast<size_t>(x)] = from[static_cast<size_t>(x - left - dx) * 4u];
    }
    gfx::blur(gfx::Surface::memory(a.data(), aw, ah, gfx::Format::A8), blur);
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

} // namespace

bool has_svg_filter(const FilterList& filters) { return std::any_of(filters.begin(), filters.end(), [](const FilterOp& f) { return f.kind == FilterOp::Kind::Url; }); }

float filter_outset(const FilterList& filters) {
    float out = 0.0f;
    for (const FilterOp& f : filters) {
        if (f.svg) out += f.svg->reach;
        else if (f.kind == FilterOp::Kind::Blur) out += static_cast<float>(gfx::blur_reach(f.amount));
        else if (f.kind == FilterOp::Kind::DropShadow)
            out += static_cast<float>(gfx::blur_reach(f.amount)) + std::min(std::ceil(std::max(std::fabs(f.dx), std::fabs(f.dy))), 1e8f);
    }
    return out;
}

int filter_spreads(const FilterList& filters) {
    int n = 0;
    for (const FilterOp& f : filters) n += f.kind == FilterOp::Kind::Blur || f.kind == FilterOp::Kind::DropShadow ? 1 : f.svg ? 2 : 0;
    return n;
}

int filter_reduction(const FilterList& filters, float scale) {
    if (has_svg_filter(filters)) return 1;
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
        if (f.kind == FilterOp::Kind::Url) {
            continue; // not for the GPU
        } else if (f.kind == FilterOp::Kind::Blur) {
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
            out.push_back(gfx::Effect::of(shadow_offset(f, {scale, 0, 0, scale})));
            if (blur.sigma_x > gfx::kNoBlur) out.push_back(gfx::Effect::of(blur));
            out.push_back(gfx::Effect::of(gfx::Composite{}));
            out.back().in = content, out.back().in2 = gfx::Effect::kBefore;
        }
    }
}

void apply_filters(uint8_t* px, int w, int h, const FilterList& filters, float scale, bool repeat_edge) {
    apply_filters(px, w, h, filters, Affine{scale, 0, 0, scale}, repeat_edge);
}

void apply_filters(uint8_t* px, int w, int h, const FilterList& filters, const Affine& to_px, bool repeat_edge, const Rect& box) {
    const gfx::Surface all = gfx::Surface::memory(px, w, h, gfx::Format::Rgba8);
    for (const FilterOp& f : filters) {
        switch (f.kind) {
        case FilterOp::Kind::Blur:
            gfx::blur(all, blur_of(f, to_px, repeat_edge ? gfx::Edge::Repeat : gfx::Edge::Zero));
            break;
        case FilterOp::Kind::DropShadow:
            drop_shadow(px, w, h, f, to_px);
            break;
        case FilterOp::Kind::Url:
            if (f.svg) apply_svg_filter_ref(*f.svg, to_px, box, px, w, h);
            break;
        default:
            gfx::apply(all, matrix_of(f));
            break;
        }
    }
}

gfx::Blend blend_of(BlendMode mode) { return static_cast<gfx::Blend>(static_cast<int>(mode) - static_cast<int>(BlendMode::Multiply)); }
static_assert(static_cast<int>(BlendMode::Luminosity) - static_cast<int>(BlendMode::Multiply) == static_cast<int>(gfx::Blend::Luminosity));

void blend_row(uint8_t* dst, const uint8_t* src, const uint8_t* cov, int n, BlendMode mode) {
    constexpr int kPart = 64;
    uint8_t part[kPart * 4];
    float top[kPart * 4], below[kPart * 4];
    for (int x = 0; x < n; x += kPart, dst += kPart * 4, src += kPart * 4, cov += kPart) {
        const int m = std::min(kPart, n - x);
        const bool whole = std::all_of(cov, cov + m, [](uint8_t c) { return c == 255; });
        if (mode == BlendMode::Normal || mode == BlendMode::PlusLighter) {
            if (!whole) for (int i = 0; i < m * 4; ++i) part[i] = div255_round(static_cast<uint32_t>(src[i]) * cov[i / 4]);
            gfx::composite(dst, whole ? src : part, dst, m, {mode == BlendMode::Normal ? gfx::Composite::Op::Over : gfx::Composite::Op::Lighter, {}});
        } else if (whole) {
            gfx::blend(dst, src, dst, m, blend_of(mode));
        } else { // some modes make much of a small error of the colour
            constexpr float k255 = 1.0f / 255.0f;
            for (int i = 0; i < m * 4; ++i) top[i] = static_cast<float>(src[i] * cov[i / 4]) * (k255 * k255), below[i] = static_cast<float>(dst[i]) * k255;
            gfx::blend(below, top, below, m, blend_of(mode));
            for (int i = 0; i < m * 4; ++i) dst[i] = clamp_u8(below[i] * 255.0f);
        }
    }
}

} // namespace brwsr
