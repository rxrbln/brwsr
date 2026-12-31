// Gaussian blur of RGBA8 and coverage buffers, used by filters, backdrops and canvas shadows
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/blur.h"

#include "gfx/shape_math.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace brwsr {

namespace {

constexpr float kDirectSigma = 2.0f; // below this three box passes differ visibly from a Gaussian
constexpr float kWideLines = 4.0f;   // from this many line lengths on the Gaussian is flat across a line
constexpr float kCellSigma = 8.0f;   // blurs that are wide for their line run on averaged cells, this many per sigma
constexpr int   kBatch = 16;         // neighbouring lines blurred together, which the compiler vectorizes

// Weights of a box of width 2 * r + 1 plus two partial samples `edge`.
struct Box {
    int   r = 0;
    float edge = 0.0f;
    float norm = 1.0f;
};

// Box whose variance is a third of the Gaussian's, for three passes.
Box box_for(float sigma) {
    const float var = sigma * sigma / 3.0f;
    Box b;
    b.r = static_cast<int>((std::sqrt(12.0f * var + 1.0f) - 1.0f) * 0.5f);
    const float r = static_cast<float>(b.r);
    const float sum2 = r * (r + 1.0f) * (2.0f * r + 1.0f) / 3.0f;
    b.edge = std::clamp((var * (2.0f * r + 1.0f) - sum2) / (2.0f * ((r + 1.0f) * (r + 1.0f) - var)), 0.0f, 1.0f);
    b.norm = 1.0f / (2.0f * r + 1.0f + 2.0f * b.edge);
    return b;
}

void box_pass(const float* a, float* b, int total, const Box& box) {
    const int r = box.r;
    float sum[kBatch] = {};
    auto at = [&](const float* p, int i) { return p + static_cast<ptrdiff_t>(i) * kBatch; };
    static constexpr float kZero[kBatch] = {};
    for (int i = 0; i < std::min(r, total); ++i)
        for (int k = 0; k < kBatch; ++k) sum[k] += at(a, i)[k];
    for (int i = 0; i < total; ++i) {
        const float* add = i + r < total ? at(a, i + r) : kZero;
        const float* lo = i - r - 1 >= 0 ? at(a, i - r - 1) : kZero;
        const float* hi = i + r + 1 < total ? at(a, i + r + 1) : kZero;
        const float* sub = i - r >= 0 ? at(a, i - r) : kZero;
        float* o = b + static_cast<ptrdiff_t>(i) * kBatch;
        for (int k = 0; k < kBatch; ++k) {
            sum[k] += add[k];
            o[k] = (sum[k] + (lo[k] + hi[k]) * box.edge) * box.norm;
            sum[k] -= sub[k];
        }
    }
}

uint8_t to_sample(float v, uint8_t*) { return static_cast<uint8_t>(std::clamp(v + 0.5f, 0.0f, 255.0f)); }
float to_sample(float v, float*) { return v; }

// Blur of a line that is short compared to sigma: every sample gets nearly the same weight, and the
// extended edges count by the share of the Gaussian beyond them. Needs no padding for any sigma.
template <class T> void wide_blur_line(T* p, size_t step, int n, float sigma, bool extend_edges) {
    double sum = 0.0;
    for (int i = 0; i < n; ++i) sum += static_cast<double>(p[static_cast<size_t>(i) * step]);
    const float inner = static_cast<float>(sum / static_cast<double>(n));
    const float first = extend_edges ? static_cast<float>(p[0]) : 0.0f;
    const float last = extend_edges ? static_cast<float>(p[static_cast<size_t>(n - 1) * step]) : 0.0f;
    const float inv = 0.70710678f / sigma;
    for (int i = 0; i < n; ++i) {
        const float x = static_cast<float>(i) + 0.5f;
        const float before = 0.5f - 0.5f * erf_approx(x * inv);
        const float after = 0.5f - 0.5f * erf_approx((static_cast<float>(n) - x) * inv);
        const float v = first * before + last * after + inner * (1.0f - before - after);
        p[static_cast<size_t>(i) * step] = to_sample(v, p);
    }
}

template <class T> void blur_axes(T* px, int w, int h, int channels, float sigma_x, float sigma_y, bool extend_edges);

} // namespace

int blur_margin(float sigma) {
    return sigma > 0.0f ? static_cast<int>(std::min(std::ceil(sigma * 3.0f), 1e8f)) + 1 : 0;
}

void gaussian_blur(uint8_t* px, int w, int h, int channels, float sigma_x, float sigma_y, bool extend_edges) {
    blur_axes(px, w, h, channels, sigma_x, sigma_y, extend_edges);
}

void gaussian_blur(float* px, int w, int h, int channels, float sigma_x, float sigma_y, bool extend_edges) {
    blur_axes(px, w, h, channels, sigma_x, sigma_y, extend_edges);
}

namespace {

template <class T> void blur_axes(T* px, int w, int h, int channels, float sigma_x, float sigma_y, bool extend_edges) {
    if (!px || w <= 0 || h <= 0 || channels <= 0) return;
    for (int axis = 0; axis < 2; ++axis) {
        const float sigma = axis == 0 ? sigma_x : sigma_y;
        if (!(sigma > 0.05f)) continue;
        const int n = axis == 0 ? w : h;
        const size_t stride = static_cast<size_t>(w) * static_cast<size_t>(channels);
        const size_t step = axis == 0 ? static_cast<size_t>(channels) : stride;
        // Offsets of the first sample of every line: one line per row or column and channel.
        const size_t lines = static_cast<size_t>(axis == 0 ? h : w) * static_cast<size_t>(channels);
        auto line_start = [&](size_t l) -> size_t {
            return axis == 0 ? (l / static_cast<size_t>(channels)) * stride + l % static_cast<size_t>(channels) : l;
        };
        if (sigma >= kWideLines * static_cast<float>(n)) {
            for (size_t l = 0; l < lines; ++l) wide_blur_line(px + line_start(l), step, n, sigma, extend_edges);
            continue;
        }
        // Keeps the padding short. Averaging into cells and interpolating between them blurs too, which counts as part of sigma.
        const int cell = sigma * 2.0f < static_cast<float>(n) ? 1 : std::max(1, static_cast<int>(sigma / kCellSigma));
        const float fc = static_cast<float>(cell);
        const float cell_sigma = cell == 1 ? sigma : std::sqrt(sigma * sigma / (fc * fc) - 0.25f + 1.0f / (12.0f * fc * fc));
        std::vector<float> kernel;
        Box box;
        if (cell_sigma < kDirectSigma) {
            const int r = static_cast<int>(std::ceil(cell_sigma * 3.0f));
            float sum = 0.0f;
            for (int k = 0; k <= r; ++k) {
                kernel.push_back(std::exp(-0.5f * static_cast<float>(k * k) / (cell_sigma * cell_sigma)));
                sum += k == 0 ? kernel.back() : kernel.back() * 2.0f;
            }
            for (float& k : kernel) k /= sum;
        } else {
            box = box_for(cell_sigma);
        }
        const int cells = (n + cell - 1) / cell;
        const int pad = blur_margin(cell_sigma) + 1;
        const int total = cells + pad * 2;
        std::vector<float> a(static_cast<size_t>(total) * kBatch), b(a.size());
        for (size_t l0 = 0; l0 < lines; l0 += kBatch) {
            const int cnt = static_cast<int>(std::min<size_t>(kBatch, lines - l0));
            std::fill(a.begin(), a.end(), 0.0f);
            uint8_t any = 0;
            for (int k = 0; k < cnt; ++k) {
                const T* p = px + line_start(l0 + static_cast<size_t>(k));
                float* o = a.data() + static_cast<size_t>(pad) * kBatch + k;
                const float first = static_cast<float>(p[0]), last = static_cast<float>(p[static_cast<size_t>(n - 1) * step]);
                for (int i = 0; i < n; ++i) {
                    const T v = p[static_cast<size_t>(i) * step];
                    any |= v != T{};
                    o[static_cast<size_t>(i / cell) * kBatch] += static_cast<float>(v);
                }
                if (cell > 1) {
                    if (extend_edges) o[static_cast<size_t>(cells - 1) * kBatch] += last * static_cast<float>(cells * cell - n);
                    for (int i = 0; i < cells; ++i) o[static_cast<size_t>(i) * kBatch] /= fc;
                }
                if (!extend_edges) continue;
                for (int i = 0; i < pad; ++i) {
                    a[static_cast<size_t>(i) * kBatch + static_cast<size_t>(k)] = first;
                    a[static_cast<size_t>(pad + cells + i) * kBatch + static_cast<size_t>(k)] = last;
                }
            }
            if (!any) continue;
            if (!kernel.empty()) {
                const int r = static_cast<int>(kernel.size()) - 1;
                for (int i = pad; i < pad + cells; ++i) {
                    const float* c = a.data() + static_cast<ptrdiff_t>(i) * kBatch;
                    float* o = b.data() + static_cast<ptrdiff_t>(i) * kBatch;
                    for (int k = 0; k < kBatch; ++k) o[k] = c[k] * kernel[0];
                    for (int j = 1; j <= r; ++j) {
                        const float* lo = c - static_cast<ptrdiff_t>(j) * kBatch;
                        const float* hi = c + static_cast<ptrdiff_t>(j) * kBatch;
                        for (int k = 0; k < kBatch; ++k) o[k] += (lo[k] + hi[k]) * kernel[static_cast<size_t>(j)];
                    }
                }
                a.swap(b);
            } else {
                for (int pass = 0; pass < 3; ++pass) {
                    box_pass(a.data(), b.data(), total, box);
                    a.swap(b);
                }
            }
            for (int k = 0; k < cnt; ++k) {
                T* p = px + line_start(l0 + static_cast<size_t>(k));
                const float* s = a.data() + static_cast<size_t>(pad) * kBatch + k;
                if (cell > 1) {
                    for (int i = 0; i < n; ++i) {
                        const float at = (static_cast<float>(i) + 0.5f) / fc - 0.5f;
                        const int c = static_cast<int>(std::floor(at));
                        const float lo = s[static_cast<ptrdiff_t>(c) * kBatch], hi = s[static_cast<ptrdiff_t>(c + 1) * kBatch];
                        p[static_cast<size_t>(i) * step] =
                            to_sample(lo + (hi - lo) * (at - static_cast<float>(c)), p);
                    }
                    continue;
                }
                for (int i = 0; i < n; ++i)
                    p[static_cast<size_t>(i) * step] =
                        to_sample(s[static_cast<size_t>(i) * kBatch], p);
            }
        }
    }
}

} // namespace

} // namespace brwsr
