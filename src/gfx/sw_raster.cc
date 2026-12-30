// Fast antialiased software 2D DisplayList rasterizer implementation
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/sw_raster.h"
#include "abi/utf8.h"
#include "gfx/svg.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace brwsr {

namespace {

struct IClip {
    int x0, y0, x1, y1;
    IClip intersect(const IClip& o) const {
        return {std::max(x0, o.x0), std::max(y0, o.y0), std::min(x1, o.x1), std::min(y1, o.y1)};
    }
    bool empty() const { return x0 >= x1 || y0 >= y1; }
};

// Exact division by 255 without hardware divide (valid for all x in 0..65534).
inline uint8_t div255(uint32_t x) {
    return static_cast<uint8_t>((x + 1u + (x >> 8)) >> 8);
}

// Endian-safe byte-order RGBA8 opaque span fill (auto-vectorizes to SSE2/AVX2/NEON/AltiVec).
inline void fill_span_opaque(uint8_t* dst, int count, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (count <= 0) return;
    const uint8_t px[4] = {r, g, b, a};
    uint32_t word;
    std::memcpy(&word, px, 4);
    int i = 0;
    for (; i + 4 <= count; i += 4, dst += 16) {
        std::memcpy(dst + 0,  &word, 4);
        std::memcpy(dst + 4,  &word, 4);
        std::memcpy(dst + 8,  &word, 4);
        std::memcpy(dst + 12, &word, 4);
    }
    for (; i < count; ++i, dst += 4) {
        std::memcpy(dst, &word, 4);
    }
}

// Fast division-free solid-color span alpha blend (byte-order RGBA8, big-endian safe).
inline void blend_span_solid(uint8_t* dst, int count, uint8_t sr, uint8_t sg, uint8_t sb, uint8_t sa) {
    if (count <= 0 || sa == 0) return;
    if (sa == 255) {
        fill_span_opaque(dst, count, sr, sg, sb, 255);
        return;
    }
    const uint32_t a = sa;
    const uint32_t inv = 255u - a;
    const uint32_t sr_a = static_cast<uint32_t>(sr) * a + 127u;
    const uint32_t sg_a = static_cast<uint32_t>(sg) * a + 127u;
    const uint32_t sb_a = static_cast<uint32_t>(sb) * a + 127u;
    for (int i = 0; i < count; ++i, dst += 4) {
        dst[0] = div255(sr_a + static_cast<uint32_t>(dst[0]) * inv);
        dst[1] = div255(sg_a + static_cast<uint32_t>(dst[1]) * inv);
        dst[2] = div255(sb_a + static_cast<uint32_t>(dst[2]) * inv);
        dst[3] = static_cast<uint8_t>(a + div255(static_cast<uint32_t>(dst[3]) * inv + 127u));
    }
}

inline void blend_px(uint8_t* dst, uint8_t sr, uint8_t sg, uint8_t sb, uint8_t sa) {
    if (sa == 0) return;
    if (sa == 255) {
        dst[0] = sr; dst[1] = sg; dst[2] = sb; dst[3] = 255;
        return;
    }
    const uint32_t a = sa;
    const uint32_t inv = 255u - a;
    dst[0] = div255(static_cast<uint32_t>(sr) * a + static_cast<uint32_t>(dst[0]) * inv + 127u);
    dst[1] = div255(static_cast<uint32_t>(sg) * a + static_cast<uint32_t>(dst[1]) * inv + 127u);
    dst[2] = div255(static_cast<uint32_t>(sb) * a + static_cast<uint32_t>(dst[2]) * inv + 127u);
    dst[3] = static_cast<uint8_t>(a + div255(static_cast<uint32_t>(dst[3]) * inv + 127u));
}

// Composite a premultiplied RGBA8 source pixel over a premultiplied/opaque RGBA8 destination pixel.
inline void blend_premul_px(uint8_t* dst, uint8_t pr, uint8_t pg, uint8_t pb, uint8_t pa) {
    if (pa == 0) return;
    if (pa == 255) {
        dst[0] = pr; dst[1] = pg; dst[2] = pb; dst[3] = 255;
        return;
    }
    const uint32_t inv = 255u - static_cast<uint32_t>(pa);
    const uint32_t r = static_cast<uint32_t>(pr) + div255(static_cast<uint32_t>(dst[0]) * inv + 127u);
    const uint32_t g = static_cast<uint32_t>(pg) + div255(static_cast<uint32_t>(dst[1]) * inv + 127u);
    const uint32_t b = static_cast<uint32_t>(pb) + div255(static_cast<uint32_t>(dst[2]) * inv + 127u);
    const uint32_t a = static_cast<uint32_t>(pa) + div255(static_cast<uint32_t>(dst[3]) * inv + 127u);
    dst[0] = static_cast<uint8_t>(r > 255u ? 255u : r);
    dst[1] = static_cast<uint8_t>(g > 255u ? 255u : g);
    dst[2] = static_cast<uint8_t>(b > 255u ? 255u : b);
    dst[3] = static_cast<uint8_t>(a > 255u ? 255u : a);
}

inline void clear_rows(uint8_t* fb, int w, int y0, int y1, Color c) {
    for (int y = y0; y < y1; ++y) {
        fill_span_opaque(fb + static_cast<size_t>(y) * w * 4, w, c.r, c.g, c.b, 255);
    }
}

// Signed distance to axis-aligned rounded box centered at origin with half-extents (hx, hy) and corner radius r
inline float sd_rounded_box(float px, float py, float hx, float hy, float r) {
    float qx = std::fabs(px) - hx + r;
    float qy = std::fabs(py) - hy + r;
    float mx = std::max(qx, 0.0f), my = std::max(qy, 0.0f);
    return std::min(std::max(qx, qy), 0.0f) + std::sqrt(mx * mx + my * my) - r;
}

struct RClip {
    ClipShape shape = ClipShape::Rect;
    float cx = 0.0f, cy = 0.0f, hx = 0.0f, hy = 0.0f, rad = 0.0f;
    std::shared_ptr<const ClipGeo> geo; // pixel-space polygon vertices for Polygon
};

inline bool point_in_poly_px(float px, float py, const ClipGeo& geo) {
    const size_t n = geo.poly.size();
    if (n < 3) return false;
    if (geo.even_odd) {
        bool inside = false;
        for (size_t i = 0, j = n - 1; i < n; j = i++) {
            float xi = geo.poly[i].first, yi = geo.poly[i].second;
            float xj = geo.poly[j].first, yj = geo.poly[j].second;
            if (((yi > py) != (yj > py)) && (px < (xj - xi) * (py - yi) / (yj - yi) + xi))
                inside = !inside;
        }
        return inside;
    }
    int wn = 0;
    for (size_t i = 0; i < n; ++i) {
        size_t j = (i + 1) % n;
        float xi = geo.poly[i].first, yi = geo.poly[i].second;
        float xj = geo.poly[j].first, yj = geo.poly[j].second;
        if (yi <= py) {
            if (yj > py && (xj - xi) * (py - yi) - (px - xi) * (yj - yi) > 0.0f) ++wn;
        } else {
            if (yj <= py && (xj - xi) * (py - yi) - (px - xi) * (yj - yi) < 0.0f) --wn;
        }
    }
    return wn != 0;
}

inline float rclip_cov(int x, int y, const std::vector<RClip>& rclips) {
    float cov = 1.0f;
    const float fx = static_cast<float>(x) + 0.5f;
    const float fy = static_cast<float>(y) + 0.5f;
    for (const auto& rc : rclips) {
        if (rc.shape == ClipShape::Rect) {
            float d = sd_rounded_box(fx - rc.cx, fy - rc.cy, rc.hx, rc.hy, rc.rad);
            if (d >= 0.5f) return 0.0f;
            if (d > -0.5f) cov = std::min(cov, 0.5f - d);
        } else if (rc.shape == ClipShape::Circle) {
            float d = std::hypot(fx - rc.cx, fy - rc.cy) - rc.hx;
            if (d >= 0.5f) return 0.0f;
            if (d > -0.5f) cov = std::min(cov, 0.5f - d);
        } else if (rc.shape == ClipShape::Ellipse) {
            if (rc.hx <= 1e-4f || rc.hy <= 1e-4f) return 0.0f;
            float dx = (fx - rc.cx) / rc.hx;
            float dy = (fy - rc.cy) / rc.hy;
            float k0 = std::hypot(dx, dy);
            if (k0 < 1e-5f) continue;
            float k1 = std::hypot(dx / rc.hx, dy / rc.hy);
            float d = (k0 - 1.0f) * k0 / std::max(1e-5f, k1);
            if (d >= 0.5f) return 0.0f;
            if (d > -0.5f) cov = std::min(cov, 0.5f - d);
        } else if (rc.shape == ClipShape::Polygon && rc.geo) {
            // 2x2 subpixel supersampling for smooth antialiased polygon edges
            static constexpr float kOff[2] = {0.25f, 0.75f};
            int hits = 0;
            for (int sy = 0; sy < 2; ++sy)
                for (int sx = 0; sx < 2; ++sx)
                    if (point_in_poly_px(static_cast<float>(x) + kOff[sx], static_cast<float>(y) + kOff[sy], *rc.geo))
                        ++hits;
            if (hits == 0) return 0.0f;
            if (hits < 4) cov = std::min(cov, static_cast<float>(hits) * 0.25f);
        }
    }
    return cov;
}

#ifdef BRWSR_KRNL
std::vector<uint8_t> g_blur_buf_a;
std::vector<uint8_t> g_blur_buf_b;
#else
thread_local std::vector<uint8_t> g_blur_buf_a;
thread_local std::vector<uint8_t> g_blur_buf_b;
#endif

// Fast O(1)-per-pixel 2-pass separable box blur for CSS `backdrop-filter: blur(Npx)`
void draw_backdrop_blur(uint8_t* fb, int w, int h, const IClip& clip, const std::vector<RClip>& rclips,
                        Rect r, float radius, float blur_px) {
    if (r.empty() || blur_px < 0.5f) return;
    int x0 = std::max(clip.x0, static_cast<int>(std::floor(r.x)));
    int y0 = std::max(clip.y0, static_cast<int>(std::floor(r.y)));
    int x1 = std::min(clip.x1, static_cast<int>(std::ceil(r.x + r.w)));
    int y1 = std::min(clip.y1, static_cast<int>(std::ceil(r.y + r.h)));
    x0 = std::clamp(x0, 0, w); x1 = std::clamp(x1, 0, w);
    y0 = std::clamp(y0, 0, h); y1 = std::clamp(y1, 0, h);
    if (x0 >= x1 || y0 >= y1) return;

    const int rad_i = std::clamp(static_cast<int>(std::round(blur_px)), 1, 32);
    const int sx0 = std::max(0, x0 - rad_i);
    const int sy0 = std::max(0, y0 - rad_i);
    const int sx1 = std::min(w, x1 + rad_i);
    const int sy1 = std::min(h, y1 + rad_i);
    const int bw = sx1 - sx0;
    const int bh = sy1 - sy0;
    if (bw <= 0 || bh <= 0) return;

    const size_t need = static_cast<size_t>(bw) * static_cast<size_t>(bh) * 3u;
    auto& bufA = g_blur_buf_a;
    auto& bufB = g_blur_buf_b;
    if (bufA.size() < need) bufA.resize(need);
    if (bufB.size() < need) bufB.resize(need);
    for (int y = 0; y < bh; ++y) {
        const uint8_t* src = fb + (static_cast<size_t>(sy0 + y) * w + sx0) * 4;
        uint8_t* dst = bufA.data() + static_cast<size_t>(y) * bw * 3;
        for (int x = 0; x < bw; ++x, src += 4, dst += 3) {
            dst[0] = src[0]; dst[1] = src[1]; dst[2] = src[2];
        }
    }

    const uint32_t win = static_cast<uint32_t>(rad_i * 2 + 1);
    const uint32_t recip = (65536u + (win >> 1)) / win;
    for (int pass = 0; pass < 2; ++pass) {
        // Horizontal sliding-window pass: bufA -> bufB
        for (int y = 0; y < bh; ++y) {
            const uint8_t* srow = bufA.data() + static_cast<size_t>(y) * bw * 3;
            uint8_t* drow = bufB.data() + static_cast<size_t>(y) * bw * 3;
            uint32_t sr = static_cast<uint32_t>(srow[0]) * static_cast<uint32_t>(rad_i + 1);
            uint32_t sg = static_cast<uint32_t>(srow[1]) * static_cast<uint32_t>(rad_i + 1);
            uint32_t sb = static_cast<uint32_t>(srow[2]) * static_cast<uint32_t>(rad_i + 1);
            for (int k = 1; k <= rad_i; ++k) {
                int cx = std::min(k, bw - 1);
                sr += srow[cx * 3 + 0]; sg += srow[cx * 3 + 1]; sb += srow[cx * 3 + 2];
            }
            for (int x = 0; x < bw; ++x) {
                drow[x * 3 + 0] = static_cast<uint8_t>((sr * recip + 0x8000u) >> 16);
                drow[x * 3 + 1] = static_cast<uint8_t>((sg * recip + 0x8000u) >> 16);
                drow[x * 3 + 2] = static_cast<uint8_t>((sb * recip + 0x8000u) >> 16);
                int rem_x = std::max(0, x - rad_i);
                int add_x = std::min(bw - 1, x + rad_i + 1);
                sr = sr + srow[add_x * 3 + 0] - srow[rem_x * 3 + 0];
                sg = sg + srow[add_x * 3 + 1] - srow[rem_x * 3 + 1];
                sb = sb + srow[add_x * 3 + 2] - srow[rem_x * 3 + 2];
            }
        }
        // Vertical sliding-window pass: bufB -> bufA
        const size_t stride = static_cast<size_t>(bw) * 3;
        for (int x = 0; x < bw; ++x) {
            const uint8_t* scol = bufB.data() + static_cast<size_t>(x) * 3;
            uint8_t* dcol = bufA.data() + static_cast<size_t>(x) * 3;
            uint32_t sr = static_cast<uint32_t>(scol[0]) * static_cast<uint32_t>(rad_i + 1);
            uint32_t sg = static_cast<uint32_t>(scol[1]) * static_cast<uint32_t>(rad_i + 1);
            uint32_t sb = static_cast<uint32_t>(scol[2]) * static_cast<uint32_t>(rad_i + 1);
            for (int k = 1; k <= rad_i; ++k) {
                int cy = std::min(k, bh - 1);
                const uint8_t* p = scol + static_cast<size_t>(cy) * stride;
                sr += p[0]; sg += p[1]; sb += p[2];
            }
            for (int y = 0; y < bh; ++y) {
                uint8_t* dp = dcol + static_cast<size_t>(y) * stride;
                dp[0] = static_cast<uint8_t>((sr * recip + 0x8000u) >> 16);
                dp[1] = static_cast<uint8_t>((sg * recip + 0x8000u) >> 16);
                dp[2] = static_cast<uint8_t>((sb * recip + 0x8000u) >> 16);
                int rem_y = std::max(0, y - rad_i);
                int add_y = std::min(bh - 1, y + rad_i + 1);
                const uint8_t* pr = scol + static_cast<size_t>(rem_y) * stride;
                const uint8_t* pa = scol + static_cast<size_t>(add_y) * stride;
                sr = sr + pa[0] - pr[0];
                sg = sg + pa[1] - pr[1];
                sb = sb + pa[2] - pr[2];
            }
        }
    }

    const float rad = std::clamp(radius, 0.0f, std::min(r.w, r.h) * 0.5f);
    const float cx = r.x + r.w * 0.5f, cy = r.y + r.h * 0.5f;
    const float hx = r.w * 0.5f, hy = r.h * 0.5f;
    const bool has_round = (rad >= 0.5f);
    const bool has_rclip = !rclips.empty();

    for (int y = y0; y < y1; ++y) {
        uint8_t* dst = fb + (static_cast<size_t>(y) * w + x0) * 4;
        const uint8_t* src = bufA.data() + (static_cast<size_t>(y - sy0) * bw + (x0 - sx0)) * 3;
        const float py = (static_cast<float>(y) + 0.5f) - cy;
        for (int x = x0; x < x1; ++x, dst += 4, src += 3) {
            float cov = 1.0f;
            if (has_round) {
                float d = sd_rounded_box((static_cast<float>(x) + 0.5f) - cx, py, hx, hy, rad);
                if (d >= 0.5f) continue;
                if (d > -0.5f) cov = 0.5f - d;
            }
            if (has_rclip) {
                cov *= rclip_cov(x, y, rclips);
                if (cov <= 0.0f) continue;
            }
            if (cov >= 0.999f) {
                dst[0] = src[0]; dst[1] = src[1]; dst[2] = src[2];
            } else {
                blend_px(dst, src[0], src[1], src[2], clamp_u8(cov * 255.0f));
            }
        }
    }
}

void draw_fill_rect(uint8_t* fb, int w, const IClip& clip, const std::vector<RClip>& rclips,
                    Rect r, Color c, float radius, float opacity) {
    uint8_t a = clamp_u8(static_cast<float>(c.a) * opacity);
    if (a == 0 || r.empty()) return;

    int x0 = std::max(clip.x0, static_cast<int>(std::floor(r.x)));
    int y0 = std::max(clip.y0, static_cast<int>(std::floor(r.y)));
    int x1 = std::min(clip.x1, static_cast<int>(std::ceil(r.x + r.w)));
    int y1 = std::min(clip.y1, static_cast<int>(std::ceil(r.y + r.h)));
    if (x0 >= x1 || y0 >= y1) return;

    float rad = std::clamp(radius, 0.0f, std::min(r.w, r.h) * 0.5f);
    if (rad < 0.5f && rclips.empty()) {
        const int span = x1 - x0;
        if (a == 255) {
            for (int y = y0; y < y1; ++y) {
                fill_span_opaque(fb + (static_cast<size_t>(y) * w + x0) * 4, span, c.r, c.g, c.b, 255);
            }
        } else {
            for (int y = y0; y < y1; ++y) {
                blend_span_solid(fb + (static_cast<size_t>(y) * w + x0) * 4, span, c.r, c.g, c.b, a);
            }
        }
        return;
    }

    float cx = r.x + r.w * 0.5f, cy = r.y + r.h * 0.5f;
    float hx = r.w * 0.5f, hy = r.h * 0.5f;
    const bool has_rclip = !rclips.empty();

    if (!has_rclip && rad >= 0.5f) {
        const int top_end   = std::clamp(static_cast<int>(std::ceil(r.y + rad)), y0, y1);
        const int bot_start = std::clamp(static_cast<int>(std::floor(r.y + r.h - rad)), top_end, y1);
        const int ix0       = std::clamp(static_cast<int>(std::ceil(r.x + 0.5f)), x0, x1);
        const int ix1       = std::clamp(static_cast<int>(std::floor(r.x + r.w - 0.5f)), ix0, x1);
        const int cx0       = std::clamp(static_cast<int>(std::ceil(r.x + rad)), x0, x1);
        const int cx1       = std::clamp(static_cast<int>(std::floor(r.x + r.w - rad)), cx0, x1);

        auto render_corner_row = [&](int y) {
            uint8_t* row_base = fb + static_cast<size_t>(y) * w * 4;
            const float py = (static_cast<float>(y) + 0.5f) - cy;
            for (int x = x0; x < cx0; ++x) {
                float d = sd_rounded_box((static_cast<float>(x) + 0.5f) - cx, py, hx, hy, rad);
                if (d >= 0.5f) continue;
                uint8_t sa = (d <= -0.5f) ? a : clamp_u8(static_cast<float>(a) * (0.5f - d));
                if (sa) blend_px(row_base + static_cast<size_t>(x) * 4, c.r, c.g, c.b, sa);
            }
            if (cx1 > cx0) {
                float dy = std::fabs(py) - hy;
                if (dy < 0.5f) {
                    uint8_t sa = (dy <= -0.5f) ? a : clamp_u8(static_cast<float>(a) * (0.5f - dy));
                    if (sa) blend_span_solid(row_base + static_cast<size_t>(cx0) * 4, cx1 - cx0, c.r, c.g, c.b, sa);
                }
            }
            for (int x = cx1; x < x1; ++x) {
                float d = sd_rounded_box((static_cast<float>(x) + 0.5f) - cx, py, hx, hy, rad);
                if (d >= 0.5f) continue;
                uint8_t sa = (d <= -0.5f) ? a : clamp_u8(static_cast<float>(a) * (0.5f - d));
                if (sa) blend_px(row_base + static_cast<size_t>(x) * 4, c.r, c.g, c.b, sa);
            }
        };

        for (int y = y0; y < top_end; ++y) render_corner_row(y);
        for (int y = top_end; y < bot_start; ++y) {
            uint8_t* row_base = fb + static_cast<size_t>(y) * w * 4;
            for (int x = x0; x < ix0; ++x) {
                float d = std::fabs((static_cast<float>(x) + 0.5f) - cx) - hx;
                if (d >= 0.5f) continue;
                uint8_t sa = (d <= -0.5f) ? a : clamp_u8(static_cast<float>(a) * (0.5f - d));
                if (sa) blend_px(row_base + static_cast<size_t>(x) * 4, c.r, c.g, c.b, sa);
            }
            if (ix1 > ix0) {
                blend_span_solid(row_base + static_cast<size_t>(ix0) * 4, ix1 - ix0, c.r, c.g, c.b, a);
            }
            for (int x = ix1; x < x1; ++x) {
                float d = std::fabs((static_cast<float>(x) + 0.5f) - cx) - hx;
                if (d >= 0.5f) continue;
                uint8_t sa = (d <= -0.5f) ? a : clamp_u8(static_cast<float>(a) * (0.5f - d));
                if (sa) blend_px(row_base + static_cast<size_t>(x) * 4, c.r, c.g, c.b, sa);
            }
        }
        for (int y = bot_start; y < y1; ++y) render_corner_row(y);
        return;
    }

    for (int y = y0; y < y1; ++y) {
        uint8_t* row = fb + (static_cast<size_t>(y) * w + x0) * 4;
        float py = (static_cast<float>(y) + 0.5f) - cy;
        for (int x = x0; x < x1; ++x, row += 4) {
            float cov = 1.0f;
            if (rad >= 0.5f) {
                float d = sd_rounded_box((static_cast<float>(x) + 0.5f) - cx, py, hx, hy, rad);
                if (d >= 0.5f) continue;
                if (d > -0.5f) cov = 0.5f - d;
            }
            if (has_rclip) {
                cov *= rclip_cov(x, y, rclips);
                if (cov <= 0.0f) continue;
            }
            if (cov >= 0.999f) blend_px(row, c.r, c.g, c.b, a);
            else blend_px(row, c.r, c.g, c.b, clamp_u8(static_cast<float>(a) * cov));
        }
    }
}

void draw_shadow_rect(uint8_t* fb, int w, const IClip& clip, const std::vector<RClip>& rclips,
                      const DrawCmd& cmd, Rect r, float radius, float blur_in) {
    float blur = std::max(1.0f, blur_in);
    int pad = static_cast<int>(std::ceil(blur * 1.5f));
    int x0 = std::max(clip.x0, static_cast<int>(std::floor(r.x)) - pad);
    int y0 = std::max(clip.y0, static_cast<int>(std::floor(r.y)) - pad);
    int x1 = std::min(clip.x1, static_cast<int>(std::ceil(r.x + r.w)) + pad);
    int y1 = std::min(clip.y1, static_cast<int>(std::ceil(r.y + r.h)) + pad);
    if (x0 >= x1 || y0 >= y1) return;

    const float cx = r.x + r.w * 0.5f, cy = r.y + r.h * 0.5f;
    const float hx = r.w * 0.5f, hy = r.h * 0.5f;
    const float rad = std::clamp(radius, 0.0f, std::min(hx, hy));
    const float base_a = static_cast<float>(cmd.color.a) * cmd.opacity;
    if (base_a <= 0.5f) return;
    const float inv_denom = 1.0f / (blur * 1.25f);
    const float shift = blur * 0.25f;
    const bool has_rclip = !rclips.empty();

    auto shadow_alpha = [&](float d) -> uint8_t {
        if (d >= blur) return 0;
        float t = std::clamp(1.0f - (d + shift) * inv_denom, 0.0f, 1.0f);
        return clamp_u8(base_a * t * t);
    };

    if (!has_rclip) {
        const float flat_y_lim = hy - rad;
        const int left_end    = std::clamp(static_cast<int>(std::ceil(r.x + rad)), x0, x1);
        const int right_start = std::clamp(static_cast<int>(std::floor(r.x + r.w - rad)), left_end, x1);

        for (int y = y0; y < y1; ++y) {
            uint8_t* row_base = fb + static_cast<size_t>(y) * w * 4;
            const float py = (static_cast<float>(y) + 0.5f) - cy;
            const float ay = std::fabs(py);

            if (ay >= flat_y_lim) {
                // Top / bottom bands: 2D SDF only in left & right corner spans; 1D constant span in middle
                for (int x = x0; x < left_end; ++x) {
                    float d = sd_rounded_box((static_cast<float>(x) + 0.5f) - cx, py, hx, hy, rad);
                    uint8_t a = shadow_alpha(d);
                    if (a) blend_px(row_base + static_cast<size_t>(x) * 4, cmd.color.r, cmd.color.g, cmd.color.b, a);
                }
                if (right_start > left_end) {
                    uint8_t a = shadow_alpha(ay - hy);
                    if (a) blend_span_solid(row_base + static_cast<size_t>(left_end) * 4,
                                            right_start - left_end, cmd.color.r, cmd.color.g, cmd.color.b, a);
                }
                for (int x = right_start; x < x1; ++x) {
                    float d = sd_rounded_box((static_cast<float>(x) + 0.5f) - cx, py, hx, hy, rad);
                    uint8_t a = shadow_alpha(d);
                    if (a) blend_px(row_base + static_cast<size_t>(x) * 4, cmd.color.r, cmd.color.g, cmd.color.b, a);
                }
            } else {
                // Middle vertical band: purely 1D (zero sqrt!), constant span across interior
                const float dy = ay - hy;
                const float flat_half_x = std::max(0.0f, hx + std::max(dy, -shift));
                const int mid_x0 = std::clamp(static_cast<int>(std::ceil(cx - flat_half_x)), x0, x1);
                const int mid_x1 = std::clamp(static_cast<int>(std::floor(cx + flat_half_x)), mid_x0, x1);
                for (int x = x0; x < mid_x0; ++x) {
                    float d = std::max(std::fabs((static_cast<float>(x) + 0.5f) - cx) - hx, dy);
                    uint8_t a = shadow_alpha(d);
                    if (a) blend_px(row_base + static_cast<size_t>(x) * 4, cmd.color.r, cmd.color.g, cmd.color.b, a);
                }
                if (mid_x1 > mid_x0) {
                    uint8_t a = shadow_alpha(std::max(dy, -shift));
                    if (a) blend_span_solid(row_base + static_cast<size_t>(mid_x0) * 4,
                                            mid_x1 - mid_x0, cmd.color.r, cmd.color.g, cmd.color.b, a);
                }
                for (int x = mid_x1; x < x1; ++x) {
                    float d = std::max(std::fabs((static_cast<float>(x) + 0.5f) - cx) - hx, dy);
                    uint8_t a = shadow_alpha(d);
                    if (a) blend_px(row_base + static_cast<size_t>(x) * 4, cmd.color.r, cmd.color.g, cmd.color.b, a);
                }
            }
        }
        return;
    }

    for (int y = y0; y < y1; ++y) {
        uint8_t* row = fb + (static_cast<size_t>(y) * w + x0) * 4;
        float py = (static_cast<float>(y) + 0.5f) - cy;
        for (int x = x0; x < x1; ++x, row += 4) {
            float px = (static_cast<float>(x) + 0.5f) - cx;
            float d = sd_rounded_box(px, py, hx, hy, rad);
            if (d < blur) {
                float t = std::clamp(1.0f - (d + shift) * inv_denom, 0.0f, 1.0f);
                float fa = base_a * t * t;
                float rc = rclip_cov(x, y, rclips);
                if (rc <= 0.0f) continue;
                fa *= rc;
                uint8_t a = clamp_u8(fa);
                if (a) blend_px(row, cmd.color.r, cmd.color.g, cmd.color.b, a);
            }
        }
    }
}

void draw_gradient(uint8_t* fb, int w, const IClip& clip, const std::vector<RClip>& rclips,
                   const DrawCmd& cmd, Rect r, float radius, float scale) {
    if (!cmd.gradient || cmd.gradient->stop_count <= 0 || r.empty() || cmd.opacity <= 0.0f) return;
    const GpuGradientParams& gp = *cmd.gradient;
    const int n = std::clamp(gp.stop_count, 1, kMaxGpuGradientStops);

    int x0 = std::max(clip.x0, static_cast<int>(std::floor(r.x)));
    int y0 = std::max(clip.y0, static_cast<int>(std::floor(r.y)));
    int x1 = std::min(clip.x1, static_cast<int>(std::ceil(r.x + r.w)));
    int y1 = std::min(clip.y1, static_cast<int>(std::ceil(r.y + r.h)));
    if (x0 >= x1 || y0 >= y1) return;

    const float rad = std::clamp(radius, 0.0f, std::min(r.w, r.h) * 0.5f);
    const float cx = r.x + r.w * 0.5f, cy = r.y + r.h * 0.5f;
    const float hx = r.w * 0.5f, hy = r.h * 0.5f;
    const bool has_round = (rad >= 0.5f);
    const bool has_rclip = !rclips.empty();
    const float inv_scale = 1.0f / std::max(1e-4f, scale);
    const float op = std::clamp(cmd.opacity, 0.0f, 1.0f);
    const uint8_t op_u8 = clamp_u8(op * 255.0f);
    if (op_u8 == 0) return;

    const float s0 = gp.stops[0].position;
    const float s1 = gp.stops[n - 1].position;
    const float period = s1 - s0;
    const bool do_repeat = gp.repeating && n >= 2 && period > 1e-4f;

    auto sample_stop = [&](float t) -> Color {
        if (do_repeat) {
            t = s0 + std::fmod(t - s0, period);
            if (t < s0) t += period;
        }
        if (t <= gp.stops[0].position) return gp.stops[0].color;
        if (t >= gp.stops[n - 1].position) return gp.stops[n - 1].color;
        for (int i = 0; i + 1 < n; ++i) {
            const float p0 = gp.stops[i].position;
            const float p1 = gp.stops[i + 1].position;
            if (t >= p0 && t <= p1) {
                const float span = p1 - p0;
                if (span < 1e-5f) return gp.stops[i + 1].color;
                const float f = (t - p0) / span;
                const Color& c0 = gp.stops[i].color;
                const Color& c1 = gp.stops[i + 1].color;
                return {
                    clamp_u8(static_cast<float>(c0.r) + (static_cast<float>(c1.r) - static_cast<float>(c0.r)) * f),
                    clamp_u8(static_cast<float>(c0.g) + (static_cast<float>(c1.g) - static_cast<float>(c0.g)) * f),
                    clamp_u8(static_cast<float>(c0.b) + (static_cast<float>(c1.b) - static_cast<float>(c0.b)) * f),
                    clamp_u8(static_cast<float>(c0.a) + (static_cast<float>(c1.a) - static_cast<float>(c0.a)) * f)
                };
            }
        }
        return gp.stops[n - 1].color;
    };

    const float ldx = gp.x1 - gp.x0;
    const float ldy = gp.y1 - gp.y0;
    const float lin_inv_len2 = 1.0f / std::max(ldx * ldx + ldy * ldy, 1e-6f);
    const float lin_dt_dx = ldx * lin_inv_len2 * inv_scale;
    const float inv_rx = 1.0f / std::max(gp.x1, 1e-4f);
    const float inv_ry = 1.0f / std::max(gp.y1, 1e-4f);
    constexpr float kInvTwoPi = 0.15915494309189535f;

    for (int y = y0; y < y1; ++y) {
        uint8_t* dst = fb + (static_cast<size_t>(y) * w + x0) * 4;
        const float py = (static_cast<float>(y) + 0.5f) - cy;
        const float ly = ((static_cast<float>(y) + 0.5f) - r.y) * inv_scale;
        const float lx0 = ((static_cast<float>(x0) + 0.5f) - r.x) * inv_scale;
        float lin_t = ((lx0 - gp.x0) * ldx + (ly - gp.y0) * ldy) * lin_inv_len2;

        for (int x = x0; x < x1; ++x, dst += 4, lin_t += lin_dt_dx) {
            float cov = 1.0f;
            if (has_round) {
                float d = sd_rounded_box((static_cast<float>(x) + 0.5f) - cx, py, hx, hy, rad);
                if (d >= 0.5f) continue;
                if (d > -0.5f) cov = 0.5f - d;
            }
            if (has_rclip) {
                cov *= rclip_cov(x, y, rclips);
                if (cov <= 0.0f) continue;
            }
            float t = 0.0f;
            if (gp.kind == GpuGradientKind::Linear) {
                t = lin_t;
            } else if (gp.kind == GpuGradientKind::Radial) {
                const float lx = ((static_cast<float>(x) + 0.5f) - r.x) * inv_scale;
                const float dx = (lx - gp.x0) * inv_rx;
                const float dy = (ly - gp.y0) * inv_ry;
                t = std::sqrt(dx * dx + dy * dy);
            } else {
                const float lx = ((static_cast<float>(x) + 0.5f) - r.x) * inv_scale;
                float ang = std::atan2(lx - gp.x0, -(ly - gp.y0)) - gp.x1;
                t = ang * kInvTwoPi;
                t -= std::floor(t);
            }
            Color c = sample_stop(t);
            if (c.a == 0) continue;
            uint8_t sa = (op_u8 == 255) ? c.a : div255(static_cast<uint32_t>(c.a) * op_u8 + 127u);
            if (cov < 0.999f) sa = div255(static_cast<uint32_t>(sa) * clamp_u8(cov * 255.0f) + 127u);
            if (sa) blend_px(dst, c.r, c.g, c.b, sa);
        }
    }
}

void draw_border_rect(uint8_t* fb, int w, const IClip& clip, const std::vector<RClip>& rclips,
                      const DrawCmd& cmd, Rect r, float radius,
                      float bt, float br, float bb, float bl) {
    if (cmd.border_style == BorderStyle::None) return;
    const bool vis_t = (bt > 0.0f && !cmd.ct.transparent());
    const bool vis_r = (br > 0.0f && !cmd.cr.transparent());
    const bool vis_b = (bb > 0.0f && !cmd.cb.transparent());
    const bool vis_l = (bl > 0.0f && !cmd.cl.transparent());
    if (!vis_t && !vis_r && !vis_b && !vis_l) return;

    float rad = std::clamp(radius, 0.0f, std::min(r.w, r.h) * 0.5f);
    const bool same_col = (cmd.ct.r == cmd.cr.r && cmd.ct.g == cmd.cr.g && cmd.ct.b == cmd.cr.b && cmd.ct.a == cmd.cr.a &&
                           cmd.ct.r == cmd.cb.r && cmd.ct.g == cmd.cb.g && cmd.ct.b == cmd.cb.b && cmd.ct.a == cmd.cb.a &&
                           cmd.ct.r == cmd.cl.r && cmd.ct.g == cmd.cl.g && cmd.ct.b == cmd.cl.b && cmd.ct.a == cmd.cl.a);
    const bool uniform_4 = vis_t && vis_r && vis_b && vis_l && same_col &&
                           std::fabs(bt - br) < 0.25f &&
                           std::fabs(bt - bb) < 0.25f &&
                           std::fabs(bt - bl) < 0.25f;
    if (rad < 0.5f || !uniform_4) {
        std::vector<RClip> edge_rclips;
        const std::vector<RClip>* active_rclips = &rclips;
        if (rad >= 0.5f) {
            edge_rclips = rclips;
            edge_rclips.push_back(RClip{ClipShape::Rect, r.x + r.w * 0.5f, r.y + r.h * 0.5f,
                                        r.w * 0.5f, r.h * 0.5f, rad, nullptr});
            active_rclips = &edge_rclips;
        }
        auto draw_edge = [&](Rect er, Color ec, bool horiz, float bw) {
            if (bw <= 0.0f || ec.transparent()) return;
            if (cmd.border_style == BorderStyle::Solid) {
                draw_fill_rect(fb, w, clip, *active_rclips, er, ec, 0, cmd.opacity);
                return;
            }
            const bool dotted = (cmd.border_style == BorderStyle::Dotted);
            const float seg = dotted ? std::max(1.5f, bw) : std::max(4.0f, bw * 3.0f);
            const float step = dotted ? std::max(3.0f, bw * 2.5f) : std::max(7.0f, bw * 5.0f);
            const float len = horiz ? er.w : er.h;
            if (!std::isfinite(len) || len <= 0.0f) return;
            // Clip patterned border iteration to the visible clip rect (prevents huge/infinite float loops)
            const float vis_lo = horiz ? (static_cast<float>(clip.x0) - er.x) : (static_cast<float>(clip.y0) - er.y);
            const float vis_hi = horiz ? (static_cast<float>(clip.x1) - er.x) : (static_cast<float>(clip.y1) - er.y);
            const float end_p = std::min(len, vis_hi);
            if (end_p <= 0.0f || vis_lo >= len) return;
            float start_p = 0.0f;
            if (vis_lo > 0.0f) start_p = std::floor(vis_lo / step) * step;
            for (float p = start_p; p < end_p; p += step) {
                if (p + step <= p) break;
                float d = std::min(seg, len - p);
                Rect sr = horiz ? Rect{er.x + p, er.y, d, er.h} : Rect{er.x, er.y + p, er.w, d};
                draw_fill_rect(fb, w, clip, *active_rclips, sr, ec, dotted ? bw * 0.5f : 0.0f, cmd.opacity);
            }
        };
        draw_edge({r.x, r.y, r.w, bt}, cmd.ct, true, bt);
        draw_edge({r.x, r.y + r.h - bb, r.w, bb}, cmd.cb, true, bb);
        draw_edge({r.x, r.y, bl, r.h}, cmd.cl, false, bl);
        draw_edge({r.x + r.w - br, r.y, br, r.h}, cmd.cr, false, br);
        return;
    }

    float bw = bt;
    Color c = cmd.ct;
    uint8_t a = clamp_u8(static_cast<float>(c.a) * cmd.opacity);
    if (a == 0 || bw <= 0.0f) return;

    int x0 = std::max(clip.x0, static_cast<int>(std::floor(r.x)));
    int y0 = std::max(clip.y0, static_cast<int>(std::floor(r.y)));
    int x1 = std::min(clip.x1, static_cast<int>(std::ceil(r.x + r.w)));
    int y1 = std::min(clip.y1, static_cast<int>(std::ceil(r.y + r.h)));
    if (x0 >= x1 || y0 >= y1) return;

    float cx = r.x + r.w * 0.5f, cy = r.y + r.h * 0.5f;
    float hx = r.w * 0.5f, hy = r.h * 0.5f;
    float ihx = std::max(0.0f, hx - bw), ihy = std::max(0.0f, hy - bw);
    float irad = std::max(0.0f, rad - bw);
    const bool has_rclip = !rclips.empty();
    const bool patterned = (cmd.border_style == BorderStyle::Dashed || cmd.border_style == BorderStyle::Dotted);
    const float period = (cmd.border_style == BorderStyle::Dotted) ? std::max(3.0f, bw * 2.5f) : std::max(7.0f, bw * 5.0f);
    const float duty = (cmd.border_style == BorderStyle::Dotted) ? 0.45f : 0.60f;

    if (!has_rclip && !patterned) {
        const float margin_y = std::max(rad, bw) + 0.5f;
        const int top_end   = std::clamp(static_cast<int>(std::ceil(r.y + margin_y)), y0, y1);
        const int bot_start = std::clamp(static_cast<int>(std::floor(r.y + r.h - margin_y)), top_end, y1);
        const int left_end    = std::clamp(static_cast<int>(std::ceil(r.x + bw + 0.5f)), x0, x1);
        const int right_start = std::clamp(static_cast<int>(std::floor(r.x + r.w - bw - 0.5f)), left_end, x1);
        const int cx0         = std::clamp(static_cast<int>(std::ceil(r.x + rad + 0.5f)), x0, x1);
        const int cx1         = std::clamp(static_cast<int>(std::floor(r.x + r.w - rad - 0.5f)), cx0, x1);

        auto render_corner_border_row = [&](int y) {
            uint8_t* row_base = fb + static_cast<size_t>(y) * w * 4;
            const float py = (static_cast<float>(y) + 0.5f) - cy;
            auto do_px = [&](int x) {
                float px = (static_cast<float>(x) + 0.5f) - cx;
                float d_out = sd_rounded_box(px, py, hx, hy, rad);
                float d_in = sd_rounded_box(px, py, ihx, ihy, irad);
                float cov_out = std::clamp(0.5f - d_out, 0.0f, 1.0f);
                float cov_in = std::clamp(0.5f - d_in, 0.0f, 1.0f);
                float cov = cov_out - cov_in;
                if (cov > 0.0f) {
                    blend_px(row_base + static_cast<size_t>(x) * 4, c.r, c.g, c.b, clamp_u8(static_cast<float>(a) * cov));
                }
            };
            for (int x = x0; x < cx0; ++x) do_px(x);
            if (cx1 > cx0) {
                float ay = std::fabs(py);
                float cov_out = std::clamp(0.5f - (ay - hy), 0.0f, 1.0f);
                float cov_in  = std::clamp(0.5f - (ay - ihy), 0.0f, 1.0f);
                float cov = cov_out - cov_in;
                if (cov > 0.0f) {
                    uint8_t sa = clamp_u8(static_cast<float>(a) * cov);
                    if (sa) blend_span_solid(row_base + static_cast<size_t>(cx0) * 4, cx1 - cx0, c.r, c.g, c.b, sa);
                }
            }
            for (int x = cx1; x < x1; ++x) do_px(x);
        };

        for (int y = y0; y < top_end; ++y) render_corner_border_row(y);
        for (int y = top_end; y < bot_start; ++y) {
            uint8_t* row_base = fb + static_cast<size_t>(y) * w * 4;
            for (int x = x0; x < left_end; ++x) {
                float ax = std::fabs((static_cast<float>(x) + 0.5f) - cx);
                float cov = std::clamp(0.5f - (ax - hx), 0.0f, 1.0f) - std::clamp(0.5f - (ax - ihx), 0.0f, 1.0f);
                if (cov > 0.0f) blend_px(row_base + static_cast<size_t>(x) * 4, c.r, c.g, c.b, clamp_u8(static_cast<float>(a) * cov));
            }
            for (int x = right_start; x < x1; ++x) {
                float ax = std::fabs((static_cast<float>(x) + 0.5f) - cx);
                float cov = std::clamp(0.5f - (ax - hx), 0.0f, 1.0f) - std::clamp(0.5f - (ax - ihx), 0.0f, 1.0f);
                if (cov > 0.0f) blend_px(row_base + static_cast<size_t>(x) * 4, c.r, c.g, c.b, clamp_u8(static_cast<float>(a) * cov));
            }
        }
        for (int y = bot_start; y < y1; ++y) render_corner_border_row(y);
        return;
    }

    for (int y = y0; y < y1; ++y) {
        uint8_t* row = fb + (static_cast<size_t>(y) * w + x0) * 4;
        float py = (static_cast<float>(y) + 0.5f) - cy;
        for (int x = x0; x < x1; ++x, row += 4) {
            float px = (static_cast<float>(x) + 0.5f) - cx;
            float d_out = sd_rounded_box(px, py, hx, hy, rad);
            float d_in = sd_rounded_box(px, py, ihx, ihy, irad);
            float cov_out = std::clamp(0.5f - d_out, 0.0f, 1.0f);
            float cov_in = std::clamp(0.5f - d_in, 0.0f, 1.0f);
            float cov = std::max(0.0f, cov_out - cov_in);
            if (cov <= 0.0f) continue;
            if (patterned) {
                float phase = std::fmod(std::fabs(px) + std::fabs(py), period) / period;
                if (phase > duty) continue;
            }
            if (has_rclip) {
                cov *= rclip_cov(x, y, rclips);
                if (cov <= 0.0f) continue;
            }
            blend_px(row, c.r, c.g, c.b, clamp_u8(static_cast<float>(a) * cov));
        }
    }
}

void draw_text(uint8_t* fb, int w, const IClip& clip, const std::vector<RClip>& rclips,
               const DrawCmd& cmd, FontEngine& fonts, Rect r, float font_size, float letter_spacing) {
    uint8_t text_a = clamp_u8(static_cast<float>(cmd.color.a) * cmd.opacity);
    if (text_a == 0 || cmd.text.empty()) return;

    FontMetrics fm = fonts.metrics(cmd.font_family, font_size, cmd.font_weight, cmd.font_italic,
                                   cmd.font_families.get());
    float pen_x = r.x;
    float baseline = r.y + (r.h - (fm.ascent + fm.descent)) * 0.5f + fm.ascent;
    const int baseline_i = static_cast<int>(std::round(baseline));
    const bool has_rclip = !rclips.empty();
    int glyphs_drawn = 0;

    utf8::decode(cmd.text.data(), cmd.text.size(), [&](uint32_t cp) {
        if (cp == utf8::kInvalid) cp = utf8::kReplacement;
        const GlyphBitmap& g = fonts.glyph(cp, cmd.font_family, font_size, cmd.font_weight, cmd.font_italic,
                                           cmd.font_families.get());
        const int gx = static_cast<int>(std::round(pen_x)) + g.bearing_x;
        const int gy = baseline_i - g.bearing_y;

        if (g.width > 0 && g.height > 0 && !g.alpha.empty()) {
            const int row0 = std::max(0, clip.y0 - gy);
            const int row1 = std::min(g.height, clip.y1 - gy);
            const int col0 = std::max(0, clip.x0 - gx);
            const int col1 = std::min(g.width, clip.x1 - gx);
            for (int row = row0; row < row1; ++row) {
                const uint8_t* src = g.alpha.data() + static_cast<size_t>(row) * g.width + col0;
                uint8_t* dst = fb + (static_cast<size_t>(gy + row) * w + (gx + col0)) * 4;
                if (!has_rclip && text_a == 255) {
                    for (int col = col0; col < col1; ++col, ++src, dst += 4) {
                        uint8_t cov = *src;
                        if (cov) blend_px(dst, cmd.color.r, cmd.color.g, cmd.color.b, cov);
                    }
                } else {
                    for (int col = col0; col < col1; ++col, ++src, dst += 4) {
                        uint8_t cov = *src;
                        if (!cov) continue;
                        uint8_t sa = (text_a == 255) ? cov : div255(static_cast<uint32_t>(cov) * text_a + 127u);
                        if (has_rclip) {
                            float rc = rclip_cov(gx + col, gy + row, rclips);
                            if (rc <= 0.0f) continue;
                            if (rc < 0.999f) sa = clamp_u8(static_cast<float>(sa) * rc);
                        }
                        if (sa) blend_px(dst, cmd.color.r, cmd.color.g, cmd.color.b, sa);
                    }
                }
            }
        }
        pen_x += g.advance + letter_spacing;
        ++glyphs_drawn;
    });

    float span_w = std::max(0.0f, pen_x - r.x - (glyphs_drawn > 0 ? letter_spacing : 0.0f));
    if (cmd.underline)
        draw_fill_rect(fb, w, clip, rclips, {r.x, baseline + 2.0f, span_w, 1.0f}, cmd.color, 0, cmd.opacity);
    if (cmd.line_through)
        draw_fill_rect(fb, w, clip, rclips, {r.x, baseline - fm.ascent * 0.35f, span_w, 1.0f}, cmd.color, 0, cmd.opacity);
}

inline void blend_img_px(uint8_t* dst, uint8_t sr, uint8_t sg, uint8_t sb, uint8_t sa,
                         bool has_filter, const DrawCmd& cmd) {
    if (sa == 0) return;
    if (!has_filter) {
        blend_px(dst, sr, sg, sb, sa);
        return;
    }
    float rr = static_cast<float>(sr);
    float gg = static_cast<float>(sg);
    float bb = static_cast<float>(sb);
    if (cmd.filter_invert > 0.001f) {
        const float inv = cmd.filter_invert;
        rr += (255.0f - 2.0f * rr) * inv;
        gg += (255.0f - 2.0f * gg) * inv;
        bb += (255.0f - 2.0f * bb) * inv;
    }
    if (cmd.filter_grayscale > 0.001f) {
        float lum = 0.2126f * rr + 0.7152f * gg + 0.0722f * bb;
        float g = cmd.filter_grayscale;
        rr += (lum - rr) * g;
        gg += (lum - gg) * g;
        bb += (lum - bb) * g;
    }
    if (std::fabs(cmd.filter_brightness - 1.0f) > 0.01f) {
        rr *= cmd.filter_brightness;
        gg *= cmd.filter_brightness;
        bb *= cmd.filter_brightness;
    }
    blend_px(dst, clamp_u8(rr), clamp_u8(gg), clamp_u8(bb), sa);
}

void draw_image(uint8_t* fb, int w, const IClip& clip, const std::vector<RClip>& rclips,
                const DrawCmd& cmd, Rect dst_r, float radius) {
    if (!cmd.image || !cmd.image->valid() || dst_r.empty()) return;
    const Image& img = *cmd.image;

    float u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;
    float src_ar = static_cast<float>(img.width) / static_cast<float>(std::max(1, img.height));
    float dst_ar = dst_r.w / std::max(0.001f, dst_r.h);
    if (cmd.object_fit == ObjectFit::Cover) {
        if (src_ar > dst_ar) {
            float keep = dst_ar / src_ar;
            u0 = (1.0f - keep) * 0.5f;
            u1 = 1.0f - u0;
        } else {
            float keep = src_ar / dst_ar;
            v0 = (1.0f - keep) * 0.5f;
            v1 = 1.0f - v0;
        }
    } else if (cmd.object_fit == ObjectFit::Contain) {
        if (src_ar > dst_ar) {
            float nh = dst_r.w / src_ar;
            dst_r.y += (dst_r.h - nh) * 0.5f;
            dst_r.h = nh;
        } else {
            float nw = dst_r.h * src_ar;
            dst_r.x += (dst_r.w - nw) * 0.5f;
            dst_r.w = nw;
        }
    }

    int x0 = std::max(clip.x0, static_cast<int>(std::floor(dst_r.x)));
    int y0 = std::max(clip.y0, static_cast<int>(std::floor(dst_r.y)));
    int x1 = std::min(clip.x1, static_cast<int>(std::ceil(dst_r.x + dst_r.w)));
    int y1 = std::min(clip.y1, static_cast<int>(std::ceil(dst_r.y + dst_r.h)));
    if (x0 >= x1 || y0 >= y1) return;

    float rad = std::clamp(radius, 0.0f, std::min(dst_r.w, dst_r.h) * 0.5f);
    float cx = dst_r.x + dst_r.w * 0.5f, cy = dst_r.y + dst_r.h * 0.5f;
    float hx = dst_r.w * 0.5f, hy = dst_r.h * 0.5f;
    const uint8_t op_u8 = clamp_u8(cmd.opacity * 255.0f);
    if (op_u8 == 0) return;
    const bool has_rclip = !rclips.empty();
    const bool has_round = (rad >= 0.5f);
    const bool has_filter = cmd.filter_invert > 0.001f || cmd.filter_grayscale > 0.001f ||
                            std::fabs(cmd.filter_brightness - 1.0f) > 0.01f;

    const float src_span_x = (u1 - u0) * static_cast<float>(img.width);
    const float src_span_y = (v1 - v0) * static_cast<float>(img.height);
    const float src_off_x = u0 * static_cast<float>(img.width) - dst_r.x;
    const float src_off_y = v0 * static_cast<float>(img.height) - dst_r.y;
    const bool exact_1to1 = (std::fabs(src_span_x - dst_r.w) < 0.01f &&
                             std::fabs(src_span_y - dst_r.h) < 0.01f &&
                             std::fabs(src_off_x - std::round(src_off_x)) < 0.01f &&
                             std::fabs(src_off_y - std::round(src_off_y)) < 0.01f);

    const std::vector<uint8_t>& img_px = img.active_rgba();
    if (img_px.size() < static_cast<size_t>(img.width) * static_cast<size_t>(img.height) * 4u) return;

    if (exact_1to1) {
        const int ox = static_cast<int>(std::round(src_off_x));
        const int oy = static_cast<int>(std::round(src_off_y));
        if (!has_round && !has_rclip && !has_filter && op_u8 == 255) {
            for (int y = y0; y < y1; ++y) {
                const int sy = std::clamp(y + oy, 0, img.height - 1);
                uint8_t* dst = fb + (static_cast<size_t>(y) * w + x0) * 4;
                const uint8_t* img_row = img_px.data() + static_cast<size_t>(sy) * img.width * 4;
                for (int x = x0; x < x1; ++x, dst += 4) {
                    const int sx = std::clamp(x + ox, 0, img.width - 1);
                    const uint8_t* s = img_row + static_cast<size_t>(sx) * 4;
                    if (s[3]) blend_px(dst, s[0], s[1], s[2], s[3]);
                }
            }
            return;
        }
        for (int y = y0; y < y1; ++y) {
            const int sy = std::clamp(y + oy, 0, img.height - 1);
            const float py = (static_cast<float>(y) + 0.5f) - cy;
            uint8_t* dst = fb + (static_cast<size_t>(y) * w + x0) * 4;
            const uint8_t* img_row = img_px.data() + static_cast<size_t>(sy) * img.width * 4;
            for (int x = x0; x < x1; ++x, dst += 4) {
                float cov = 1.0f;
                if (has_round) {
                    float d = sd_rounded_box((static_cast<float>(x) + 0.5f) - cx, py, hx, hy, rad);
                    if (d >= 0.5f) continue;
                    if (d > -0.5f) cov = 0.5f - d;
                }
                if (has_rclip) {
                    cov *= rclip_cov(x, y, rclips);
                    if (cov <= 0.0f) continue;
                }
                const int sx = std::clamp(x + ox, 0, img.width - 1);
                const uint8_t* s = img_row + static_cast<size_t>(sx) * 4;
                if (s[3] == 0) continue;
                uint8_t sa = (op_u8 == 255) ? s[3] : div255(static_cast<uint32_t>(s[3]) * op_u8 + 127u);
                if (cov < 0.999f) sa = div255(static_cast<uint32_t>(sa) * clamp_u8(cov * 255.0f) + 127u);
                blend_img_px(dst, s[0], s[1], s[2], sa, has_filter, cmd);
            }
        }
        return;
    }

    // Fast 2x2 bilinear interpolation (division-free >> 16 & div255, big-endian safe byte-order RGBA8)
    const float du_dx = src_span_x / dst_r.w;
    const float dv_dy = src_span_y / dst_r.h;
    const float fx_start = u0 * static_cast<float>(img.width) +
                           ((static_cast<float>(x0) + 0.5f - dst_r.x) / dst_r.w) * src_span_x - 0.5f;
    const float fy_start = v0 * static_cast<float>(img.height) +
                           ((static_cast<float>(y0) + 0.5f - dst_r.y) / dst_r.h) * src_span_y - 0.5f;
    const int64_t step_x_fp = static_cast<int64_t>(std::llround(static_cast<double>(du_dx) * 65536.0));
    const int64_t base_fx_fp = static_cast<int64_t>(std::llround(static_cast<double>(fx_start) * 65536.0));
    const int64_t max_fx_fp = static_cast<int64_t>(img.width - 1) << 16;
    const float max_fy = static_cast<float>(img.height - 1);

    for (int y = y0; y < y1; ++y) {
        const float fy = std::clamp(fy_start + static_cast<float>(y - y0) * dv_dy, 0.0f, max_fy);
        const int sy0 = static_cast<int>(fy);
        const int sy1 = std::min(sy0 + 1, img.height - 1);
        const uint32_t wy1 = static_cast<uint32_t>(std::round((fy - static_cast<float>(sy0)) * 256.0f));
        const uint32_t wy0 = 256u - wy1;
        const uint8_t* row0 = img_px.data() + static_cast<size_t>(sy0) * img.width * 4;
        const uint8_t* row1 = img_px.data() + static_cast<size_t>(sy1) * img.width * 4;
        const float py = (static_cast<float>(y) + 0.5f) - cy;
        uint8_t* dst = fb + (static_cast<size_t>(y) * w + x0) * 4;
        int64_t fx_fp = base_fx_fp;

        for (int x = x0; x < x1; ++x, dst += 4, fx_fp += step_x_fp) {
            float cov = 1.0f;
            if (has_round) {
                float d = sd_rounded_box((static_cast<float>(x) + 0.5f) - cx, py, hx, hy, rad);
                if (d >= 0.5f) continue;
                if (d > -0.5f) cov = 0.5f - d;
            }
            if (has_rclip) {
                cov *= rclip_cov(x, y, rclips);
                if (cov <= 0.0f) continue;
            }
            const int64_t cfx = std::clamp<int64_t>(fx_fp, 0, max_fx_fp);
            const int sx0 = static_cast<int>(cfx >> 16);
            const int sx1 = std::min(sx0 + 1, img.width - 1);
            const uint32_t wx1 = static_cast<uint32_t>(((cfx & 0xFFFF) + 128) >> 8);
            const uint32_t wx0 = 256u - wx1;
            const uint32_t w00 = wx0 * wy0;
            const uint32_t w10 = wx1 * wy0;
            const uint32_t w01 = wx0 * wy1;
            const uint32_t w11 = wx1 * wy1;
            const uint8_t* p00 = row0 + static_cast<size_t>(sx0) * 4;
            const uint8_t* p10 = row0 + static_cast<size_t>(sx1) * 4;
            const uint8_t* p01 = row1 + static_cast<size_t>(sx0) * 4;
            const uint8_t* p11 = row1 + static_cast<size_t>(sx1) * 4;

            const uint8_t raw_a = static_cast<uint8_t>((p00[3] * w00 + p10[3] * w10 + p01[3] * w01 + p11[3] * w11 + 32768u) >> 16);
            if (raw_a == 0) continue;
            const uint8_t sr = static_cast<uint8_t>((p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11 + 32768u) >> 16);
            const uint8_t sg = static_cast<uint8_t>((p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11 + 32768u) >> 16);
            const uint8_t sb = static_cast<uint8_t>((p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11 + 32768u) >> 16);

            uint8_t sa = (op_u8 == 255) ? raw_a : div255(static_cast<uint32_t>(raw_a) * op_u8 + 127u);
            if (cov < 0.999f) sa = div255(static_cast<uint32_t>(sa) * clamp_u8(cov * 255.0f) + 127u);
            blend_img_px(dst, sr, sg, sb, sa, has_filter, cmd);
        }
    }
}

void render_cmds_span(const DrawCmd* cmds, size_t count, FontEngine& fonts,
                      uint8_t* fb, int w, int h, float shift_y, const IClip& initial_clip,
                      float scale = 1.0f, float shift_x = 0.0f, int transform_depth = 0) {
    if (!cmds || count == 0 || w <= 0 || h <= 0) return;

    std::vector<IClip> clips;
    std::vector<RClip> rclips;
    std::vector<bool>  clip_has_rc;
    clips.reserve(16);
    clips.push_back(initial_clip.intersect({0, 0, w, h}));
    clip_has_rc.push_back(false);
    int culled_clip_depth = 0;

    for (size_t idx = 0; idx < count; ++idx) {
        const auto& orig = cmds[idx];
        if (culled_clip_depth > 0) {
            if (orig.op == DrawOp::PushClip) ++culled_clip_depth;
            else if (orig.op == DrawOp::PopClip) --culled_clip_depth;
            continue;
        }
        const IClip& c = clips.back();

        if (orig.op == DrawOp::PushTransform) {
            size_t end_idx = idx + 1;
            int nested = 1;
            while (end_idx < count && nested > 0) {
                if (cmds[end_idx].op == DrawOp::PushTransform) ++nested;
                else if (cmds[end_idx].op == DrawOp::PopTransform) --nested;
                if (nested > 0) ++end_idx;
            }
            if (c.empty() || transform_depth >= 8) {
                idx = end_idx;
                continue;
            }
            const float* m = orig.transform;
            bool finite = true;
            for (int k = 0; k < 6; ++k) if (!std::isfinite(m[k])) finite = false;
            const float det = m[0] * m[3] - m[1] * m[2];
            if (!finite || std::fabs(det) < 1e-6f) {
                idx = end_idx;
                continue;
            }

            // Compute exact pre-transform document-space bounding box of subtree
            float min_x = 0.0f, min_y = 0.0f, max_x = 0.0f, max_y = 0.0f;
            bool has_bounds = false;
            auto expand_pt = [&](float px, float py) {
                if (!has_bounds) { min_x = max_x = px; min_y = max_y = py; has_bounds = true; }
                else {
                    min_x = std::min(min_x, px); min_y = std::min(min_y, py);
                    max_x = std::max(max_x, px); max_y = std::max(max_y, py);
                }
            };
            auto expand_rect = [&](const Rect& r, const std::array<float, 6>& cm) {
                if (r.w <= 0.0f && r.h <= 0.0f) return;
                const float xs[2] = {r.x, r.x + r.w};
                const float ys[2] = {r.y, r.y + r.h};
                for (int ix = 0; ix < 2; ++ix)
                    for (int iy = 0; iy < 2; ++iy)
                        expand_pt(cm[0] * xs[ix] + cm[2] * ys[iy] + cm[4],
                                  cm[1] * xs[ix] + cm[3] * ys[iy] + cm[5]);
            };

            std::vector<std::array<float, 6>> local_stack;
            local_stack.push_back({1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f});
            if (!orig.rect.empty()) expand_rect(orig.rect, local_stack.back());
            for (size_t k = idx + 1; k < end_idx; ++k) {
                const auto& sc = cmds[k];
                if (sc.op == DrawOp::PushTransform) {
                    std::array<float, 6> nxt;
                    ComputedStyle::mul_affine(local_stack.back().data(), sc.transform, nxt.data());
                    local_stack.push_back(nxt);
                } else if (sc.op == DrawOp::PopTransform) {
                    if (local_stack.size() > 1) local_stack.pop_back();
                } else if (sc.op == DrawOp::ShadowRect) {
                    float pad = std::ceil(std::max(1.0f, sc.blur) * 1.5f);
                    expand_rect({sc.rect.x - pad, sc.rect.y - pad, sc.rect.w + pad * 2.0f, sc.rect.h + pad * 2.0f}, local_stack.back());
                } else if (sc.op == DrawOp::Text) {
                    float py = std::max(8.0f, sc.font_size * 0.75f);
                    float px = std::max(4.0f, sc.font_size * 0.5f);
                    expand_rect({sc.rect.x - px, sc.rect.y - py, sc.rect.w + px * 2.0f, sc.rect.h + py * 2.0f}, local_stack.back());
                } else if (sc.op == DrawOp::FillRect || sc.op == DrawOp::BorderRect ||
                           sc.op == DrawOp::Gradient || sc.op == DrawOp::Image ||
                           sc.op == DrawOp::BackdropBlur) {
                    expand_rect(sc.rect, local_stack.back());
                }
            }
            if (!has_bounds) {
                idx = end_idx;
                continue;
            }

            min_x -= 2.0f; min_y -= 2.0f;
            max_x += 2.0f; max_y += 2.0f;

            // Compute post-transform destination AABB in framebuffer coordinates and early-cull
            float dmin_x = 0.0f, dmin_y = 0.0f, dmax_x = 0.0f, dmax_y = 0.0f;
            {
                const float xs[2] = {min_x, max_x};
                const float ys[2] = {min_y, max_y};
                bool first = true;
                for (int ix = 0; ix < 2; ++ix) {
                    for (int iy = 0; iy < 2; ++iy) {
                        float tx = (m[0] * xs[ix] + m[2] * ys[iy] + m[4]) * scale + shift_x;
                        float ty = (m[1] * xs[ix] + m[3] * ys[iy] + m[5]) * scale + shift_y;
                        if (first) { dmin_x = dmax_x = tx; dmin_y = dmax_y = ty; first = false; }
                        else {
                            dmin_x = std::min(dmin_x, tx); dmin_y = std::min(dmin_y, ty);
                            dmax_x = std::max(dmax_x, tx); dmax_y = std::max(dmax_y, ty);
                        }
                    }
                }
            }
            const int dst_x0 = std::max(c.x0, static_cast<int>(std::floor(dmin_x)));
            const int dst_y0 = std::max(c.y0, static_cast<int>(std::floor(dmin_y)));
            const int dst_x1 = std::min(c.x1, static_cast<int>(std::ceil(dmax_x)));
            const int dst_y1 = std::min(c.y1, static_cast<int>(std::ceil(dmax_y)));
            if (dst_x0 >= dst_x1 || dst_y0 >= dst_y1) {
                idx = end_idx;
                continue;
            }

            // Rasterize pre-transform subtree into clamped premultiplied RGBA8 offscreen surface
            float raw_w = (max_x - min_x) * scale;
            float raw_h = (max_y - min_y) * scale;
            float s_eff = scale;
            constexpr float kMaxOffDim = 2048.0f;
            if (raw_w > kMaxOffDim || raw_h > kMaxOffDim) {
                float shrink = std::min(kMaxOffDim / std::max(1.0f, raw_w),
                                        kMaxOffDim / std::max(1.0f, raw_h));
                s_eff = std::max(0.05f, scale * shrink);
            }
            const int off_x0 = static_cast<int>(std::floor(min_x * s_eff));
            const int off_y0 = static_cast<int>(std::floor(min_y * s_eff));
            const int off_x1 = static_cast<int>(std::ceil(max_x * s_eff));
            const int off_y1 = static_cast<int>(std::ceil(max_y * s_eff));
            const int off_w = std::clamp(off_x1 - off_x0, 1, 2048);
            const int off_h = std::clamp(off_y1 - off_y0, 1, 2048);

            std::vector<uint8_t> off_buf(static_cast<size_t>(off_w) * static_cast<size_t>(off_h) * 4, 0);
            render_cmds_span(cmds + (idx + 1), end_idx - (idx + 1), fonts, off_buf.data(), off_w, off_h,
                             -static_cast<float>(off_y0), {0, 0, off_w, off_h},
                             s_eff, -static_cast<float>(off_x0), transform_depth + 1);

            // Inverse-affine 16.16 fixed-point bilinear composite into destination surface
            const double inv_det = 1.0 / static_cast<double>(det);
            const double ia  =  static_cast<double>(m[3]) * inv_det;
            const double ib  = -static_cast<double>(m[1]) * inv_det;
            const double ic  = -static_cast<double>(m[2]) * inv_det;
            const double id  =  static_cast<double>(m[0]) * inv_det;
            const double itx = -(ia * m[4] + ic * m[5]);
            const double ity = -(ib * m[4] + id * m[5]);
            const double ratio = static_cast<double>(s_eff) / static_cast<double>(scale);
            const int64_t du_dx_fp = static_cast<int64_t>(std::llround(ia * ratio * 65536.0));
            const int64_t dv_dx_fp = static_cast<int64_t>(std::llround(ib * ratio * 65536.0));
            const bool has_rclip = !rclips.empty();
            static constexpr uint8_t kZeroPx[4] = {0, 0, 0, 0};

            for (int y = dst_y0; y < dst_y1; ++y) {
                const double x_doc_p = (static_cast<double>(dst_x0) + 0.5 - static_cast<double>(shift_x)) / static_cast<double>(scale);
                const double y_doc_p = (static_cast<double>(y) + 0.5 - static_cast<double>(shift_y)) / static_cast<double>(scale);
                const double u_start = (ia * x_doc_p + ic * y_doc_p + itx) * static_cast<double>(s_eff) - static_cast<double>(off_x0) - 0.5;
                const double v_start = (ib * x_doc_p + id * y_doc_p + ity) * static_cast<double>(s_eff) - static_cast<double>(off_y0) - 0.5;
                int64_t u_fp = static_cast<int64_t>(std::llround(u_start * 65536.0));
                int64_t v_fp = static_cast<int64_t>(std::llround(v_start * 65536.0));
                uint8_t* dst = fb + (static_cast<size_t>(y) * w + dst_x0) * 4;

                for (int x = dst_x0; x < dst_x1; ++x, dst += 4, u_fp += du_dx_fp, v_fp += dv_dx_fp) {
                    const int u0 = static_cast<int>(u_fp >> 16);
                    const int v0 = static_cast<int>(v_fp >> 16);
                    if (u0 < -1 || u0 >= off_w || v0 < -1 || v0 >= off_h) continue;
                    const int u1 = u0 + 1;
                    const int v1 = v0 + 1;
                    const uint32_t wx1 = static_cast<uint32_t>(((u_fp & 0xFFFF) + 128) >> 8);
                    const uint32_t wx0 = 256u - wx1;
                    const uint32_t wy1 = static_cast<uint32_t>(((v_fp & 0xFFFF) + 128) >> 8);
                    const uint32_t wy0 = 256u - wy1;
                    const uint32_t w00 = wx0 * wy0;
                    const uint32_t w10 = wx1 * wy0;
                    const uint32_t w01 = wx0 * wy1;
                    const uint32_t w11 = wx1 * wy1;
                    auto sample = [&](int sx, int sy) -> const uint8_t* {
                        if (sx < 0 || sx >= off_w || sy < 0 || sy >= off_h) return kZeroPx;
                        return off_buf.data() + (static_cast<size_t>(sy) * off_w + static_cast<size_t>(sx)) * 4;
                    };
                    const uint8_t* p00 = sample(u0, v0);
                    const uint8_t* p10 = sample(u1, v0);
                    const uint8_t* p01 = sample(u0, v1);
                    const uint8_t* p11 = sample(u1, v1);
                    uint8_t pa = static_cast<uint8_t>((p00[3] * w00 + p10[3] * w10 + p01[3] * w01 + p11[3] * w11 + 32768u) >> 16);
                    if (pa == 0) continue;
                    uint8_t pr = static_cast<uint8_t>((p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11 + 32768u) >> 16);
                    uint8_t pg = static_cast<uint8_t>((p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11 + 32768u) >> 16);
                    uint8_t pb = static_cast<uint8_t>((p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11 + 32768u) >> 16);
                    if (has_rclip) {
                        float cov = rclip_cov(x, y, rclips);
                        if (cov <= 0.0f) continue;
                        if (cov < 0.999f) {
                            uint32_t c8 = clamp_u8(cov * 255.0f);
                            pr = div255(static_cast<uint32_t>(pr) * c8 + 127u);
                            pg = div255(static_cast<uint32_t>(pg) * c8 + 127u);
                            pb = div255(static_cast<uint32_t>(pb) * c8 + 127u);
                            pa = div255(static_cast<uint32_t>(pa) * c8 + 127u);
                            if (pa == 0) continue;
                        }
                    }
                    blend_premul_px(dst, pr, pg, pb, pa);
                }
            }
            idx = end_idx;
            continue;
        }
        if (orig.op == DrawOp::PopTransform) continue;

        // Early Y-cull and zero-copy scaled parameters (never clones DrawCmd / std::string text!)
        if (orig.op == DrawOp::PopClip) {
            if (clips.size() > 1) {
                clips.pop_back();
                if (clip_has_rc.back() && !rclips.empty()) rclips.pop_back();
                clip_has_rc.pop_back();
            }
            continue;
        }

        const Rect sr{
            orig.rect.x * scale + shift_x,
            orig.rect.y * scale + shift_y,
            orig.rect.w * scale,
            orig.rect.h * scale
        };
        const float srad = orig.radius * scale;

        switch (orig.op) {
        case DrawOp::PushTransform:
        case DrawOp::PopTransform:
        case DrawOp::PopClip:
            break;
        case DrawOp::PushClip: {
            IClip nc{static_cast<int>(std::floor(sr.x)),
                     static_cast<int>(std::floor(sr.y)),
                     static_cast<int>(std::ceil(sr.x + sr.w)),
                     static_cast<int>(std::ceil(sr.y + sr.h))};
            IClip next_c = c.intersect(nc);
            if (next_c.empty()) {
                culled_clip_depth = 1;
                break;
            }
            clips.push_back(next_c);
            if (orig.clip_geo) {
                RClip rc;
                rc.shape = orig.clip_geo->shape;
                if (rc.shape == ClipShape::Circle || rc.shape == ClipShape::Ellipse) {
                    rc.cx = orig.clip_geo->cx * scale + shift_x;
                    rc.cy = orig.clip_geo->cy * scale + shift_y;
                    rc.hx = orig.clip_geo->rx * scale;
                    rc.hy = orig.clip_geo->ry * scale;
                } else if (rc.shape == ClipShape::Polygon) {
                    auto pgeo = std::make_shared<ClipGeo>();
                    pgeo->shape = ClipShape::Polygon;
                    pgeo->even_odd = orig.clip_geo->even_odd;
                    pgeo->poly.reserve(orig.clip_geo->poly.size());
                    for (const auto& pt : orig.clip_geo->poly)
                        pgeo->poly.emplace_back(pt.first * scale + shift_x, pt.second * scale + shift_y);
                    rc.geo = std::move(pgeo);
                }
                rclips.push_back(std::move(rc));
                clip_has_rc.push_back(true);
            } else {
                float rad = std::clamp(srad, 0.0f, std::min(sr.w, sr.h) * 0.5f);
                if (rad >= 0.5f && !sr.empty()) {
                    rclips.push_back({ClipShape::Rect,
                                      sr.x + sr.w * 0.5f,
                                      sr.y + sr.h * 0.5f,
                                      sr.w * 0.5f, sr.h * 0.5f, rad, nullptr});
                    clip_has_rc.push_back(true);
                } else {
                    clip_has_rc.push_back(false);
                }
            }
            break;
        }
        case DrawOp::BackdropBlur: {
            if (c.empty()) break;
            if (sr.y + sr.h <= static_cast<float>(c.y0) || sr.y >= static_cast<float>(c.y1)) break;
            draw_backdrop_blur(fb, w, h, c, rclips, sr, srad, orig.blur * scale);
            break;
        }
        case DrawOp::Gradient: {
            if (c.empty()) break;
            if (sr.y + sr.h <= static_cast<float>(c.y0) || sr.y >= static_cast<float>(c.y1)) break;
            draw_gradient(fb, w, c, rclips, orig, sr, srad, scale);
            break;
        }
        case DrawOp::ShadowRect: {
            if (c.empty()) break;
            const float sblur = orig.blur * scale;
            const float blur = std::max(1.0f, sblur);
            const float pad = std::ceil(blur * 1.5f);
            if (sr.y + sr.h + pad <= static_cast<float>(c.y0) || sr.y - pad >= static_cast<float>(c.y1)) break;
            draw_shadow_rect(fb, w, c, rclips, orig, sr, srad, sblur);
            break;
        }
        case DrawOp::FillRect: {
            if (c.empty()) break;
            if (sr.y + sr.h <= static_cast<float>(c.y0) || sr.y >= static_cast<float>(c.y1)) break;
            draw_fill_rect(fb, w, c, rclips, sr, orig.color, srad, orig.opacity);
            break;
        }
        case DrawOp::BorderRect: {
            if (c.empty()) break;
            if (sr.y + sr.h <= static_cast<float>(c.y0) || sr.y >= static_cast<float>(c.y1)) break;
            draw_border_rect(fb, w, c, rclips, orig, sr, srad,
                             orig.bt * scale, orig.br * scale, orig.bb * scale, orig.bl * scale);
            break;
        }
        case DrawOp::Text: {
            if (c.empty()) break;
            const float sfsz = std::max(4.0f, orig.font_size * scale);
            const float pad = std::max(8.0f, sfsz * 0.75f);
            if (sr.y + sr.h + pad <= static_cast<float>(c.y0) || sr.y - pad >= static_cast<float>(c.y1)) break;
            draw_text(fb, w, c, rclips, orig, fonts, sr, sfsz, orig.letter_spacing * scale);
            break;
        }
        case DrawOp::Image: {
            if (c.empty()) break;
            if (sr.y + sr.h <= static_cast<float>(c.y0) || sr.y >= static_cast<float>(c.y1)) break;
            if (orig.image && !orig.image->valid() && orig.image->deferred_svg) {
                materialize_deferred_svg(*orig.image, &fonts);
            }
            draw_image(fb, w, c, rclips, orig, sr, srad);
            break;
        }
        }
    }
}

void render_cmds(const std::vector<DrawCmd>& cmds, FontEngine& fonts,
                 uint8_t* fb, int w, int h, float shift_y, const IClip& initial_clip,
                 float scale = 1.0f, float shift_x = 0.0f) {
    render_cmds_span(cmds.data(), cmds.size(), fonts, fb, w, h, shift_y, initial_clip, scale, shift_x, 0);
}

} // namespace

void SoftwareRenderer::resize(int width, int height) {
    _w = std::max(1, width);
    _h = std::max(1, height);
    const size_t need = static_cast<size_t>(_w) * static_cast<size_t>(_h) * 4u;
    if (!_fb.empty() && _fb.size() != need) {
        _fb.clear();
        _fb.shrink_to_fit();
    }
}

void SoftwareRenderer::ensure_fb() {
    if (_w <= 0 || _h <= 0) return;
    const size_t need = static_cast<size_t>(_w) * static_cast<size_t>(_h) * 4u;
    if (_fb.size() != need) {
        _fb.assign(need, 255);
    }
}

void SoftwareRenderer::render_band(const DisplayList& dl, FontEngine& fonts,
                                   uint8_t* dst_rgba, int dst_w, int dst_h, float origin_y,
                                   float scale) {
    if (!dst_rgba || dst_w <= 0 || dst_h <= 0) return;
    const float s = std::clamp(scale, 0.2f, 4.0f);
    clear_rows(dst_rgba, dst_w, 0, dst_h, dl.clear_color);
    render_cmds(dl.cmds, fonts, dst_rgba, dst_w, dst_h, -origin_y * s, {0, 0, dst_w, dst_h}, s, 0.0f);
}

void SoftwareRenderer::render(const DisplayList& dl, FontEngine& fonts) {
    if (_w <= 0 || _h <= 0) return;
    ensure_fb();
    clear_rows(_fb.data(), _w, 0, _h, dl.clear_color);
    const IClip full{0, 0, _w, _h};
    render_cmds(dl.cmds, fonts, _fb.data(), _w, _h, 0.0f, full);
    for (const auto& sl : dl.sticky_layers) {
        IClip sclip = full;
        if (sl.has_clip) {
            sclip = full.intersect({static_cast<int>(std::floor(sl.clip_rect.x)),
                                    static_cast<int>(std::floor(sl.clip_rect.y)),
                                    static_cast<int>(std::ceil(sl.clip_rect.x + sl.clip_rect.w)),
                                    static_cast<int>(std::ceil(sl.clip_rect.y + sl.clip_rect.h))});
            if (sclip.empty()) continue;
        }
        float clamped_y = std::clamp(sl.sticky_top, sl.min_y, sl.max_y);
        render_cmds(sl.cmds, fonts, _fb.data(), _w, _h, clamped_y - sl.orig_y, sclip);
    }
    render_cmds(dl.fixed_cmds, fonts, _fb.data(), _w, _h, 0.0f, full);
    render_cmds(dl.chrome_cmds, fonts, _fb.data(), _w, _h, 0.0f, full);
}

void SoftwareRenderer::render_tiled(TileCache& cache, const DisplayList& dl, FontEngine& fonts,
                                    float scroll_y, float chrome_y, int scroll_dir) {
    ViewTransform vt;
    vt.scroll_y = scroll_y;
    vt.chrome_y = chrome_y;
    vt.scroll_dir = scroll_dir;
    vt.layout_w = static_cast<float>(_w);
    render_tiled(cache, dl, fonts, vt);
}

void SoftwareRenderer::render_tiled(TileCache& cache, const DisplayList& dl, FontEngine& fonts,
                                    const ViewTransform& vt,
                                    const std::vector<DrawCmd>* chrome_override) {
    if (_w <= 0 || _h <= 0) return;
    ensure_fb();

    const float zoom = std::clamp(vt.zoom, 0.2f, 6.0f);
    const float tscale = std::clamp(vt.tile_scale, 0.2f, 4.0f);
    const float layout_w = (vt.layout_w > 0.0f) ? vt.layout_w : static_cast<float>(_w);
    const int tile_w = std::max(1, static_cast<int>(std::ceil(layout_w * tscale)));
    const int page_y0 = std::clamp(static_cast<int>(std::round(vt.chrome_y)), 0, _h);
    const int page_h = _h - page_y0;

    if (page_y0 > 0) {
        clear_rows(_fb.data(), _w, 0, page_y0, dl.clear_color);
    }

    if (page_h > 0) {
        const float vis_css_h = static_cast<float>(page_h) / zoom;
        const bool is_first_paint_top = (vt.scroll_y <= 0.5f && cache.tile_count() == 0 &&
                                         vis_css_h * tscale > static_cast<float>(TileCache::kTileHeight));
        const int overscan_budget = (std::fabs(zoom - tscale) > 0.01f || is_first_paint_top) ? 0 : 1;
        cache.prepare(dl, fonts, tile_w, vt.scroll_y, vis_css_h, vt.scroll_dir, overscan_budget, tscale);

        const bool fast_1to1 = (tile_w == _w &&
                                std::fabs(zoom - tscale) < 1e-3f &&
                                std::fabs(vt.scroll_x) < 0.25f &&
                                std::fabs(vt.overscroll_x) < 0.25f &&
                                std::fabs(vt.overscroll_y) < 0.25f);
        if (fast_1to1) {
            const int iscroll = static_cast<int>(std::round(vt.scroll_y * tscale));
            const size_t row_bytes = static_cast<size_t>(_w) * 4;
            int screen_y = page_y0;

            while (screen_y < _h) {
                const int tile_doc_y = iscroll + (screen_y - page_y0);
                if (tile_doc_y < 0) {
                    const int fill_rows = std::min(-tile_doc_y, _h - screen_y);
                    clear_rows(_fb.data(), _w, screen_y, screen_y + fill_rows, dl.clear_color);
                    screen_y += fill_rows;
                    continue;
                }

                const int tile_idx = tile_doc_y / TileCache::kTileHeight;
                const int tile_row = tile_doc_y - tile_idx * TileCache::kTileHeight;
                const SurfaceTile* tile = cache.find_tile(tile_idx, dl.generation, tile_w, tscale);

                if (tile && tile->width == _w && tile_row < tile->height &&
                    tile->rgba.size() >= static_cast<size_t>(tile->height) * row_bytes) {
                    const int copy_rows = std::min(tile->height - tile_row, _h - screen_y);
                    const uint8_t* src = tile->rgba.data() + static_cast<size_t>(tile_row) * row_bytes;
                    uint8_t* dst = _fb.data() + static_cast<size_t>(screen_y) * row_bytes;
                    std::memcpy(dst, src, static_cast<size_t>(copy_rows) * row_bytes);
                    screen_y += copy_rows;
                } else {
                    const int fill_rows = std::min(TileCache::kTileHeight - tile_row, _h - screen_y);
                    clear_rows(_fb.data(), _w, screen_y, screen_y + fill_rows, dl.clear_color);
                    screen_y += fill_rows;
                }
            }
        } else {
            // Fast 16.16 fixed-point scaled blit from cached tiles (zero re-rasterization during active pinch!)
            const float step_t = tscale / zoom;
            const int32_t step_fp = static_cast<int32_t>(std::round(step_t * 65536.0f));
            const float base_tx = (vt.scroll_x - vt.overscroll_x / zoom) * tscale;
            const int32_t base_tx_fp = static_cast<int32_t>(std::round(base_tx * 65536.0f));
            const uint8_t cr = dl.clear_color.r, cg = dl.clear_color.g, cb = dl.clear_color.b;
            const size_t tile_row_bytes = static_cast<size_t>(tile_w) * 4;

            for (int sy = page_y0; sy < _h; ++sy) {
                uint8_t* dst = _fb.data() + static_cast<size_t>(sy) * static_cast<size_t>(_w) * 4;
                const float doc_y = vt.scroll_y + (static_cast<float>(sy - page_y0) - vt.overscroll_y) / zoom;
                const int ty = static_cast<int>(std::floor(doc_y * tscale));
                if (ty < 0) {
                    clear_rows(_fb.data(), _w, sy, sy + 1, dl.clear_color);
                    continue;
                }
                const int tile_idx = ty / TileCache::kTileHeight;
                const int tile_row = ty - tile_idx * TileCache::kTileHeight;
                const SurfaceTile* tile = cache.find_tile(tile_idx, dl.generation, tile_w, tscale);
                if (!tile || tile->width != tile_w || tile_row < 0 || tile_row >= tile->height ||
                    tile->rgba.size() < static_cast<size_t>(tile->height) * tile_row_bytes) {
                    clear_rows(_fb.data(), _w, sy, sy + 1, dl.clear_color);
                    continue;
                }
                const uint8_t* src_row = tile->rgba.data() + static_cast<size_t>(tile_row) * tile_row_bytes;
                int32_t tx_fp = base_tx_fp;
                for (int sx = 0; sx < _w; ++sx, tx_fp += step_fp, dst += 4) {
                    const int tx = tx_fp >> 16;
                    if (tx < 0 || tx >= tile_w) {
                        dst[0] = cr; dst[1] = cg; dst[2] = cb; dst[3] = 255;
                    } else {
                        const uint8_t* sp = src_row + static_cast<size_t>(tx) * 4;
                        dst[0] = sp[0]; dst[1] = sp[1]; dst[2] = sp[2]; dst[3] = 255;
                    }
                }
            }
        }

        for (const auto& sl : dl.sticky_layers) {
            IClip sclip{0, page_y0, _w, _h};
            if (sl.has_clip) {
                float sx0 = sl.clip_rect.x * zoom - vt.scroll_x * zoom + vt.overscroll_x;
                float sy0 = (sl.clip_rect.y - vt.scroll_y) * zoom + vt.chrome_y + vt.overscroll_y;
                sclip = sclip.intersect({static_cast<int>(std::floor(sx0)),
                                         static_cast<int>(std::floor(sy0)),
                                         static_cast<int>(std::ceil(sx0 + sl.clip_rect.w * zoom)),
                                         static_cast<int>(std::ceil(sy0 + sl.clip_rect.h * zoom))});
                if (sclip.empty()) continue;
            }
            float clamped_y = std::clamp(vt.scroll_y + sl.sticky_top, sl.min_y, sl.max_y);
            float sticky_shift_y = (clamped_y - sl.orig_y - vt.scroll_y) * zoom + vt.chrome_y + vt.overscroll_y;
            render_cmds(sl.cmds, fonts, _fb.data(), _w, _h, sticky_shift_y,
                        sclip, zoom, -vt.scroll_x * zoom + vt.overscroll_x);
        }

        render_cmds(dl.fixed_cmds, fonts, _fb.data(), _w, _h, vt.chrome_y + vt.overscroll_y,
                    {0, page_y0, _w, _h}, zoom, -vt.scroll_x * zoom + vt.overscroll_x);
    }

    const std::vector<DrawCmd>& chrome_list = chrome_override ? *chrome_override : dl.chrome_cmds;
    render_cmds(chrome_list, fonts, _fb.data(), _w, _h, 0.0f, {0, 0, _w, _h});
}

} // namespace brwsr
