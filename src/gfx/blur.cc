// Gaussian blur of RGBA8 and coverage buffers, used by filters, backdrops and canvas shadows
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/blur.h"

#include "gfx/shape_math.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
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

using Four = float __attribute__((vector_size(16)));

Four load4(const float* p) { Four v; std::memcpy(&v, p, sizeof(v)); return v; }

// One output sample of a batch. Sums by name instead of in a loop, which keeps them in registers.
struct BoxSums {
    Four s0{}, s1{}, s2{}, s3{};

    static void lanes(Four& sum, int at, const float* add, const float* lo, const float* hi, const float* sub, float* o, Four edge, Four norm) {
        sum += load4(add + at);
        const Four v = (sum + (load4(lo + at) + load4(hi + at)) * edge) * norm;
        std::memcpy(o + at, &v, sizeof(v));
        sum -= load4(sub + at);
    }
    void step(const float* add, const float* lo, const float* hi, const float* sub, float* o, Four edge, Four norm) {
        lanes(s0, 0, add, lo, hi, sub, o, edge, norm);
        lanes(s1, 4, add, lo, hi, sub, o, edge, norm);
        lanes(s2, 8, add, lo, hi, sub, o, edge, norm);
        lanes(s3, 12, add, lo, hi, sub, o, edge, norm);
    }
};
static_assert(kBatch == 16);

void box_pass(const float* a, float* b, int total, const Box& box) {
    const int r = box.r;
    static constexpr float kZero[kBatch] = {};
    const auto at = [&](int i) { return i >= 0 && i < total ? a + static_cast<ptrdiff_t>(i) * kBatch : kZero; };
    const auto out = [&](int i) { return b + static_cast<ptrdiff_t>(i) * kBatch; };
    const Four edge = Four{} + box.edge, norm = Four{} + box.norm;
    BoxSums sums;
    for (int i = 0; i < std::min(r, total); ++i) {
        sums.s0 += load4(at(i)), sums.s1 += load4(at(i) + 4);
        sums.s2 += load4(at(i) + 8), sums.s3 += load4(at(i) + 12);
    }
    int i = 0;
    for (; i < std::min(r + 1, total); ++i) sums.step(at(i + r), at(i - r - 1), at(i + r + 1), at(i - r), out(i), edge, norm);
    const ptrdiff_t reach = static_cast<ptrdiff_t>(r) * kBatch;
    for (; i + r + 1 < total; ++i) {
        const float* p = at(i);
        sums.step(p + reach, p - reach - kBatch, p + reach + kBatch, p - reach, out(i), edge, norm);
    }
    for (; i < total; ++i) sums.step(at(i + r), at(i - r - 1), at(i + r + 1), at(i - r), out(i), edge, norm);
}

// The loops over a batch take restricted pointers, without which the compiler does not vectorize them at -O2.
void add_pair(const float* __restrict lo, const float* __restrict hi, float weight, float* __restrict o) {
    for (int k = 0; k < kBatch; ++k) o[k] += (lo[k] + hi[k]) * weight;
}

uint8_t to_sample(float v, uint8_t*) { return static_cast<uint8_t>(std::clamp(static_cast<int16_t>(v + 0.5f), int16_t{0}, int16_t{255})); }
float to_sample(float v, float*) { return v; }

// Samples of a batch: `groups` runs of `Run` lines that are neighbours in memory, a run `apart` from the next.
template <int Run> struct Batch {
    size_t step;  // from one sample of a line to the next
    size_t apart;
    int groups;

    template <class T> static void load(const T* __restrict s, float* __restrict o) {
        for (int k = 0; k < Run; ++k) o[k] = static_cast<float>(s[k]);
    }
    template <class T> static void store(const float* __restrict s, T* __restrict o) {
        for (int k = 0; k < Run; ++k) o[k] = to_sample(s[k], o);
    }
    template <class T> bool read(const T* p, float* o, int n) const { // false if all are zero
        bool any = false;
        for (int i = 0; i < n; ++i, p += step, o += kBatch)
            for (int g = 0; g < groups; ++g) {
                const T* s = p + static_cast<size_t>(g) * apart;
                load(s, o + g * Run);
                for (int k = 0; k < Run && !any; ++k) any = s[k] != T{};
            }
        return any;
    }
    template <class T> void write(const float* s, T* p, int n) const {
        for (int i = 0; i < n; ++i, p += step, s += kBatch)
            for (int g = 0; g < groups; ++g) store(s + g * Run, p + static_cast<size_t>(g) * apart);
    }
};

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
        std::vector<float> samples(cell > 1 ? static_cast<size_t>(n) * kBatch : 0);
        auto run = [&](const auto& batch, T* p) {
            float* in = a.data() + static_cast<size_t>(pad) * kBatch;
            if (!batch.read(p, cell > 1 ? samples.data() : in, n)) return;
            if (cell > 1) {
                std::fill_n(in, static_cast<size_t>(cells) * kBatch, 0.0f);
                for (int i = 0; i < cells * cell; ++i) {
                    if (i >= n && !extend_edges) break;
                    const float* v = samples.data() + static_cast<size_t>(std::min(i, n - 1)) * kBatch;
                    float* o = in + static_cast<size_t>(i / cell) * kBatch;
                    for (int k = 0; k < kBatch; ++k) o[k] += v[k];
                }
                for (size_t i = 0; i < static_cast<size_t>(cells) * kBatch; ++i) in[i] /= fc;
            }
            const float* first = cell > 1 ? samples.data() : in;
            const float* last = first + static_cast<size_t>(n - 1) * kBatch;
            for (int i = 0; i < pad; ++i) {
                float* before = a.data() + static_cast<size_t>(i) * kBatch;
                float* after = in + static_cast<size_t>(cells + i) * kBatch;
                for (int k = 0; k < kBatch; ++k) {
                    before[k] = extend_edges ? first[k] : 0.0f;
                    after[k] = extend_edges ? last[k] : 0.0f;
                }
            }
            if (!kernel.empty()) {
                const int r = static_cast<int>(kernel.size()) - 1;
                for (int i = pad; i < pad + cells; ++i) {
                    const float* c = a.data() + static_cast<ptrdiff_t>(i) * kBatch;
                    float* o = b.data() + static_cast<ptrdiff_t>(i) * kBatch;
                    for (int k = 0; k < kBatch; ++k) o[k] = c[k] * kernel[0];
                    for (int j = 1; j <= r; ++j) {
                        const ptrdiff_t by = static_cast<ptrdiff_t>(j) * kBatch;
                        add_pair(c - by, c + by, kernel[static_cast<size_t>(j)], o);
                    }
                }
                a.swap(b);
            } else {
                for (int pass = 0; pass < 3; ++pass) {
                    box_pass(a.data(), b.data(), total, box);
                    a.swap(b);
                }
            }
            const float* out = a.data() + static_cast<size_t>(pad) * kBatch;
            if (cell > 1) {
                for (int i = 0; i < n; ++i) {
                    const float at = (static_cast<float>(i) + 0.5f) / fc - 0.5f;
                    const int c = static_cast<int>(std::floor(at));
                    const float part = at - static_cast<float>(c);
                    const float* lo = out + static_cast<ptrdiff_t>(c) * kBatch;
                    const float* hi = lo + kBatch;
                    float* o = samples.data() + static_cast<size_t>(i) * kBatch;
                    for (int k = 0; k < kBatch; ++k) o[k] = lo[k] + (hi[k] - lo[k]) * part;
                }
                out = samples.data();
            }
            batch.write(out, p, n);
        };
        if (axis == 1) {
            size_t l = 0;
            for (; l + kBatch <= lines; l += kBatch) run(Batch<kBatch>{stride, 0, 1}, px + l);
            if (l < lines) run(Batch<1>{stride, 1, static_cast<int>(lines - l)}, px + l);
            continue;
        }
        const int rows = kBatch / (channels == 4 ? 4 : 1);
        for (int y = 0; y < h; y += rows) {
            T* row = px + static_cast<size_t>(y) * stride;
            const int cnt = std::min(rows, h - y);
            if (channels == 4) run(Batch<4>{step, stride, cnt}, row);
            else for (int c = 0; c < channels; ++c) run(Batch<1>{step, stride, cnt}, row + c);
        }
    }
}

} // namespace

} // namespace brwsr
