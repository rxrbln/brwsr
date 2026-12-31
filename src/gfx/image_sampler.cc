// Premultiplied bilinear image sampling with box-filtered levels for minification
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/image_sampler.h"
#include "gfx/pixel_ops.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <list>
#ifndef BRWSR_KRNL
#include <mutex>
#endif
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace brwsr {

namespace {

// Reduced image levels, shared by all raster threads and evicted by size.
class LevelCache {
public:
    using Pixels = std::shared_ptr<const std::vector<uint8_t>>;

    Pixels get(const Image& img, int level, int w, int h) {
        const uint64_t version = (static_cast<uint64_t>(img.content_version.load(std::memory_order_acquire)) << 32) ^
                                 img.anim_version.load(std::memory_order_acquire);
        {
            Lock lk(*this);
            for (auto it = _entries.begin(); it != _entries.end(); ++it) {
                if (it->id == img.image_id && it->version == version && it->level == level) {
                    _entries.splice(_entries.begin(), _entries, it);
                    return it->px;
                }
            }
        }
        auto px = std::make_shared<const std::vector<uint8_t>>(
            area_downscale_premul(img.active_rgba().data(), img.width, img.height, false, w, h));
        Lock lk(*this);
        for (auto it = _entries.begin(); it != _entries.end();) {
            if (it->id == img.image_id && (it->version != version || it->level == level)) {
                _bytes -= it->px->size();
                it = _entries.erase(it);
            } else {
                ++it;
            }
        }
        _entries.push_front({img.image_id, version, level, px});
        _bytes += px->size();
        while (_bytes > kMaxBytes && _entries.size() > 1) {
            _bytes -= _entries.back().px->size();
            _entries.pop_back();
        }
        return px;
    }

private:
    static constexpr size_t kMaxBytes = size_t{64} << 20;

    struct Entry {
        uint64_t id;
        uint64_t version;
        int      level;
        Pixels   px;
    };
#ifndef BRWSR_KRNL
    struct Lock {
        explicit Lock(LevelCache& c) : lk(c._mu) {}
        std::lock_guard<std::mutex> lk;
    };
    std::mutex _mu;
#else
    struct Lock { explicit Lock(LevelCache&) {} };
#endif
    std::list<Entry> _entries;
    size_t _bytes = 0;
};

LevelCache g_levels;

inline int wrap_index(int64_t i, int n) {
    if (i >= 0 && i < n) return static_cast<int>(i);
    i %= n;
    return static_cast<int>(i < 0 ? i + n : i);
}

constexpr uint8_t kClearPx[4] = {0, 0, 0, 0};

} // namespace

void bilerp_scalar(const uint8_t* top, const uint8_t* bottom, uint32_t wx0, uint32_t wx1,
                   uint32_t wy0, uint32_t wy1, uint8_t* out) {
    const uint32_t w00 = wx0 * wy0, w10 = wx1 * wy0, w01 = wx0 * wy1, w11 = wx1 * wy1;
    for (int k = 0; k < 4; ++k)
        out[k] = static_cast<uint8_t>((top[k] * w00 + top[4 + k] * w10 + bottom[k] * w01 + bottom[4 + k] * w11 + 32768u) >> 16);
}

#if defined(__aarch64__) && defined(__ARM_NEON)
namespace {
// The same sum with NEON. Each row is summed first: wx0 + wx1 = 256 keeps it in 16 bits,
// and the total is the same integer as the four products. All steps work on lanes, never
// on wider words, so byte order does not matter.
inline void bilerp_neon(const uint8_t* top, const uint8_t* bottom, uint32_t wx0, uint32_t wx1,
                        uint32_t wy0, uint32_t wy1, uint8_t* out) {
    const uint16x8_t wx = vcombine_u16(vdup_n_u16(static_cast<uint16_t>(wx0)), vdup_n_u16(static_cast<uint16_t>(wx1)));
    const uint16x8_t t = vmulq_u16(vmovl_u8(vld1_u8(top)), wx);
    const uint16x8_t b = vmulq_u16(vmovl_u8(vld1_u8(bottom)), wx);
    const uint16x4_t h0 = vadd_u16(vget_low_u16(t), vget_high_u16(t));
    const uint16x4_t h1 = vadd_u16(vget_low_u16(b), vget_high_u16(b));
    const uint32x4_t sum = vmlal_n_u16(vmull_n_u16(h0, static_cast<uint16_t>(wy0)), h1, static_cast<uint16_t>(wy1));
    uint8_t px[8];
    vst1_u8(px, vmovn_u16(vcombine_u16(vrshrn_n_u32(sum, 16), vdup_n_u16(0))));
    std::memcpy(out, px, 4);
}
} // namespace
#endif

void bilerp(const uint8_t* top, const uint8_t* bottom, uint32_t wx0, uint32_t wx1,
            uint32_t wy0, uint32_t wy1, uint8_t* out) {
#if defined(__aarch64__) && defined(__ARM_NEON)
    bilerp_neon(top, bottom, wx0, wx1, wy0, wy1, out);
#else
    bilerp_scalar(top, bottom, wx0, wx1, wy0, wy1, out);
#endif
}

std::vector<uint8_t> area_downscale_premul(const uint8_t* rgba, int w, int h, bool premultiplied,
                                           int dst_w, int dst_h) {
    std::vector<uint8_t> out(static_cast<size_t>(dst_w) * static_cast<size_t>(dst_h) * 4u);
    // Every source column feeds one output column, or two where it crosses their border.
    struct Feed { int dst; float first; };
    std::vector<Feed> feed(static_cast<size_t>(w));
    const double step_x = static_cast<double>(dst_w) / w;
    for (int x = 0; x < w; ++x) {
        const double a = x * step_x, b = (x + 1) * step_x;
        const int d = std::min(static_cast<int>(a), dst_w - 1);
        feed[static_cast<size_t>(x)] = {d, static_cast<float>(std::min(b, d + 1.0) - a)};
    }
    const float fx = static_cast<float>(step_x);
    std::vector<float> line(static_cast<size_t>(dst_w + 1) * 4u);
    std::vector<float> acc(line.size());
    std::vector<float> carry(line.size());

    const double step_y = static_cast<double>(dst_h) / h;
    int dy = 0;
    auto emit = [&]() {
        uint8_t* o = out.data() + static_cast<size_t>(dy) * dst_w * 4u;
        for (size_t i = 0; i < static_cast<size_t>(dst_w) * 4u; ++i)
            o[i] = static_cast<uint8_t>(std::min(acc[i] + 0.5f, 255.0f));
        acc.swap(carry);
        std::fill(carry.begin(), carry.end(), 0.0f);
        ++dy;
    };
    for (int y = 0; y < h; ++y) {
        std::fill(line.begin(), line.end(), 0.0f);
        const uint8_t* s = rgba + static_cast<size_t>(y) * w * 4u;
        for (int x = 0; x < w; ++x, s += 4) {
            uint8_t p[4];
            if (premultiplied) std::memcpy(p, s, 4);
            else premultiply_px(s, p);
            const Feed& f = feed[static_cast<size_t>(x)];
            float* l = line.data() + static_cast<size_t>(f.dst) * 4u;
            const float w1 = fx - f.first;
            for (int k = 0; k < 4; ++k) l[k] += static_cast<float>(p[k]) * f.first;
            if (w1 > 1e-6f) for (int k = 0; k < 4; ++k) l[4 + k] += static_cast<float>(p[k]) * w1;
        }
        const double a = y * step_y, b = (y + 1) * step_y;
        const float w0 = static_cast<float>(std::min(b, dy + 1.0) - a);
        const float w1 = static_cast<float>(step_y) - w0;
        for (size_t i = 0; i < acc.size(); ++i) acc[i] += line[i] * w0;
        if (w1 > 1e-6f) for (size_t i = 0; i < carry.size(); ++i) carry[i] += line[i] * w1;
        if (b >= dy + 1.0 - 1e-9 && dy < dst_h) emit();
    }
    while (dy < dst_h) emit();
    return out;
}

int ImageSampler::level_for(double src_per_dst) {
    int level = 0;
    // One bilinear lookup covers up to two source pixels per axis.
    while (src_per_dst > 2.0 && level < 30) { src_per_dst *= 0.5; ++level; }
    return level;
}

ImageSampler::ImageSampler(const uint8_t* rgba, int w, int h, bool premultiplied)
    : _px(rgba), _w(w), _h(h), _x1(w), _y1(h), _premul(premultiplied) {}

ImageSampler::ImageSampler(const Image& img, double src_per_dst) {
    const std::vector<uint8_t>& px = img.active_rgba();
    if (img.width <= 0 || img.height <= 0 ||
        px.size() < static_cast<size_t>(img.width) * static_cast<size_t>(img.height) * 4u) return;
    const int level = level_for(src_per_dst);
    _w = img.width;
    _h = img.height;
    if (level > 0) {
        _w = std::max(1, img.width >> level);
        _h = std::max(1, img.height >> level);
        _hold = g_levels.get(img, level, _w, _h);
        _px = _hold->data();
        _premul = true;
        _sx = static_cast<double>(_w) / img.width;
        _sy = static_cast<double>(_h) / img.height;
    } else {
        _px = px.data();
    }
    _x1 = _w;
    _y1 = _h;
}

void ImageSampler::set_bounds(double x0, double y0, double x1, double y1) {
    _x0 = std::clamp(static_cast<int>(std::floor(x0 * _sx + 1e-3)), 0, _w - 1);
    _y0 = std::clamp(static_cast<int>(std::floor(y0 * _sy + 1e-3)), 0, _h - 1);
    _x1 = std::clamp(static_cast<int>(std::ceil(x1 * _sx - 1e-3)), _x0 + 1, _w);
    _y1 = std::clamp(static_cast<int>(std::ceil(y1 * _sy - 1e-3)), _y0 + 1, _h);
}

inline const uint8_t* ImageSampler::texel(int x, int y) const {
    return _px + (static_cast<size_t>(y) * static_cast<size_t>(_w) + static_cast<size_t>(x)) * 4u;
}

bool ImageSampler::row(double u, double v, double du, double dv, int n, uint8_t* out) const {
    const double bias = _nearest ? 0.0 : 0.5;
    // The small offset keeps exact texel positions stable against rounding noise.
    int64_t uf = std::llround((u * _sx - bias) * 65536.0);
    int64_t vf = std::llround((v * _sy - bias) * 65536.0);
    const int64_t duf = std::llround(du * _sx * 65536.0);
    const int64_t dvf = std::llround(dv * _sy * 65536.0);
    uint32_t all_a = 255u;

    if (_edge_x == Edge::Repeat) uf = ((uf % (int64_t{_w} << 16)) + (int64_t{_w} << 16)) % (int64_t{_w} << 16);
    if (_edge_y == Edge::Repeat) vf = ((vf % (int64_t{_h} << 16)) + (int64_t{_h} << 16)) % (int64_t{_h} << 16);

    auto pick = [&](int64_t ix, int64_t iy) -> const uint8_t* {
        if (_edge_x == Edge::Repeat) ix = wrap_index(ix, _w);
        else if (ix < _x0 || ix >= _x1) {
            if (_edge_x == Edge::Transparent) return kClearPx;
            ix = std::clamp<int64_t>(ix, _x0, _x1 - 1);
        }
        if (_edge_y == Edge::Repeat) iy = wrap_index(iy, _h);
        else if (iy < _y0 || iy >= _y1) {
            if (_edge_y == Edge::Transparent) return kClearPx;
            iy = std::clamp<int64_t>(iy, _y0, _y1 - 1);
        }
        return texel(static_cast<int>(ix), static_cast<int>(iy));
    };
    auto store = [&](const uint8_t* s, uint8_t* d) {
        if (_premul) std::memcpy(d, s, 4);
        else premultiply_px(s, d);
        all_a &= d[3];
    };

    const bool exact = duf == 65536 && dvf == 0 && ((uf | vf) & 0xFFFF) == 0;
    if (_nearest || exact) {
        int i = 0;
        const int64_t ix = uf >> 16, iy = vf >> 16;
        if (exact && ix >= _x0 && ix + n <= _x1 && iy >= _y0 && iy < _y1) {
            const uint8_t* s = texel(static_cast<int>(ix), static_cast<int>(iy));
            if (_premul) {
                std::memcpy(out, s, static_cast<size_t>(n) * 4u);
                for (; i < n; ++i) all_a &= out[i * 4 + 3];
                return all_a == 255u;
            }
            for (; i < n; ++i, s += 4, out += 4) store(s, out);
            return all_a == 255u;
        }
        for (; i < n; ++i, uf += duf, vf += dvf, out += 4) store(pick(uf >> 16, vf >> 16), out);
        return all_a == 255u;
    }

    // Stores to `out` could alias the members; locals stay in registers.
    const int64_t x0 = _x0, x1 = _x1, y0 = _y0, y1 = _y1;
    const uint8_t* const px = _px;
    const size_t stride = static_cast<size_t>(_w) * 4u;
    const bool premul = _premul;
    for (int i = 0; i < n; ++i, uf += duf, vf += dvf, out += 4) {
        const int64_t ix = uf >> 16, iy = vf >> 16;
        const uint32_t wx1 = static_cast<uint32_t>((uf & 0xFFFF) + 128) >> 8, wx0 = 256u - wx1;
        const uint32_t wy1 = static_cast<uint32_t>((vf & 0xFFFF) + 128) >> 8, wy0 = 256u - wy1;
        const uint8_t *p00, *p10, *p01, *p11;
        if (ix >= x0 && ix + 1 < x1 && iy >= y0 && iy + 1 < y1) {
            p00 = px + static_cast<size_t>(iy) * stride + static_cast<size_t>(ix) * 4u;
            p10 = p00 + 4;
            p01 = p00 + stride;
            p11 = p01 + 4;
            if (premul || (p00[3] & p10[3] & p01[3] & p11[3]) == 255u) {
                bilerp(p00, p01, wx0, wx1, wy0, wy1, out);
                all_a &= out[3];
                continue;
            }
        } else {
            p00 = pick(ix, iy);
            p10 = pick(ix + 1, iy);
            p01 = pick(ix, iy + 1);
            p11 = pick(ix + 1, iy + 1);
        }
        const uint32_t w00 = wx0 * wy0, w10 = wx1 * wy0, w01 = wx0 * wy1, w11 = wx1 * wy1;
        if (premul || (p00[3] & p10[3] & p01[3] & p11[3]) == 255u) {
            for (int k = 0; k < 4; ++k)
                out[k] = static_cast<uint8_t>((p00[k] * w00 + p10[k] * w10 + p01[k] * w01 + p11[k] * w11 + 32768u) >> 16);
        } else {
            const uint64_t a00 = uint64_t{p00[3]} * w00, a10 = uint64_t{p10[3]} * w10;
            const uint64_t a01 = uint64_t{p01[3]} * w01, a11 = uint64_t{p11[3]} * w11;
            for (int k = 0; k < 3; ++k)
                out[k] = static_cast<uint8_t>((p00[k] * a00 + p10[k] * a10 + p01[k] * a01 + p11[k] * a11 + 8355840u) / 16711680u);
            out[3] = static_cast<uint8_t>((a00 + a10 + a01 + a11 + 32768u) >> 16);
        }
        all_a &= out[3];
    }
    return all_a == 255u;
}

} // namespace brwsr
