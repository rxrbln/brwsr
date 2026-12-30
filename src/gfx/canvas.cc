// Native pixel-backed HTML5 Canvas 2D rendering context implementation
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/canvas.h"
#include "core/str.h"
#include "gfx/gl_tex_retire.h"

#include "abi/utf8.h"
#include "common/image_png.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace brwsr {

namespace {

constexpr float kCanvasPi = 3.14159265358979323846f;

std::string base64_encode(const uint8_t* data, size_t len) {
    static const char kTab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        if (i + 1 < len) v |= static_cast<uint32_t>(data[i + 1]) << 8;
        if (i + 2 < len) v |= static_cast<uint32_t>(data[i + 2]);
        out.push_back(kTab[(v >> 18) & 63]);
        out.push_back(kTab[(v >> 12) & 63]);
        out.push_back((i + 1 < len) ? kTab[(v >> 6) & 63] : '=');
        out.push_back((i + 2 < len) ? kTab[v & 63] : '=');
    }
    return out;
}

Color lerp_color(Color a, Color b, float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    auto mix = [t](uint8_t x, uint8_t y) -> uint8_t {
        return static_cast<uint8_t>(std::clamp(static_cast<int>(std::round(x + (y - x) * t)), 0, 255));
    };
    return {mix(a.r, b.r), mix(a.g, b.g), mix(a.b, b.b), mix(a.a, b.a)};
}

} // namespace

Color CanvasGradientSpec::sample(float x, float y) const {
    if (stops.empty()) return Color::clear();
    if (stops.size() == 1) return stops[0].second;
    float t = 0.0f;
    if (type == Type::Linear) {
        float dx = x1 - x0, dy = y1 - y0;
        float len2 = dx * dx + dy * dy;
        t = (len2 > 1e-6f) ? (((x - x0) * dx + (y - y0) * dy) / len2) : 0.0f;
    } else if (type == Type::Radial) {
        float dist = std::hypot(x - x1, y - y1);
        float denom = std::max(1e-4f, r1 - r0);
        t = (dist - r0) / denom;
    }
    t = std::clamp(t, 0.0f, 1.0f);
    if (t <= stops.front().first) return stops.front().second;
    if (t >= stops.back().first) return stops.back().second;
    for (size_t i = 0; i + 1 < stops.size(); ++i) {
        if (t >= stops[i].first && t <= stops[i + 1].first) {
            float span = std::max(1e-6f, stops[i + 1].first - stops[i].first);
            return lerp_color(stops[i].second, stops[i + 1].second, (t - stops[i].first) / span);
        }
    }
    return stops.back().second;
}

Canvas2D::Canvas2D(std::shared_ptr<Image> backing, int width, int height)
    : _img(backing ? std::move(backing) : std::make_shared<Image>()) {
    resize(width, height);
}

void Canvas2D::resize(int width, int height) {
    _req_w = width;
    _req_h = height;
    int w = std::max(width, 0);
    int h = std::max(height, 0);
    if (w > kMaxDimension || h > kMaxDimension ||
        static_cast<int64_t>(w) * h > kMaxPixels) {
        w = h = 0;
    }
    if (!_img) _img = std::make_shared<Image>();
    if (_img->gl_tex_id != 0 && (_img->width != w || _img->height != h)) {
        retire_gl_texture(_img->gl_tex_id);
        _img->gl_tex_id = 0;
        _img->gl_tex_version = 0;
    }
    _img->width = w;
    _img->height = h;
    _img->rgba.assign(static_cast<size_t>(w) * h * 4, 0);
    ++_img->anim_version;
    ++_img->content_version;
    _state = State{};
    _stack.clear();
    _path.clear();
}

void Canvas2D::mark_mutated() {
    // Keep existing gl_tex_id alive so GlRenderer updates it in-place with glTexSubImage2D!
    if (_img) {
        ++_img->anim_version;
        ++_img->content_version;
    }
}

void Canvas2D::save() {
    if (_stack.size() < 64) _stack.push_back(_state);
}

void Canvas2D::restore() {
    if (!_stack.empty()) {
        _state = _stack.back();
        _stack.pop_back();
    }
}

void Canvas2D::translate(float tx, float ty) {
    _state.xf = _state.xf.mul({1, 0, 0, 1, tx, ty});
}

void Canvas2D::scale(float sx, float sy) {
    _state.xf = _state.xf.mul({sx, 0, 0, sy, 0, 0});
}

void Canvas2D::rotate(float radians) {
    float c = std::cos(radians), s = std::sin(radians);
    _state.xf = _state.xf.mul({c, s, -s, c, 0, 0});
}

void Canvas2D::transform(float a, float b, float c, float d, float e, float f) {
    _state.xf = _state.xf.mul({a, b, c, d, e, f});
}

void Canvas2D::set_transform(float a, float b, float c, float d, float e, float f) {
    _state.xf = {a, b, c, d, e, f};
}

void Canvas2D::reset_transform() {
    _state.xf = CanvasMat2D{};
}

void Canvas2D::set_global_alpha(float a) {
    if (std::isfinite(a)) _state.global_alpha = std::clamp(a, 0.0f, 1.0f);
}

void Canvas2D::set_line_width(float w) {
    if (std::isfinite(w) && w > 0.0f) _state.line_width = w;
}

void Canvas2D::set_font(std::string_view css_font) {
    _state.font_weight = 400;
    _state.font_italic = false;
    _state.font_family = FontFamily::Sans;
    for (auto tok : split_ws(css_font)) {
        std::string low = ascii_lower(tok);
        if (low == "bold" || low == "700" || low == "800" || low == "900") _state.font_weight = 700;
        else if (low == "italic" || low == "oblique") _state.font_italic = true;
        else if (low.find("mono") != std::string::npos || low.find("courier") != std::string::npos)
            _state.font_family = FontFamily::Mono;
        else if (low.find("serif") != std::string::npos && low.find("sans") == std::string::npos)
            _state.font_family = FontFamily::Serif;
        else {
            float sz = 0.0f;
            if (low.size() > 2 && low.substr(low.size() - 2) == "px" &&
                parse_float(std::string_view(low).substr(0, low.size() - 2), sz) && sz > 0.0f) {
                _state.font_size = std::clamp(sz, 4.0f, 256.0f);
            }
        }
    }
}

void Canvas2D::set_text_align(std::string_view align) { _state.text_align = ascii_lower(align); }
void Canvas2D::set_text_baseline(std::string_view baseline) { _state.text_baseline = ascii_lower(baseline); }

namespace {

inline void blend_px_ptr(uint8_t* dst, Color c, uint8_t cov, uint32_t ga_u8) {
    if (cov == 0 || ga_u8 == 0) return;
    uint32_t sa = (static_cast<uint32_t>(c.a) * cov * ga_u8 + 32512u) / 65025u;
    if (sa == 0) return;
    if (sa >= 255u) {
        dst[0] = c.r; dst[1] = c.g; dst[2] = c.b; dst[3] = 255;
        return;
    }
    uint32_t da = dst[3];
    uint32_t inv_sa = 255u - sa;
    uint32_t out_a = sa + (da * inv_sa + 127u) / 255u;
    if (out_a == 0) return;
    uint32_t da_inv = da * inv_sa;
    uint32_t half_a = out_a >> 1;
    dst[0] = static_cast<uint8_t>(std::min<uint32_t>(255u, (c.r * sa + (dst[0] * da_inv + 127u) / 255u + half_a) / out_a));
    dst[1] = static_cast<uint8_t>(std::min<uint32_t>(255u, (c.g * sa + (dst[1] * da_inv + 127u) / 255u + half_a) / out_a));
    dst[2] = static_cast<uint8_t>(std::min<uint32_t>(255u, (c.b * sa + (dst[2] * da_inv + 127u) / 255u + half_a) / out_a));
    dst[3] = static_cast<uint8_t>(std::min<uint32_t>(255u, out_a));
}

#ifdef BRWSR_KRNL
std::vector<std::pair<float, int>> g_poly_xs;
std::vector<uint8_t> g_poly_cov_row;
#else
thread_local std::vector<std::pair<float, int>> g_poly_xs;
thread_local std::vector<uint8_t> g_poly_cov_row;
#endif

} // namespace

void Canvas2D::blend_px(int x, int y, Color c, uint8_t cov) {
    if (!_img || x < 0 || y < 0 || x >= _img->width || y >= _img->height || cov == 0) return;
    const uint32_t ga_u8 = static_cast<uint32_t>(std::round(_state.global_alpha * 255.0f));
    uint8_t* dst = _img->rgba.data() + (static_cast<size_t>(y) * _img->width + static_cast<size_t>(x)) * 4;
    blend_px_ptr(dst, c, cov, ga_u8);
}

void Canvas2D::fill_polys(const std::vector<Subpath>& polys, Color solid, const CanvasGradientSpec& grad, bool evenodd) {
    if (!_img || polys.empty()) return;
    const uint32_t ga_u8 = static_cast<uint32_t>(std::round(_state.global_alpha * 255.0f));
    if (ga_u8 == 0) return;
    const bool use_grad = (grad.type != CanvasGradientSpec::Type::None);
    const uint32_t solid_eff_a = use_grad ? 0u : ((static_cast<uint32_t>(solid.a) * ga_u8 + 127u) / 255u);
    if (!use_grad && solid_eff_a == 0) return;

    const int w = _img->width, h = _img->height;
    float min_y = static_cast<float>(h), max_y = 0.0f;
    for (const auto& sp : polys) {
        for (const auto& pt : sp.pts) {
            min_y = std::min(min_y, pt.second);
            max_y = std::max(max_y, pt.second);
        }
    }
    int y0 = std::max(0, static_cast<int>(std::floor(min_y)));
    int y1 = std::min(h - 1, static_cast<int>(std::ceil(max_y)));
    if (y0 > y1) return;

    auto& xs = g_poly_xs;
    auto& cov_row = g_poly_cov_row;
    if (cov_row.size() < static_cast<size_t>(w)) cov_row.resize(static_cast<size_t>(w), 0);

    const uint8_t opaque_px[4] = {solid.r, solid.g, solid.b, 255};
    uint32_t opaque_word = 0;
    std::memcpy(&opaque_word, opaque_px, 4);
    const uint32_t solid_inv_a = 255u - solid_eff_a;

    for (int y = y0; y <= y1; ++y) {
        int row_x0 = w;
        int row_x1 = 0;
        constexpr int kSS = 4;
        for (int sy = 0; sy < kSS; ++sy) {
            float sample_y = static_cast<float>(y) + (static_cast<float>(sy) + 0.5f) / kSS;
            xs.clear();
            for (const auto& sp : polys) {
                if (sp.pts.size() < 2) continue;
                size_t n = sp.pts.size();
                for (size_t i = 0; i < n; ++i) {
                    const auto& p0 = sp.pts[i];
                    const auto& p1 = sp.pts[(i + 1) % n];
                    if ((p0.second <= sample_y && p1.second > sample_y) ||
                        (p1.second <= sample_y && p0.second > sample_y)) {
                        float t = (sample_y - p0.second) / (p1.second - p0.second);
                        float ix = p0.first + t * (p1.first - p0.first);
                        xs.emplace_back(ix, (p1.second > p0.second) ? 1 : -1);
                    }
                }
            }
            if (xs.size() < 2) continue;
            std::sort(xs.begin(), xs.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            if (evenodd) {
                for (size_t i = 0; i + 1 < xs.size(); i += 2) {
                    int x0 = std::max(0, static_cast<int>(std::floor(xs[i].first)));
                    int x1 = std::min(w, static_cast<int>(std::ceil(xs[i + 1].first)));
                    if (x0 < x1) {
                        if (x0 < row_x0) row_x0 = x0;
                        if (x1 > row_x1) row_x1 = x1;
                        for (int x = x0; x < x1; ++x) cov_row[static_cast<size_t>(x)] += (255 / kSS);
                    }
                }
            } else {
                int wind = 0;
                for (size_t i = 0; i + 1 < xs.size(); ++i) {
                    wind += xs[i].second;
                    if (wind != 0) {
                        int x0 = std::max(0, static_cast<int>(std::floor(xs[i].first)));
                        int x1 = std::min(w, static_cast<int>(std::ceil(xs[i + 1].first)));
                        if (x0 < x1) {
                            if (x0 < row_x0) row_x0 = x0;
                            if (x1 > row_x1) row_x1 = x1;
                            for (int x = x0; x < x1; ++x) cov_row[static_cast<size_t>(x)] += (255 / kSS);
                        }
                    }
                }
            }
        }
        if (row_x0 >= row_x1) continue;
        uint8_t* row_dst = _img->rgba.data() + static_cast<size_t>(y) * static_cast<size_t>(w) * 4u;
        if (!use_grad) {
            int x = row_x0;
            while (x < row_x1) {
                uint8_t cv = cov_row[static_cast<size_t>(x)];
                if (cv == 0) { ++x; continue; }
                if (cv >= 252) {
                    int start = x;
                    while (x < row_x1 && cov_row[static_cast<size_t>(x)] >= 252) ++x;
                    const int span = x - start;
                    uint8_t* dst = row_dst + static_cast<size_t>(start) * 4u;
                    if (solid_eff_a >= 255u) {
                        int i = 0;
                        for (; i + 4 <= span; i += 4, dst += 16) {
                            std::memcpy(dst + 0,  &opaque_word, 4);
                            std::memcpy(dst + 4,  &opaque_word, 4);
                            std::memcpy(dst + 8,  &opaque_word, 4);
                            std::memcpy(dst + 12, &opaque_word, 4);
                        }
                        for (; i < span; ++i, dst += 4) std::memcpy(dst, &opaque_word, 4);
                    } else {
                        for (int i = 0; i < span; ++i, dst += 4) {
                            uint32_t da = dst[3];
                            uint32_t out_a = solid_eff_a + (da * solid_inv_a + 127u) / 255u;
                            if (out_a == 0) continue;
                            uint32_t da_inv = da * solid_inv_a;
                            uint32_t half_a = out_a >> 1;
                            dst[0] = static_cast<uint8_t>(std::min<uint32_t>(255u, (solid.r * solid_eff_a + (dst[0] * da_inv + 127u) / 255u + half_a) / out_a));
                            dst[1] = static_cast<uint8_t>(std::min<uint32_t>(255u, (solid.g * solid_eff_a + (dst[1] * da_inv + 127u) / 255u + half_a) / out_a));
                            dst[2] = static_cast<uint8_t>(std::min<uint32_t>(255u, (solid.b * solid_eff_a + (dst[2] * da_inv + 127u) / 255u + half_a) / out_a));
                            dst[3] = static_cast<uint8_t>(std::min<uint32_t>(255u, out_a));
                        }
                    }
                } else {
                    blend_px_ptr(row_dst + static_cast<size_t>(x) * 4u, solid, cv, ga_u8);
                    ++x;
                }
            }
        } else {
            const float fy = static_cast<float>(y) + 0.5f;
            for (int x = row_x0; x < row_x1; ++x) {
                uint8_t cv = cov_row[static_cast<size_t>(x)];
                if (cv == 0) continue;
                if (cv >= 252) cv = 255;
                Color col = grad.sample(static_cast<float>(x) + 0.5f, fy);
                blend_px_ptr(row_dst + static_cast<size_t>(x) * 4u, col, cv, ga_u8);
            }
        }
        std::memset(cov_row.data() + row_x0, 0, static_cast<size_t>(row_x1 - row_x0));
    }
    mark_mutated();
}

void Canvas2D::stroke_polys(const std::vector<Subpath>& polys, Color solid, const CanvasGradientSpec& grad) {
    if (!_img || polys.empty()) return;
    float scale = std::sqrt(std::fabs(_state.xf.a * _state.xf.d - _state.xf.b * _state.xf.c));
    float hw = std::max(0.5f, _state.line_width * std::max(0.25f, scale) * 0.5f);
    std::vector<Subpath> quads;
    for (const auto& sp : polys) {
        if (sp.pts.size() < 2) continue;
        size_t segs = sp.closed ? sp.pts.size() : (sp.pts.size() - 1);
        for (size_t i = 0; i < segs; ++i) {
            const auto& p0 = sp.pts[i];
            const auto& p1 = sp.pts[(i + 1) % sp.pts.size()];
            float dx = p1.first - p0.first, dy = p1.second - p0.second;
            float len = std::hypot(dx, dy);
            if (len < 1e-4f) continue;
            float nx = -dy / len * hw, ny = dx / len * hw;
            Subpath q;
            q.closed = true;
            q.pts = {
                {p0.first + nx, p0.second + ny},
                {p1.first + nx, p1.second + ny},
                {p1.first - nx, p1.second - ny},
                {p0.first - nx, p0.second - ny}
            };
            quads.push_back(std::move(q));
        }
    }
    fill_polys(quads, solid, grad, false);
}

void Canvas2D::clear_rect(float x, float y, float w, float h) {
    if (!_img || w <= 0 || h <= 0) return;
    auto p0 = _state.xf.apply(x, y);
    auto p1 = _state.xf.apply(x + w, y + h);
    int x0 = std::max(0, static_cast<int>(std::floor(std::min(p0.first, p1.first))));
    int y0 = std::max(0, static_cast<int>(std::floor(std::min(p0.second, p1.second))));
    int x1 = std::min(_img->width, static_cast<int>(std::ceil(std::max(p0.first, p1.first))));
    int y1 = std::min(_img->height, static_cast<int>(std::ceil(std::max(p0.second, p1.second))));
    for (int py = y0; py < y1; ++py) {
        if (x1 > x0) {
            std::memset(_img->rgba.data() + (static_cast<size_t>(py) * _img->width + static_cast<size_t>(x0)) * 4,
                        0, static_cast<size_t>(x1 - x0) * 4);
        }
    }
    mark_mutated();
}

void Canvas2D::fill_rect(float x, float y, float w, float h) {
    if (!_img || w == 0 || h == 0) return;
    // Fast axis-aligned path (pure translate/scale): skips 4x polygon scanline rasterizer
    if (std::fabs(_state.xf.b) < 1e-6f && std::fabs(_state.xf.c) < 1e-6f) {
        auto p0 = _state.xf.apply(x, y);
        auto p1 = _state.xf.apply(x + w, y + h);
        float rx0 = std::min(p0.first, p1.first);
        float rx1 = std::max(p0.first, p1.first);
        float ry0 = std::min(p0.second, p1.second);
        float ry1 = std::max(p0.second, p1.second);
        if (!std::isfinite(rx0) || !std::isfinite(rx1) || !std::isfinite(ry0) || !std::isfinite(ry1)) return;
        const int cw = _img->width, ch = _img->height;
        int x0 = std::max(0, static_cast<int>(std::floor(rx0)));
        int y0 = std::max(0, static_cast<int>(std::floor(ry0)));
        int x1 = std::min(cw, static_cast<int>(std::ceil(rx1)));
        int y1 = std::min(ch, static_cast<int>(std::ceil(ry1)));
        if (x0 >= x1 || y0 >= y1) return;

        const bool use_grad = (_state.fill_grad.type != CanvasGradientSpec::Type::None);
        const int ix0 = std::clamp(static_cast<int>(std::ceil(rx0)), x0, x1);
        const int ix1 = std::clamp(static_cast<int>(std::floor(rx1)), ix0, x1);
        const int iy0 = std::clamp(static_cast<int>(std::ceil(ry0)), y0, y1);
        const int iy1 = std::clamp(static_cast<int>(std::floor(ry1)), iy0, y1);

        if (!use_grad) {
            const Color col = _state.fill_color;
            const uint32_t eff_a = static_cast<uint32_t>(std::round(static_cast<float>(col.a) * _state.global_alpha));
            if (eff_a == 0) return;

            auto fill_edge_row = [&](int py, float cy_cov) {
                if (cy_cov <= 0.0f) return;
                for (int px = x0; px < x1; ++px) {
                    float cx_cov = std::min(static_cast<float>(px + 1), rx1) - std::max(static_cast<float>(px), rx0);
                    if (cx_cov <= 0.0f) continue;
                    uint8_t cv = static_cast<uint8_t>(std::clamp(static_cast<int>(std::round(cx_cov * cy_cov * 255.0f)), 0, 255));
                    if (cv) blend_px(px, py, col, cv);
                }
            };

            for (int py = y0; py < iy0; ++py) {
                fill_edge_row(py, std::min(static_cast<float>(py + 1), ry1) - std::max(static_cast<float>(py), ry0));
            }
            const uint8_t opaque_px[4] = {col.r, col.g, col.b, 255};
            uint32_t opaque_word = 0;
            std::memcpy(&opaque_word, opaque_px, 4);
            for (int py = iy0; py < iy1; ++py) {
                for (int px = x0; px < ix0; ++px) {
                    float cx_cov = std::min(static_cast<float>(px + 1), rx1) - std::max(static_cast<float>(px), rx0);
                    uint8_t cv = static_cast<uint8_t>(std::clamp(static_cast<int>(std::round(cx_cov * 255.0f)), 0, 255));
                    if (cv) blend_px(px, py, col, cv);
                }
                if (ix1 > ix0) {
                    uint8_t* dst = _img->rgba.data() + (static_cast<size_t>(py) * cw + static_cast<size_t>(ix0)) * 4u;
                    const int span = ix1 - ix0;
                    if (eff_a >= 255u) {
                        int i = 0;
                        for (; i + 4 <= span; i += 4, dst += 16) {
                            std::memcpy(dst + 0,  &opaque_word, 4);
                            std::memcpy(dst + 4,  &opaque_word, 4);
                            std::memcpy(dst + 8,  &opaque_word, 4);
                            std::memcpy(dst + 12, &opaque_word, 4);
                        }
                        for (; i < span; ++i, dst += 4) std::memcpy(dst, &opaque_word, 4);
                    } else {
                        const uint32_t inv_sa = 255u - eff_a;
                        for (int i = 0; i < span; ++i, dst += 4) {
                            uint32_t da = dst[3];
                            uint32_t out_a = eff_a + (da * inv_sa + 127u) / 255u;
                            if (out_a == 0) continue;
                            uint32_t da_inv = da * inv_sa;
                            dst[0] = static_cast<uint8_t>(std::min<uint32_t>(255u, (col.r * eff_a + (dst[0] * da_inv + 127u) / 255u + out_a / 2u) / out_a));
                            dst[1] = static_cast<uint8_t>(std::min<uint32_t>(255u, (col.g * eff_a + (dst[1] * da_inv + 127u) / 255u + out_a / 2u) / out_a));
                            dst[2] = static_cast<uint8_t>(std::min<uint32_t>(255u, (col.b * eff_a + (dst[2] * da_inv + 127u) / 255u + out_a / 2u) / out_a));
                            dst[3] = static_cast<uint8_t>(std::min<uint32_t>(255u, out_a));
                        }
                    }
                }
                for (int px = ix1; px < x1; ++px) {
                    float cx_cov = std::min(static_cast<float>(px + 1), rx1) - std::max(static_cast<float>(px), rx0);
                    uint8_t cv = static_cast<uint8_t>(std::clamp(static_cast<int>(std::round(cx_cov * 255.0f)), 0, 255));
                    if (cv) blend_px(px, py, col, cv);
                }
            }
            for (int py = iy1; py < y1; ++py) {
                fill_edge_row(py, std::min(static_cast<float>(py + 1), ry1) - std::max(static_cast<float>(py), ry0));
            }
        } else {
            for (int py = y0; py < y1; ++py) {
                float cy_cov = std::min(static_cast<float>(py + 1), ry1) - std::max(static_cast<float>(py), ry0);
                if (cy_cov <= 0.0f) continue;
                const float fy = static_cast<float>(py) + 0.5f;
                for (int px = x0; px < x1; ++px) {
                    float cx_cov = std::min(static_cast<float>(px + 1), rx1) - std::max(static_cast<float>(px), rx0);
                    if (cx_cov <= 0.0f) continue;
                    uint8_t cv = static_cast<uint8_t>(std::clamp(static_cast<int>(std::round(cx_cov * cy_cov * 255.0f)), 0, 255));
                    if (cv) blend_px(px, py, _state.fill_grad.sample(static_cast<float>(px) + 0.5f, fy), cv);
                }
            }
        }
        mark_mutated();
        return;
    }

    Subpath sp;
    sp.closed = true;
    sp.pts = {
        _state.xf.apply(x, y),
        _state.xf.apply(x + w, y),
        _state.xf.apply(x + w, y + h),
        _state.xf.apply(x, y + h)
    };
    fill_polys({sp}, _state.fill_color, _state.fill_grad, false);
}

void Canvas2D::stroke_rect(float x, float y, float w, float h) {
    if (!_img || (w == 0 && h == 0)) return;
    Subpath sp;
    sp.closed = true;
    sp.pts = {
        _state.xf.apply(x, y),
        _state.xf.apply(x + w, y),
        _state.xf.apply(x + w, y + h),
        _state.xf.apply(x, y + h)
    };
    stroke_polys({sp}, _state.stroke_color, _state.stroke_grad);
}

void Canvas2D::begin_path() { _path.clear(); }

void Canvas2D::close_path() {
    if (!_path.empty()) _path.back().closed = true;
}

void Canvas2D::move_to(float x, float y) {
    Subpath sp;
    sp.pts.push_back(_state.xf.apply(x, y));
    _path.push_back(std::move(sp));
}

void Canvas2D::line_to(float x, float y) {
    if (_path.empty()) { move_to(x, y); return; }
    _path.back().pts.push_back(_state.xf.apply(x, y));
}

void Canvas2D::quadratic_curve_to(float cpx, float cpy, float x, float y) {
    if (_path.empty() || _path.back().pts.empty()) { move_to(cpx, cpy); }
    auto p0 = _path.back().pts.back();
    auto p1 = _state.xf.apply(cpx, cpy);
    auto p2 = _state.xf.apply(x, y);
    constexpr int kSteps = 16;
    for (int i = 1; i <= kSteps; ++i) {
        float t = static_cast<float>(i) / kSteps;
        float u = 1.0f - t;
        float px = u * u * p0.first + 2 * u * t * p1.first + t * t * p2.first;
        float py = u * u * p0.second + 2 * u * t * p1.second + t * t * p2.second;
        _path.back().pts.emplace_back(px, py);
    }
}

void Canvas2D::bezier_curve_to(float cp1x, float cp1y, float cp2x, float cp2y, float x, float y) {
    if (_path.empty() || _path.back().pts.empty()) { move_to(cp1x, cp1y); }
    auto p0 = _path.back().pts.back();
    auto p1 = _state.xf.apply(cp1x, cp1y);
    auto p2 = _state.xf.apply(cp2x, cp2y);
    auto p3 = _state.xf.apply(x, y);
    constexpr int kSteps = 20;
    for (int i = 1; i <= kSteps; ++i) {
        float t = static_cast<float>(i) / kSteps;
        float u = 1.0f - t;
        float px = u*u*u*p0.first + 3*u*u*t*p1.first + 3*u*t*t*p2.first + t*t*t*p3.first;
        float py = u*u*u*p0.second + 3*u*u*t*p1.second + 3*u*t*t*p2.second + t*t*t*p3.second;
        _path.back().pts.emplace_back(px, py);
    }
}

void Canvas2D::ellipse(float cx, float cy, float rx, float ry, float rot, float start_ang, float end_ang, bool ccw) {
    if (rx <= 0 || ry <= 0) return;
    float sweep = end_ang - start_ang;
    if (!ccw && sweep < 0) sweep += 2.0f * kCanvasPi * std::ceil(-sweep / (2.0f * kCanvasPi));
    if (ccw && sweep > 0) sweep -= 2.0f * kCanvasPi * std::ceil(sweep / (2.0f * kCanvasPi));
    if (std::fabs(sweep) > 2.0f * kCanvasPi) sweep = ccw ? -2.0f * kCanvasPi : 2.0f * kCanvasPi;
    int segs = std::clamp(static_cast<int>(std::ceil(std::fabs(sweep) * std::max(rx, ry) * 0.4f)), 12, 96);
    float cr = std::cos(rot), sr = std::sin(rot);
    for (int i = 0; i <= segs; ++i) {
        float a = start_ang + sweep * (static_cast<float>(i) / segs);
        float lx = std::cos(a) * rx, ly = std::sin(a) * ry;
        float px = cx + lx * cr - ly * sr;
        float py = cy + lx * sr + ly * cr;
        if (i == 0 && _path.empty()) move_to(px, py);
        else line_to(px, py);
    }
}

void Canvas2D::arc(float cx, float cy, float r, float start_ang, float end_ang, bool ccw) {
    ellipse(cx, cy, r, r, 0.0f, start_ang, end_ang, ccw);
}

void Canvas2D::rect(float x, float y, float w, float h) {
    move_to(x, y);
    line_to(x + w, y);
    line_to(x + w, y + h);
    line_to(x, y + h);
    close_path();
}

void Canvas2D::round_rect(float x, float y, float w, float h, float radius) {
    float r = std::clamp(radius, 0.0f, std::min(std::fabs(w), std::fabs(h)) * 0.5f);
    if (r <= 0.1f) { rect(x, y, w, h); return; }
    move_to(x + r, y);
    line_to(x + w - r, y);
    arc(x + w - r, y + r, r, -kCanvasPi * 0.5f, 0.0f, false);
    line_to(x + w, y + h - r);
    arc(x + w - r, y + h - r, r, 0.0f, kCanvasPi * 0.5f, false);
    line_to(x + r, y + h);
    arc(x + r, y + h - r, r, kCanvasPi * 0.5f, kCanvasPi, false);
    line_to(x, y + r);
    arc(x + r, y + r, r, kCanvasPi, kCanvasPi * 1.5f, false);
    close_path();
}

void Canvas2D::fill(bool evenodd) {
    fill_polys(_path, _state.fill_color, _state.fill_grad, evenodd);
}

void Canvas2D::stroke() {
    stroke_polys(_path, _state.stroke_color, _state.stroke_grad);
}

float Canvas2D::measure_text(std::string_view text, FontEngine& fonts) const {
    return fonts.measure_text(text, _state.font_family, _state.font_size, _state.font_weight, _state.font_italic);
}

void Canvas2D::fill_text(std::string_view text, float x, float y, FontEngine& fonts) {
    if (!_img || text.empty()) return;
    float tw = measure_text(text, fonts);
    float ox = x;
    if (_state.text_align == "center") ox -= tw * 0.5f;
    else if (_state.text_align == "right" || _state.text_align == "end") ox -= tw;

    FontMetrics fm = fonts.metrics(_state.font_family, _state.font_size, _state.font_weight, _state.font_italic);
    float base_y = y;
    if (_state.text_baseline == "top" || _state.text_baseline == "hanging") base_y += fm.ascent;
    else if (_state.text_baseline == "middle") base_y += (fm.ascent - fm.descent) * 0.5f;
    else if (_state.text_baseline == "bottom") base_y -= fm.descent;

    auto pt = _state.xf.apply(ox, base_y);
    float pen_x = pt.first;
    float pen_y = pt.second;
    const bool use_grad = (_state.fill_grad.type != CanvasGradientSpec::Type::None);

    const uint32_t ga_u8 = static_cast<uint32_t>(std::round(_state.global_alpha * 255.0f));
    if (ga_u8 == 0) return;
    const int cw = _img->width, ch = _img->height;
    utf8::decode(text.data(), text.size(), [&](uint32_t cp) {
        if (cp == utf8::kInvalid) cp = utf8::kReplacement;
        const GlyphBitmap& g = fonts.glyph(cp, _state.font_family, _state.font_size, _state.font_weight, _state.font_italic);
        int gx = static_cast<int>(std::round(pen_x)) + g.bearing_x;
        int gy = static_cast<int>(std::round(pen_y)) - g.bearing_y;
        int r0 = std::max(0, -gy), r1 = std::min(g.height, ch - gy);
        int c0 = std::max(0, -gx), c1 = std::min(g.width, cw - gx);
        for (int row = r0; row < r1; ++row) {
            uint8_t* dst = _img->rgba.data() + (static_cast<size_t>(gy + row) * cw + static_cast<size_t>(gx + c0)) * 4u;
            const uint8_t* src_a = g.alpha.data() + static_cast<size_t>(row) * g.width + static_cast<size_t>(c0);
            for (int col = c0; col < c1; ++col, ++src_a, dst += 4) {
                uint8_t a = *src_a;
                if (a == 0) continue;
                Color c = use_grad ? _state.fill_grad.sample(static_cast<float>(gx + col), static_cast<float>(gy + row))
                                   : _state.fill_color;
                blend_px_ptr(dst, c, a, ga_u8);
            }
        }
        pen_x += g.advance;
    });
    mark_mutated();
}

void Canvas2D::draw_image(const Image& src, float sx, float sy, float sw, float sh,
                          float dx, float dy, float dw, float dh) {
    if (!_img || !src.valid() || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
    const std::vector<uint8_t>& src_px = src.active_rgba();
    if (src_px.size() < static_cast<size_t>(src.width) * static_cast<size_t>(src.height) * 4u) return;

    const CanvasMat2D& xf = _state.xf;
    if (std::fabs(xf.b) < 1e-6f && std::fabs(xf.c) < 1e-6f) {
        // Fast axis-aligned path (pure translate/scale, including negative scale flips)
        auto p0 = xf.apply(dx, dy);
        auto p1 = xf.apply(dx + dw, dy + dh);
        float span_x = p1.first - p0.first;
        float span_y = p1.second - p0.second;
        if (!std::isfinite(p0.first) || !std::isfinite(p0.second) ||
            !std::isfinite(p1.first) || !std::isfinite(p1.second) ||
            std::fabs(span_x) < 1e-6f || std::fabs(span_y) < 1e-6f) return;

        float min_x = std::min(p0.first, p1.first);
        float max_x = std::max(p0.first, p1.first);
        float min_y = std::min(p0.second, p1.second);
        float max_y = std::max(p0.second, p1.second);
        int x0 = static_cast<int>(std::floor(std::clamp(min_x, 0.0f, static_cast<float>(_img->width))));
        int y0 = static_cast<int>(std::floor(std::clamp(min_y, 0.0f, static_cast<float>(_img->height))));
        int x1 = static_cast<int>(std::ceil(std::clamp(max_x, 0.0f, static_cast<float>(_img->width))));
        int y1 = static_cast<int>(std::ceil(std::clamp(max_y, 0.0f, static_cast<float>(_img->height))));
        if (x0 >= x1 || y0 >= y1) return;

        const uint32_t ga_u8 = static_cast<uint32_t>(std::round(_state.global_alpha * 255.0f));
        if (ga_u8 == 0) return;
        float inv_span_x = 1.0f / span_x;
        float inv_span_y = 1.0f / span_y;
        for (int py = y0; py < y1; ++py) {
            float v = (static_cast<float>(py) + 0.5f - p0.second) * inv_span_y;
            if (v < 0.0f || v >= 1.0f) continue;
            int isy = std::clamp(static_cast<int>(std::floor(sy + v * sh)), 0, src.height - 1);
            const uint8_t* src_row = src_px.data() + static_cast<size_t>(isy) * src.width * 4;
            uint8_t* dst_row = _img->rgba.data() + (static_cast<size_t>(py) * _img->width + static_cast<size_t>(x0)) * 4u;
            for (int px = x0; px < x1; ++px, dst_row += 4) {
                float u = (static_cast<float>(px) + 0.5f - p0.first) * inv_span_x;
                if (u < 0.0f || u >= 1.0f) continue;
                int isx = std::clamp(static_cast<int>(std::floor(sx + u * sw)), 0, src.width - 1);
                const uint8_t* sp = src_row + static_cast<size_t>(isx) * 4;
                if (sp[3] != 0) blend_px_ptr(dst_row, {sp[0], sp[1], sp[2], sp[3]}, 255, ga_u8);
            }
        }
        mark_mutated();
        return;
    }

    // General 2D affine transform path (rotation / skew) with premultiplied bilinear filtering
    float det = xf.a * xf.d - xf.b * xf.c;
    if (!std::isfinite(det) || std::fabs(det) < 1e-9f) return;

    auto c00 = xf.apply(dx, dy);
    auto c10 = xf.apply(dx + dw, dy);
    auto c01 = xf.apply(dx, dy + dh);
    auto c11 = xf.apply(dx + dw, dy + dh);

    float min_x = std::min(std::min(c00.first, c10.first), std::min(c01.first, c11.first));
    float max_x = std::max(std::max(c00.first, c10.first), std::max(c01.first, c11.first));
    float min_y = std::min(std::min(c00.second, c10.second), std::min(c01.second, c11.second));
    float max_y = std::max(std::max(c00.second, c10.second), std::max(c01.second, c11.second));
    if (!std::isfinite(min_x) || !std::isfinite(max_x) ||
        !std::isfinite(min_y) || !std::isfinite(max_y)) return;

    int x0 = static_cast<int>(std::floor(std::clamp(min_x, 0.0f, static_cast<float>(_img->width))));
    int y0 = static_cast<int>(std::floor(std::clamp(min_y, 0.0f, static_cast<float>(_img->height))));
    int x1 = static_cast<int>(std::ceil(std::clamp(max_x, 0.0f, static_cast<float>(_img->width))));
    int y1 = static_cast<int>(std::ceil(std::clamp(max_y, 0.0f, static_cast<float>(_img->height))));
    if (x0 >= x1 || y0 >= y1) return;

    float inv_det = 1.0f / det;
    float inv_a =  xf.d * inv_det;
    float inv_c = -xf.c * inv_det;
    float inv_b = -xf.b * inv_det;
    float inv_d =  xf.a * inv_det;
    float inv_dw = 1.0f / dw;
    float inv_dh = 1.0f / dh;

    int min_sx = std::clamp(static_cast<int>(std::floor(sx)), 0, src.width - 1);
    int min_sy = std::clamp(static_cast<int>(std::floor(sy)), 0, src.height - 1);
    int max_sx = std::clamp(static_cast<int>(std::ceil(sx + sw)) - 1, min_sx, src.width - 1);
    int max_sy = std::clamp(static_cast<int>(std::ceil(sy + sh)) - 1, min_sy, src.height - 1);
    float f_min_sx = static_cast<float>(min_sx);
    float f_min_sy = static_cast<float>(min_sy);
    float f_max_sx = static_cast<float>(max_sx);
    float f_max_sy = static_cast<float>(max_sy);

    auto to_u8 = [](float val) -> uint8_t {
        return static_cast<uint8_t>(std::clamp(static_cast<int>(std::round(val)), 0, 255));
    };

    const uint32_t ga_u8 = static_cast<uint32_t>(std::round(_state.global_alpha * 255.0f));
    if (ga_u8 == 0) return;

    for (int py = y0; py < y1; ++py) {
        float ry = static_cast<float>(py) + 0.5f - xf.f;
        float row_lx = inv_c * ry;
        float row_ly = inv_d * ry;
        uint8_t* dst_row = _img->rgba.data() + (static_cast<size_t>(py) * _img->width + static_cast<size_t>(x0)) * 4u;
        for (int px = x0; px < x1; ++px, dst_row += 4) {
            float rx = static_cast<float>(px) + 0.5f - xf.e;
            float lx = inv_a * rx + row_lx;
            float ly = inv_b * rx + row_ly;
            if (lx < dx || lx >= dx + dw || ly < dy || ly >= dy + dh) continue;

            float fsx = std::clamp(sx + (lx - dx) * inv_dw * sw - 0.5f, f_min_sx, f_max_sx);
            float fsy = std::clamp(sy + (ly - dy) * inv_dh * sh - 0.5f, f_min_sy, f_max_sy);
            int ix0 = static_cast<int>(std::floor(fsx));
            int iy0 = static_cast<int>(std::floor(fsy));
            int ix1 = std::min(ix0 + 1, max_sx);
            int iy1 = std::min(iy0 + 1, max_sy);
            float fx = fsx - static_cast<float>(ix0);
            float fy = fsy - static_cast<float>(iy0);
            float w00 = (1.0f - fx) * (1.0f - fy);
            float w10 = fx * (1.0f - fy);
            float w01 = (1.0f - fx) * fy;
            float w11 = fx * fy;

            const uint8_t* p00 = src_px.data() + (static_cast<size_t>(iy0) * src.width + static_cast<size_t>(ix0)) * 4;
            const uint8_t* p10 = src_px.data() + (static_cast<size_t>(iy0) * src.width + static_cast<size_t>(ix1)) * 4;
            const uint8_t* p01 = src_px.data() + (static_cast<size_t>(iy1) * src.width + static_cast<size_t>(ix0)) * 4;
            const uint8_t* p11 = src_px.data() + (static_cast<size_t>(iy1) * src.width + static_cast<size_t>(ix1)) * 4;

            float a00 = p00[3] * w00;
            float a10 = p10[3] * w10;
            float a01 = p01[3] * w01;
            float a11 = p11[3] * w11;
            float a_sum = a00 + a10 + a01 + a11;
            if (a_sum <= 0.5f) continue;

            float inv_a_sum = 1.0f / a_sum;
            Color col{
                to_u8((p00[0] * a00 + p10[0] * a10 + p01[0] * a01 + p11[0] * a11) * inv_a_sum),
                to_u8((p00[1] * a00 + p10[1] * a10 + p01[1] * a01 + p11[1] * a11) * inv_a_sum),
                to_u8((p00[2] * a00 + p10[2] * a10 + p01[2] * a01 + p11[2] * a11) * inv_a_sum),
                to_u8(a_sum)
            };
            blend_px_ptr(dst_row, col, 255, ga_u8);
        }
    }
    mark_mutated();
}

void Canvas2D::get_image_data(int x, int y, int w, int h, std::vector<uint8_t>& out_rgba) const {
    if (w <= 0 || h <= 0 || static_cast<int64_t>(w) * h > kMaxPixels) { out_rgba.clear(); return; }
    out_rgba.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0);
    if (!_img || !_img->valid()) return;
    for (int row = 0; row < h; ++row) {
        int64_t sy = static_cast<int64_t>(y) + row;
        if (sy < 0 || sy >= _img->height) continue;
        for (int col = 0; col < w; ++col) {
            int64_t sx = static_cast<int64_t>(x) + col;
            if (sx < 0 || sx >= _img->width) continue;
            const uint8_t* sp = _img->rgba.data() + (static_cast<size_t>(sy) * _img->width + static_cast<size_t>(sx)) * 4u;
            uint8_t* dp = out_rgba.data() + (static_cast<size_t>(row) * w + static_cast<size_t>(col)) * 4u;
            std::memcpy(dp, sp, 4);
        }
    }
}

void Canvas2D::put_image_data(const uint8_t* rgba, int w, int h, int dx, int dy) {
    if (!_img || !_img->valid() || !rgba || w <= 0 || h <= 0) return;
    if (_img.use_count() > 1) {
        _img = std::make_shared<Image>(*_img);
        _img->gl_tex_id = 0;
        _img->gl_tex_version = 0;
    }
    for (int row = 0; row < h; ++row) {
        int64_t ty = static_cast<int64_t>(dy) + row;
        if (ty < 0 || ty >= _img->height) continue;
        for (int col = 0; col < w; ++col) {
            int64_t tx = static_cast<int64_t>(dx) + col;
            if (tx < 0 || tx >= _img->width) continue;
            const uint8_t* sp = rgba + (static_cast<size_t>(row) * w + static_cast<size_t>(col)) * 4u;
            uint8_t* dp = _img->rgba.data() + (static_cast<size_t>(ty) * _img->width + static_cast<size_t>(tx)) * 4u;
            std::memcpy(dp, sp, 4);
        }
    }
    mark_mutated();
}

std::string Canvas2D::to_data_url_png() const {
    if (!_img || !_img->valid()) return "data:image/png;base64,";
    std::vector<uint8_t> png;
    if (!usr::encode_png_rgba(_img->width, _img->height, _img->rgba.data(), png))
        return "data:image/png;base64,";
    return "data:image/png;base64," + base64_encode(png.data(), png.size());
}

} // namespace brwsr
