// LayoutBox tree to viewport-independent layered DisplayList painter
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/paint.h"
#include "core/stack.h"
#include "core/str.h"
#include "core/url.h"
#include "gfx/display_index.h"
#include "gfx/gl_tex_retire.h"
#include "gfx/svg.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>
#ifndef BRWSR_KRNL
#include <mutex>
#endif

namespace brwsr {

namespace {

bool is_flex_or_grid_container(const LayoutBox& box) {
    Display d = box.style.display;
    return d == Display::Flex || d == Display::InlineFlex ||
           d == Display::Grid || d == Display::InlineGrid;
}

bool establishes_stacking_context(const LayoutBox& box, bool is_root, bool parent_flex_or_grid = false) {
    if (is_root) return true;
    const auto& st = box.style;
    if (st.position == Position::Fixed || box.is_sticky) return true;
    // CSS 2.1 §9.9 + CSS Flexbox L1 §5.4 + CSS Grid L1 §5.4:
    // Positioned boxes OR flex/grid items with non-auto z-index establish stacking contexts.
    if (!st.z_index_auto && (st.position != Position::Static || parent_flex_or_grid)) return true;
    // CSS Color 3 / Filter Effects L1-2 / Compositing L1 / Containment L2 / Transforms L1:
    // Note: overflow: hidden/scroll/auto does NOT establish a stacking context (CSS 2.1 §9.9.1).
    if (st.opacity < 1.0f || st.isolate || st.mix_blend_mode != BlendMode::Normal ||
        st.backdrop_blur > 0.0f || st.clip_path.kind != ClipPath::Kind::None ||
        st.filters)
        return true;
    if (st.has_any_transform()) return true;
    return false;
}

struct ClipEntry {
    Rect        rect;
    CornerRadii radii{};
    bool        applies_to_abs = false;
};

bool box_clip_rect(const LayoutBox& box, Rect& out_pb, CornerRadii& out_radii) {
    const auto& st = box.style;
    const bool is_form_clip = (box.node && box.node->is_element() &&
                               (box.node->tag == "input" || box.node->tag == "textarea" || box.node->tag == "select"));
    // CSS Overflow L3 §3.1: `overflow-x: clip` with `overflow-y: visible` (and vice versa)
    // clips ONLY the clipped axis, leaving the visible axis unclipped. Scroll-container values
    // (`hidden`/`scroll`/`auto`) already compute the opposite axis to `auto`/`hidden` in style.cc.
    const bool is_root_or_body = (box.node && box.node->is_element() &&
                                  (box.node->tag == "html" || box.node->tag == "body"));
    const bool fallback_both = (st.overflow_x == Overflow::Visible && st.overflow_y == Overflow::Visible &&
                                st.overflow != Overflow::Visible);
    const bool clip_x = is_form_clip || fallback_both || (st.overflow_x != Overflow::Visible);
    // CSS Overflow L3 §3.2: overflow on <html>/<body> propagates to the viewport rather than
    // clipping document content in document space (e.g. `html { height: 100%; overflow-x: hidden }`).
    const bool clip_y = !is_root_or_body && (is_form_clip || fallback_both || (st.overflow_y != Overflow::Visible));
    if (!clip_x && !clip_y) return false;

    const Rect bb = box.border_box;
    constexpr float kUnclippedMin = -1e6f;
    constexpr float kUnclippedSpan = 2e6f;
    out_pb = {
        clip_x ? (bb.x + st.border_left) : kUnclippedMin,
        clip_y ? (bb.y + st.border_top) : kUnclippedMin,
        clip_x ? std::max(0.0f, bb.w - st.border_left - st.border_right) : kUnclippedSpan,
        clip_y ? std::max(0.0f, bb.h - st.border_top - st.border_bottom) : kUnclippedSpan
    };
    if (clip_x && clip_y) {
        const CornerRadii outer = st.resolve_border_radii(bb.w, bb.h);
        out_radii = {
            std::max(0.0f, outer.tl - std::max(st.border_top, st.border_left)),
            std::max(0.0f, outer.tr - std::max(st.border_top, st.border_right)),
            std::max(0.0f, outer.br - std::max(st.border_bottom, st.border_right)),
            std::max(0.0f, outer.bl - std::max(st.border_bottom, st.border_left)),
        };
    } else {
        out_radii = CornerRadii::zero();
    }
    return true;
}

void accumulate_subtree_bounds(const LayoutBox& box, bool stop_at_positioned,
                               float& x0, float& y0, float& x1, float& y1) {
    if (stack_low()) return;
    const Rect& r = box.border_box;
    if (r.w > 0.0f && r.h > 0.0f) {
        x0 = std::min(x0, r.x);
        y0 = std::min(y0, r.y);
        x1 = std::max(x1, r.x + r.w);
        y1 = std::max(y1, r.y + r.h);
    }
    const bool pfg = is_flex_or_grid_container(box);
    for (const auto& ch : box.children) {
        const auto& cst = ch->style;
        if (cst.visually_hidden || cst.opacity <= 0.0f) continue;
        if (stop_at_positioned && (cst.position != Position::Static || establishes_stacking_context(*ch, false, pfg)))
            continue;
        accumulate_subtree_bounds(*ch, stop_at_positioned, x0, y0, x1, y1);
    }
}

Rect compute_subtree_bounds(const LayoutBox& box, bool stop_at_positioned) {
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    accumulate_subtree_bounds(box, stop_at_positioned, x0, y0, x1, y1);
    if (x1 <= x0 || y1 <= y0) return {0.0f, 0.0f, 0.0f, 0.0f};
    return {x0, y0, x1 - x0, y1 - y0};
}

std::vector<ClipEntry> filter_clips_for(Position pos, const std::vector<ClipEntry>& active) {
    if (active.empty() || pos == Position::Fixed) return {};
    if (pos != Position::Absolute) return active;
    std::vector<ClipEntry> out;
    for (const auto& ce : active) {
        if (ce.applies_to_abs) out.push_back(ce);
    }
    return out;
}

void sort_children_for_paint(const LayoutBox& parent, std::vector<const LayoutBox*>& ordered) {
    ordered.clear();
    ordered.reserve(parent.children.size());
    for (const auto& ch : parent.children) ordered.push_back(ch.get());
    const bool pfg = is_flex_or_grid_container(parent);
    if (pfg) {
        std::stable_sort(ordered.begin(), ordered.end(), [](const LayoutBox* a, const LayoutBox* b) {
            int oa = (a->style.position == Position::Absolute || a->style.position == Position::Fixed) ? 0 : a->style.order;
            int ob = (b->style.position == Position::Absolute || b->style.position == Position::Fixed) ? 0 : b->style.order;
            if (oa != ob) return oa < ob;
            return a->dom_order < b->dom_order;
        });
    } else {
        std::stable_sort(ordered.begin(), ordered.end(), [](const LayoutBox* a, const LayoutBox* b) {
            return a->dom_order < b->dom_order;
        });
    }
}

template <typename Fn>
void for_each_paint_child(const LayoutBox& parent, Fn&& fn) {
    if (!parent.children_need_sort) {
        for (const auto& ch : parent.children) fn(ch.get());
        return;
    }
    std::vector<const LayoutBox*> ordered;
    sort_children_for_paint(parent, ordered);
    for (const LayoutBox* ch : ordered) fn(ch);
}

struct GradCacheKey {
    uint64_t h1 = 0;
    uint64_t h2 = 0;
    uint32_t stop_count = 0;
    uint32_t flags = 0;
    bool operator==(const GradCacheKey& o) const {
        return h1 == o.h1 && h2 == o.h2 && stop_count == o.stop_count && flags == o.flags;
    }
};

struct GradCacheKeyHash {
    size_t operator()(const GradCacheKey& k) const {
        uint64_t x = k.h1 ^ (k.h2 * 0x9E3779B97F4A7C15ULL) ^ (static_cast<uint64_t>(k.stop_count) << 32) ^ k.flags;
        return static_cast<size_t>(x ^ (x >> 32));
    }
};

#ifndef BRWSR_KRNL
std::mutex g_grad_cache_mu;
#endif
std::unordered_map<GradCacheKey, std::shared_ptr<Image>, GradCacheKeyHash> g_grad_cache;

// Decodes a `data:image/svg+xml` URL (both `;base64,` and `;utf8,` / percent-encoded forms).
bool decode_svg_data_url(std::string_view url, std::string& out_xml) {
    if (!ascii_istarts_with(url, "data:")) return false;
    size_t comma = url.find(',');
    if (comma == std::string_view::npos) return false;
    std::string_view meta = url.substr(5, comma - 5);
    std::string_view payload = url.substr(comma + 1);
    if (!ascii_istarts_with(meta, "image/svg+xml")) return false;

    bool is_b64 = false;
    size_t pos = 0;
    while (pos < meta.size()) {
        size_t semi = meta.find(';', pos);
        std::string_view part = trim_view(meta.substr(pos, semi == std::string_view::npos ? meta.size() - pos : semi - pos));
        if (ascii_ieq(part, "base64")) is_b64 = true;
        if (semi == std::string_view::npos) break;
        pos = semi + 1;
    }

    if (is_b64) {
        static constexpr int8_t kDec[128] = {
            -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
            -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
            -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,
            52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
            -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
            15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
            -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
            41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
        };
        out_xml.clear();
        out_xml.reserve((payload.size() * 3u) / 4u + 4u);
        uint32_t acc = 0;
        int bits = 0;
        for (unsigned char ch : payload) {
            if (ch == '=') break;
            if (ch >= 128) continue;
            int8_t v = kDec[ch];
            if (v < 0) continue;
            acc = (acc << 6) | static_cast<uint32_t>(v);
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                out_xml.push_back(static_cast<char>((acc >> bits) & 0xFFu));
            }
        }
        return !out_xml.empty();
    }

    out_xml = Url::percent_decode(payload);
    return !out_xml.empty();
}

struct MaskCacheKey {
    uint64_t url_h1 = 0;
    uint64_t url_h2 = 0;
    uint32_t url_len = 0;
    uint32_t rgba = 0;
    uint16_t w = 0;
    uint16_t h = 0;
    bool operator==(const MaskCacheKey& o) const noexcept {
        return url_h1 == o.url_h1 && url_h2 == o.url_h2 && url_len == o.url_len &&
               rgba == o.rgba && w == o.w && h == o.h;
    }
};

struct MaskCacheKeyHash {
    size_t operator()(const MaskCacheKey& k) const noexcept {
        uint64_t x = k.url_h1 ^ (k.url_h2 * 0x9E3779B97F4A7C15ULL) ^
                     (static_cast<uint64_t>(k.rgba) << 32) ^
                     (static_cast<uint64_t>(k.w) << 16) ^ k.h ^ k.url_len;
        return static_cast<size_t>(x ^ (x >> 32));
    }
};

#ifndef BRWSR_KRNL
std::mutex g_mask_cache_mu;
#endif
std::unordered_map<MaskCacheKey, std::shared_ptr<Image>, MaskCacheKeyHash> g_mask_cache;

// Rasterizes a `data:image/svg+xml` alpha mask and tints it with `fill_color` (cached).
std::shared_ptr<Image> rasterize_svg_mask_tinted_cached(std::string_view mask_url, int rw, int rh, Color fill_color) {
    rw = std::clamp(rw, 1, 512);
    rh = std::clamp(rh, 1, 512);
    MaskCacheKey key;
    key.url_h1 = 14695981039346656037ULL;
    key.url_h2 = 0x243F6A8885A308D3ULL;
    for (unsigned char c : mask_url) {
        key.url_h1 ^= c;
        key.url_h1 *= 1099511628211ULL;
        key.url_h2 ^= static_cast<uint64_t>(c) + 0x9E3779B97F4A7C15ULL + (key.url_h2 << 6) + (key.url_h2 >> 2);
        key.url_h2 *= 0xBF58476D1CE4E5B9ULL;
    }
    key.url_len = static_cast<uint32_t>(mask_url.size());
    key.rgba = (static_cast<uint32_t>(fill_color.r) << 24) |
               (static_cast<uint32_t>(fill_color.g) << 16) |
               (static_cast<uint32_t>(fill_color.b) << 8) |
               static_cast<uint32_t>(fill_color.a);
    key.w = static_cast<uint16_t>(rw);
    key.h = static_cast<uint16_t>(rh);

    {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(g_mask_cache_mu);
#endif
        if (auto it = g_mask_cache.find(key); it != g_mask_cache.end()) {
            return it->second;
        }
    }

    std::string svg_xml;
    if (!decode_svg_data_url(mask_url, svg_xml)) return nullptr;

    auto img = std::make_shared<Image>();
    if (!decode_svg(svg_xml, rw, rh, Color::rgb(255, 255, 255), *img) || !img->valid()) return nullptr;

    const size_t npx = static_cast<size_t>(img->width) * static_cast<size_t>(img->height);
    for (size_t i = 0; i < npx; ++i) {
        uint8_t* p = img->rgba.data() + i * 4u;
        uint32_t ma = p[3];
        if (ma == 0) {
            p[0] = p[1] = p[2] = p[3] = 0;
        } else {
            p[0] = fill_color.r;
            p[1] = fill_color.g;
            p[2] = fill_color.b;
            p[3] = static_cast<uint8_t>((static_cast<uint32_t>(fill_color.a) * ma + 127u) / 255u);
        }
    }

    {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(g_mask_cache_mu);
#endif
        if (g_mask_cache.size() >= 256) {
            for (auto& kv : g_mask_cache) {
                if (kv.second && kv.second.use_count() == 1 && kv.second->gl_tex_id != 0) {
                    retire_gl_texture(kv.second->gl_tex_id);
                    kv.second->gl_tex_id = 0;
                }
            }
            g_mask_cache.clear();
        }
        g_mask_cache.emplace(key, img);
    }
    return img;
}

bool parse_mask_dim(std::string_view tok, float ref_px, float font_px, float& out) {
    tok = trim_view(tok);
    if (tok.empty() || ascii_ieq(tok, "auto")) return false;
    bool is_pct = false, is_em = false, is_rem = false;
    std::string_view num = tok;
    if (num.ends_with("%")) { is_pct = true; num.remove_suffix(1); }
    else if (num.ends_with("px") || num.ends_with("PX")) { num.remove_suffix(2); }
    else if (num.ends_with("rem") || num.ends_with("REM")) { is_rem = true; num.remove_suffix(3); }
    else if (num.ends_with("em") || num.ends_with("EM")) { is_em = true; num.remove_suffix(2); }
    float v = 0.0f;
    if (!parse_float(num, v)) return false;
    if (is_pct) out = ref_px * (v * 0.01f);
    else if (is_em) out = v * font_px;
    else if (is_rem) out = v * 16.0f;
    else out = v;
    return true;
}

const std::string* find_local_mask_prop(const ComputedStyle& st, std::string_view key) {
    if (!st.custom_props) return nullptr;
    const auto* e = st.custom_props->find_local(key);
    return (e && !e->removed && !e->kv.second.empty()) ? &e->kv.second : nullptr;
}

std::shared_ptr<Image> rasterize_gradient_cached(const CssGradient& grad, float box_w, float box_h) {
    const float rad = (grad.angle_deg - 90.0f) * 0.017453292519943295f;
    const float ldx = std::cos(rad), ldy = std::sin(rad);
    float px_ref = 100.0f;
    if (grad.has_px_stops) {
        if (grad.type == CssGradient::Type::Linear)
            px_ref = std::max(1.0f, std::fabs(box_w * ldx) + std::fabs(box_h * ldy));
        else
            px_ref = std::max(1.0f, std::max(box_w, box_h) * 0.5f);
    }

    GradCacheKey key;
    key.h1 = 14695981039346656037ULL;
    key.h2 = 0x243F6A8885A308D3ULL;
    key.stop_count = static_cast<uint32_t>(grad.stops.size());
    key.flags = static_cast<uint32_t>(grad.type) |
                (grad.repeating ? 0x10u : 0u) |
                (grad.has_px_stops ? 0x20u : 0u);
    auto mix_u32 = [&](uint32_t v) {
        key.h1 ^= static_cast<uint64_t>(v);
        key.h1 *= 1099511628211ULL;
        key.h2 ^= static_cast<uint64_t>(v) + 0x9E3779B97F4A7C15ULL + (key.h2 << 6) + (key.h2 >> 2);
        key.h2 *= 0xBF58476D1CE4E5B9ULL;
    };
    mix_u32(key.flags);
    mix_u32(static_cast<uint32_t>(static_cast<int32_t>(std::round(grad.angle_deg * 10.0f))));
    mix_u32(static_cast<uint32_t>(static_cast<int32_t>(std::round(grad.center_x * 1000.0f))));
    mix_u32(static_cast<uint32_t>(static_cast<int32_t>(std::round(grad.center_y * 1000.0f))));
    if (grad.has_px_stops) mix_u32(static_cast<uint32_t>(static_cast<int32_t>(std::round(px_ref))));
    for (size_t i = 0; i < grad.stops.size(); ++i) {
        const auto& stp = grad.stops[i];
        mix_u32(static_cast<uint32_t>(static_cast<int32_t>(std::round(stp.first * 1000.0f))));
        uint32_t rgba = (static_cast<uint32_t>(stp.second.r) << 24) |
                        (static_cast<uint32_t>(stp.second.g) << 16) |
                        (static_cast<uint32_t>(stp.second.b) << 8) |
                        static_cast<uint32_t>(stp.second.a);
        mix_u32(rgba ^ ((i < grad.stop_is_px.size() && grad.stop_is_px[i]) ? 0xA5A5A5A5u : 0u));
    }
    {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(g_grad_cache_mu);
#endif
        if (auto it = g_grad_cache.find(key); it != g_grad_cache.end()) {
            return it->second;
        }
    }

    // Normalize stops to [0..1] fraction (resolving px stops when present)
    std::vector<std::pair<float, Color>> stops;
    stops.reserve(grad.stops.size());
    for (size_t i = 0; i < grad.stops.size(); ++i) {
        float p = grad.stops[i].first;
        if (i < grad.stop_is_px.size() && grad.stop_is_px[i]) p /= px_ref;
        stops.emplace_back(p, grad.stops[i].second);
    }

    auto gimg = std::make_shared<Image>();
    const int gw = (grad.type == CssGradient::Type::Conic || grad.repeating) ? 128 : 64;
    const int gh = gw;
    gimg->width = gw;
    gimg->height = gh;
    gimg->rgba.resize(static_cast<size_t>(gw) * gh * 4);
    const float s0 = stops.front().first;
    const float s1 = stops.back().first;
    const float period = s1 - s0;

    auto sample_stop = [&](float t) -> Color {
        if (grad.repeating && period > 1e-4f) {
            t = s0 + std::fmod(t - s0, period);
            if (t < s0) t += period;
        }
        if (t <= stops.front().first) return stops.front().second;
        if (t >= stops.back().first) return stops.back().second;
        for (size_t i = 0; i + 1 < stops.size(); ++i) {
            if (t >= stops[i].first && t <= stops[i + 1].first) {
                float span = stops[i + 1].first - stops[i].first;
                if (span < 1e-5f) return stops[i + 1].second;
                float f = (t - stops[i].first) / span;
                auto lerp8 = [f](uint8_t a, uint8_t b) {
                    return static_cast<uint8_t>(std::clamp(static_cast<int>(std::round(a + (b - a) * f)), 0, 255));
                };
                return {lerp8(stops[i].second.r, stops[i + 1].second.r),
                        lerp8(stops[i].second.g, stops[i + 1].second.g),
                        lerp8(stops[i].second.b, stops[i + 1].second.b),
                        lerp8(stops[i].second.a, stops[i + 1].second.a)};
            }
        }
        return stops.back().second;
    };

    constexpr float kRadToDeg = 180.0f / 3.14159265358979323846f;
    for (int y = 0; y < gh; ++y) {
        float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(gh);
        float ny = v - 0.5f;
        for (int x = 0; x < gw; ++x) {
            float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(gw);
            float nx = u - 0.5f;
            float t = 0.0f;
            if (grad.type == CssGradient::Type::Radial) {
                t = std::hypot(u - grad.center_x, v - grad.center_y) * 2.0f;
            } else if (grad.type == CssGradient::Type::Conic) {
                float ang = std::atan2(u - grad.center_x, -(v - grad.center_y)) * kRadToDeg;
                float rel = std::fmod(ang - grad.angle_deg, 360.0f);
                if (rel < 0.0f) rel += 360.0f;
                t = rel / 360.0f;
            } else {
                t = (nx * ldx + ny * ldy) + 0.5f;
            }
            Color c = sample_stop(t);
            size_t idx = (static_cast<size_t>(y) * gw + static_cast<size_t>(x)) * 4;
            gimg->rgba[idx + 0] = c.r;
            gimg->rgba[idx + 1] = c.g;
            gimg->rgba[idx + 2] = c.b;
            gimg->rgba[idx + 3] = c.a;
        }
    }
    {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(g_grad_cache_mu);
#endif
        if (g_grad_cache.size() >= 256) {
            for (auto& kv : g_grad_cache) {
                if (kv.second && kv.second.use_count() == 1 && kv.second->gl_tex_id != 0) {
                    retire_gl_texture(kv.second->gl_tex_id);
                    kv.second->gl_tex_id = 0;
                }
            }
            g_grad_cache.clear();
        }
        g_grad_cache.emplace(key, gimg);
    }
    return gimg;
}

std::shared_ptr<GpuGradientParams> build_gpu_gradient_params(const CssGradient& grad,
                                                             float box_w, float box_h,
                                                             CornerRadii radii, float opacity) {
    auto gp = std::make_shared<GpuGradientParams>();
    gp->repeating = grad.repeating;
    gp->radii = radii;
    gp->opacity = opacity;

    const float rad = (grad.angle_deg - 90.0f) * 0.017453292519943295f;
    const float ldx = std::cos(rad), ldy = std::sin(rad);
    float px_ref = 100.0f;

    if (grad.type == CssGradient::Type::Radial) {
        gp->kind = GpuGradientKind::Radial;
        gp->x0 = grad.center_x * box_w;
        gp->y0 = grad.center_y * box_h;
        gp->x1 = std::max(0.5f, box_w * 0.5f);
        gp->y1 = std::max(0.5f, box_h * 0.5f);
        px_ref = std::max(1.0f, std::max(box_w, box_h) * 0.5f);
    } else if (grad.type == CssGradient::Type::Conic) {
        gp->kind = GpuGradientKind::Conic;
        gp->x0 = grad.center_x * box_w;
        gp->y0 = grad.center_y * box_h;
        gp->x1 = grad.angle_deg * 0.017453292519943295f;
        gp->y1 = 0.0f;
        px_ref = std::max(1.0f, std::max(box_w, box_h) * 0.5f);
    } else {
        const float line_len = std::max(1e-3f, std::fabs(box_w * ldx) + std::fabs(box_h * ldy));
        gp->kind = GpuGradientKind::Linear;
        gp->x0 = box_w * 0.5f - ldx * (line_len * 0.5f);
        gp->y0 = box_h * 0.5f - ldy * (line_len * 0.5f);
        gp->x1 = box_w * 0.5f + ldx * (line_len * 0.5f);
        gp->y1 = box_h * 0.5f + ldy * (line_len * 0.5f);
        px_ref = std::max(1.0f, line_len);
    }

    const int n = static_cast<int>(std::min<size_t>(grad.stops.size(), static_cast<size_t>(kMaxGpuGradientStops)));
    gp->stop_count = n;
    for (int i = 0; i < n; ++i) {
        float p = grad.stops[static_cast<size_t>(i)].first;
        if (grad.has_px_stops && static_cast<size_t>(i) < grad.stop_is_px.size() && grad.stop_is_px[static_cast<size_t>(i)]) {
            p /= px_ref;
        }
        gp->stops[i].position = p;
        gp->stops[i].color = grad.stops[static_cast<size_t>(i)].second;
    }
    return gp;
}

bool push_clip_path_if_any(const LayoutBox& box, std::vector<DrawCmd>& out) {
    const auto& st = box.style;
    const auto& cp = st.clip_path;
    if (cp.kind == ClipPath::Kind::None) return false;
    const Rect bb = box.border_box;
    if (bb.empty()) return false;
    auto res_x = [&](const Length& l) { return l.resolve(bb.w, st.font_size, 16.0f, bb.w, bb.h); };
    auto res_y = [&](const Length& l) { return l.resolve(bb.h, st.font_size, 16.0f, bb.w, bb.h); };

    if (cp.kind == ClipPath::Kind::Inset) {
        float t = std::max(0.0f, res_y(cp.inset_t));
        float r = std::max(0.0f, res_x(cp.inset_r));
        float b = std::max(0.0f, res_y(cp.inset_b));
        float l = std::max(0.0f, res_x(cp.inset_l));
        Rect ir{bb.x + l, bb.y + t, std::max(0.0f, bb.w - l - r), std::max(0.0f, bb.h - t - b)};
        float rad = std::max(0.0f, cp.inset_radius.resolve(std::min(ir.w, ir.h), st.font_size, 16.0f, bb.w, bb.h));
        DisplayList::push_clip_into(out, ir, rad);
        return true;
    }
    if (cp.kind == ClipPath::Kind::Circle) {
        float cx = bb.x + res_x(cp.cx);
        float cy = bb.y + res_y(cp.cy);
        float rad = 0.0f;
        if (cp.rx.is_auto()) {
            float dx = cp.farthest_side ? std::max(cx - bb.x, bb.x + bb.w - cx) : std::min(cx - bb.x, bb.x + bb.w - cx);
            float dy = cp.farthest_side ? std::max(cy - bb.y, bb.y + bb.h - cy) : std::min(cy - bb.y, bb.y + bb.h - cy);
            rad = cp.farthest_side ? std::max(dx, dy) : std::min(dx, dy);
        } else {
            float diag = std::hypot(bb.w, bb.h) / std::sqrt(2.0f);
            rad = std::max(0.0f, cp.rx.resolve(diag, st.font_size, 16.0f, bb.w, bb.h));
        }
        auto geo = std::make_shared<ClipGeo>();
        geo->shape = ClipShape::Circle;
        geo->cx = cx; geo->cy = cy; geo->rx = rad; geo->ry = rad;
        DisplayList::push_clip_geo_into(out, {cx - rad, cy - rad, rad * 2.0f, rad * 2.0f}, std::move(geo));
        return true;
    }
    if (cp.kind == ClipPath::Kind::Ellipse) {
        float cx = bb.x + res_x(cp.cx);
        float cy = bb.y + res_y(cp.cy);
        float rx = cp.rx.is_auto()
            ? (cp.farthest_side ? std::max(cx - bb.x, bb.x + bb.w - cx) : std::min(cx - bb.x, bb.x + bb.w - cx))
            : std::max(0.0f, res_x(cp.rx));
        float ry = cp.ry.is_auto()
            ? (cp.farthest_side ? std::max(cy - bb.y, bb.y + bb.h - cy) : std::min(cy - bb.y, bb.y + bb.h - cy))
            : std::max(0.0f, res_y(cp.ry));
        auto geo = std::make_shared<ClipGeo>();
        geo->shape = ClipShape::Ellipse;
        geo->cx = cx; geo->cy = cy; geo->rx = rx; geo->ry = ry;
        DisplayList::push_clip_geo_into(out, {cx - rx, cy - ry, rx * 2.0f, ry * 2.0f}, std::move(geo));
        return true;
    }
    if (cp.kind == ClipPath::Kind::Polygon && cp.points.size() >= 3) {
        auto geo = std::make_shared<ClipGeo>();
        geo->shape = ClipShape::Polygon;
        geo->even_odd = cp.even_odd;
        geo->poly.reserve(cp.points.size());
        float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
        for (const auto& pt : cp.points) {
            float px = bb.x + res_x(pt.first);
            float py = bb.y + res_y(pt.second);
            geo->poly.emplace_back(px, py);
            x0 = std::min(x0, px); y0 = std::min(y0, py);
            x1 = std::max(x1, px); y1 = std::max(y1, py);
        }
        DisplayList::push_clip_geo_into(out, {x0, y0, std::max(0.0f, x1 - x0), std::max(0.0f, y1 - y0)}, std::move(geo));
        return true;
    }
    return false;
}

void paint_box_scrollbars(const LayoutBox& box, std::vector<DrawCmd>& out, float op) {
    const auto& st = box.style;
    if (!st.visible || op <= 0.001f) return;
    if (!box.node || !box.node->is_element()) return;
    const std::string& tag = box.node->tag;
    if (tag == "html" || tag == "body" || tag == "input" || tag == "select") return;
    const Rect bb = box.border_box;
    const float pb_x = bb.x + st.border_left;
    const float pb_y = bb.y + st.border_top;
    const float client_w = std::max(0.0f, bb.w - st.border_left - st.border_right);
    const float client_h = std::max(0.0f, bb.h - st.border_top - st.border_bottom);
    if (client_w < 20.0f || client_h < 20.0f) return;

    const bool ov_v = (box.scroll_h > client_h + 0.5f);
    const bool ov_h = (box.scroll_w > client_w + 0.5f);
    const bool show_v = (st.overflow_y == Overflow::Scroll) || (st.overflow_y == Overflow::Auto && ov_v);
    const bool show_h = (st.overflow_x == Overflow::Scroll) || (st.overflow_x == Overflow::Auto && ov_h);
    if (!show_v && !show_h) return;

    constexpr float kBar = 6.0f;
    constexpr float kPad = 2.0f;
    const Color track_col = Color::rgba(15, 23, 42, 24);
    const Color thumb_col = Color::rgba(71, 85, 105, 136);

    if (show_v) {
        const float track_h = std::max(8.0f, client_h - kPad * 2.0f - (show_h ? (kBar + kPad) : 0.0f));
        const float tx = pb_x + client_w - kBar - kPad;
        const float ty = pb_y + kPad;
        DisplayList::fill_rect_into(out, {tx, ty, kBar, track_h}, track_col, kBar * 0.5f, op);
        if (ov_v && box.scroll_h > 0.0f) {
            const float thumb_h = std::clamp(track_h * (client_h / box.scroll_h), std::min(16.0f, track_h), track_h);
            const float max_sy = std::max(1.0f, box.scroll_h - client_h);
            const float frac = std::clamp(box.scroll_top / max_sy, 0.0f, 1.0f);
            const float thumb_y = ty + (track_h - thumb_h) * frac;
            DisplayList::fill_rect_into(out, {tx, thumb_y, kBar, thumb_h}, thumb_col, kBar * 0.5f, op);
        }
    }
    if (show_h) {
        const float track_w = std::max(8.0f, client_w - kPad * 2.0f - (show_v ? (kBar + kPad) : 0.0f));
        const float tx = pb_x + kPad;
        const float ty = pb_y + client_h - kBar - kPad;
        DisplayList::fill_rect_into(out, {tx, ty, track_w, kBar}, track_col, kBar * 0.5f, op);
        if (ov_h && box.scroll_w > 0.0f) {
            const float thumb_w = std::clamp(track_w * (client_w / box.scroll_w), std::min(16.0f, track_w), track_w);
            const float max_sx = std::max(1.0f, box.scroll_w - client_w);
            const float frac = std::clamp(box.scroll_left / max_sx, 0.0f, 1.0f);
            const float thumb_x = tx + (track_w - thumb_w) * frac;
            DisplayList::fill_rect_into(out, {thumb_x, ty, thumb_w, kBar}, thumb_col, kBar * 0.5f, op);
        }
    }
}

void intersect_clip_rect(bool& has_clip, Rect& clip_rect, const Rect& r) {
    if (!has_clip) {
        has_clip = true;
        clip_rect = r;
    } else {
        float x0 = std::max(clip_rect.x, r.x);
        float y0 = std::max(clip_rect.y, r.y);
        float x1 = std::min(clip_rect.x + clip_rect.w, r.x + r.w);
        float y1 = std::min(clip_rect.y + clip_rect.h, r.y + r.h);
        clip_rect = {x0, y0, std::max(0.0f, x1 - x0), std::max(0.0f, y1 - y0)};
    }
}

void paint_box_self(const LayoutBox& box, std::vector<DrawCmd>& out, float op, bool& pushed_clip) {
    const auto& st = box.style;
    if (op <= 0.001f) return;
    Rect bb = box.border_box;
    Rect cb = box.content_box;

    const CornerRadii radii = st.resolve_border_radii(bb.w, bb.h);

    if (st.visible) {
        // 1. Outset box shadow (below background)
        if (st.shadow.present && !st.shadow.inset && !st.shadow.color.transparent()) {
            Rect sr{bb.x + st.shadow.offset_x - st.shadow.spread,
                    bb.y + st.shadow.offset_y - st.shadow.spread,
                    bb.w + st.shadow.spread * 2.0f,
                    bb.h + st.shadow.spread * 2.0f};
            if (!sr.empty()) {
                auto sh_r = [&](float r) { return (r > 0.0f) ? std::max(0.0f, r + st.shadow.spread) : 0.0f; };
                DrawCmd cmd;
                cmd.op = DrawOp::ShadowRect;
                cmd.rect = sr;
                cmd.color = st.shadow.color;
                cmd.radii = {sh_r(radii.tl), sh_r(radii.tr), sh_r(radii.br), sh_r(radii.bl)};
                cmd.blur = st.shadow.blur;
                cmd.opacity = op;
                out.push_back(std::move(cmd));
            }
        }

        // 2. Background color, CSS gradients, CSS mask-image, & background-image (CSS Backgrounds & Masking L1)
        const std::string* mask_url = find_local_mask_prop(st, "-brwsr-mask-image");
        bool painted_masked_bg = false;
        if (mask_url && !bb.empty() && !st.bg_clip_text &&
            (!st.background.transparent() ||
             (st.bg_gradient.type != CssGradient::Type::None && st.bg_gradient.stops.size() >= 2))) {
            // Resolve mask-size (default: fill box for SVG masks with 100% / contain / cover / explicit sizes)
            float mw = bb.w, mh = bb.h;
            ObjectFit mfit = ObjectFit::Fill;
            bool stretch_box = true;
            if (const std::string* ms = find_local_mask_prop(st, "-brwsr-mask-size")) {
                std::vector<std::string_view> stoks;
                size_t si = 0;
                while (si < ms->size()) {
                    while (si < ms->size() && is_ascii_space((*ms)[si])) ++si;
                    size_t ss = si;
                    while (si < ms->size() && !is_ascii_space((*ms)[si])) ++si;
                    if (si > ss) stoks.emplace_back(ms->data() + ss, si - ss);
                }
                if (!stoks.empty()) {
                    if (ascii_ieq(stoks[0], "contain")) {
                        mfit = ObjectFit::Contain;
                    } else if (ascii_ieq(stoks[0], "cover")) {
                        mfit = ObjectFit::Cover;
                    } else if (!ascii_ieq(stoks[0], "auto")) {
                        float rw = 0.0f, rh = 0.0f;
                        bool hw = parse_mask_dim(stoks[0], bb.w, st.font_size, rw);
                        bool hh = (stoks.size() >= 2) ? parse_mask_dim(stoks[1], bb.h, st.font_size, rh) : false;
                        if (hw && hh) { mw = rw; mh = rh; stretch_box = false; }
                        else if (hw) { mw = rw; mh = (stoks.size() >= 2 && ascii_ieq(stoks[1], "auto")) ? rw : rw; stretch_box = false; }
                    }
                }
            }
            int rw = std::clamp(static_cast<int>(std::lround(mw)), 1, 512);
            int rh = std::clamp(static_cast<int>(std::lround(mh)), 1, 512);
            std::shared_ptr<Image> masked_img;
            if (!st.background.transparent() && st.bg_gradient.type == CssGradient::Type::None) {
                masked_img = rasterize_svg_mask_tinted_cached(*mask_url, rw, rh, st.background);
            } else if (st.bg_gradient.type != CssGradient::Type::None && st.bg_gradient.stops.size() >= 2) {
                auto alpha_mask = rasterize_svg_mask_tinted_cached(*mask_url, rw, rh, Color::rgb(255, 255, 255));
                auto grad_img = rasterize_gradient_cached(st.bg_gradient, mw, mh);
                if (alpha_mask && alpha_mask->valid() && grad_img && grad_img->valid()) {
                    auto combined = std::make_shared<Image>();
                    combined->width = alpha_mask->width;
                    combined->height = alpha_mask->height;
                    combined->rgba.resize(static_cast<size_t>(combined->width) * static_cast<size_t>(combined->height) * 4u);
                    for (int y = 0; y < combined->height; ++y) {
                        int gy = std::clamp(y * grad_img->height / std::max(1, combined->height), 0, grad_img->height - 1);
                        for (int x = 0; x < combined->width; ++x) {
                            int gx = std::clamp(x * grad_img->width / std::max(1, combined->width), 0, grad_img->width - 1);
                            const uint8_t* gp = grad_img->rgba.data() + (static_cast<size_t>(gy) * grad_img->width + gx) * 4u;
                            const uint8_t* mp = alpha_mask->rgba.data() + (static_cast<size_t>(y) * combined->width + x) * 4u;
                            uint8_t* dp = combined->rgba.data() + (static_cast<size_t>(y) * combined->width + x) * 4u;
                            uint32_t ma = mp[3];
                            dp[0] = gp[0];
                            dp[1] = gp[1];
                            dp[2] = gp[2];
                            dp[3] = static_cast<uint8_t>((static_cast<uint32_t>(gp[3]) * ma + 127u) / 255u);
                        }
                    }
                    masked_img = std::move(combined);
                }
            }
            if (masked_img && masked_img->valid() && mw >= 1.0f && mh >= 1.0f) {
                // Resolve mask-position (default 0% 0%)
                float mx = 0.0f, my = 0.0f;
                if (!stretch_box) {
                    if (const std::string* mpos = find_local_mask_prop(st, "-brwsr-mask-position")) {
                        std::vector<std::string_view> ptoks;
                        size_t pi = 0;
                        while (pi < mpos->size()) {
                            while (pi < mpos->size() && is_ascii_space((*mpos)[pi])) ++pi;
                            size_t ps = pi;
                            while (pi < mpos->size() && !is_ascii_space((*mpos)[pi])) ++pi;
                            if (pi > ps) ptoks.emplace_back(mpos->data() + ps, pi - ps);
                        }
                        auto resolve_mpos = [&](std::string_view t, float box_d, float img_d) -> float {
                            if (ascii_ieq(t, "center")) return (box_d - img_d) * 0.5f;
                            if (ascii_ieq(t, "left") || ascii_ieq(t, "top")) return 0.0f;
                            if (ascii_ieq(t, "right") || ascii_ieq(t, "bottom")) return box_d - img_d;
                            if (t.ends_with("%")) {
                                float p = 0.0f;
                                if (parse_float(t.substr(0, t.size() - 1), p)) return (box_d - img_d) * (p * 0.01f);
                            }
                            float v = 0.0f;
                            if (parse_mask_dim(t, box_d, st.font_size, v)) return v;
                            return 0.0f;
                        };
                        if (ptoks.size() == 1) {
                            mx = resolve_mpos(ptoks[0], bb.w, mw);
                            my = (bb.h - mh) * 0.5f;
                        } else if (ptoks.size() >= 2) {
                            mx = resolve_mpos(ptoks[0], bb.w, mw);
                            my = resolve_mpos(ptoks[1], bb.h, mh);
                        }
                    }
                }
                BgRepeat mrep = BgRepeat::Repeat;
                if (const std::string* mr = find_local_mask_prop(st, "-brwsr-mask-repeat")) {
                    if (ascii_ieq(*mr, "no-repeat")) mrep = BgRepeat::NoRepeat;
                    else if (ascii_ieq(*mr, "repeat-x")) mrep = BgRepeat::RepeatX;
                    else if (ascii_ieq(*mr, "repeat-y")) mrep = BgRepeat::RepeatY;
                }
                if (stretch_box || mrep == BgRepeat::NoRepeat || (mw >= bb.w - 0.5f && mh >= bb.h - 0.5f)) {
                    DrawCmd cmd;
                    cmd.op = DrawOp::Image;
                    cmd.rect = {bb.x + mx, bb.y + my, mw, mh};
                    cmd.image = std::move(masked_img);
                    cmd.object_fit = mfit;
                    cmd.opacity = op;
                    cmd.radii = radii;
                    out.push_back(std::move(cmd));
                } else {
                    DisplayList::push_clip_into(out, bb, radii);
                    bool rx = (mrep == BgRepeat::Repeat || mrep == BgRepeat::RepeatX);
                    bool ry = (mrep == BgRepeat::Repeat || mrep == BgRepeat::RepeatY);
                    float sx = rx ? (mx - std::ceil(mx / mw) * mw) : mx;
                    float sy = ry ? (my - std::ceil(my / mh) * mh) : my;
                    DrawCmd cmd;
                    cmd.op = DrawOp::Image;
                    cmd.tile = {bb.x + sx, bb.y + sy, mw, mh};
                    cmd.rect = {rx ? bb.x : cmd.tile.x, ry ? bb.y : cmd.tile.y, rx ? bb.w : mw, ry ? bb.h : mh};
                    cmd.repeat_x = rx;
                    cmd.repeat_y = ry;
                    cmd.image = std::move(masked_img);
                    cmd.opacity = op;
                    out.push_back(std::move(cmd));
                    DisplayList::pop_clip_into(out);
                }
                painted_masked_bg = true;
            }
        }
        if (!painted_masked_bg && !st.bg_clip_text && !st.background.transparent()) {
            DisplayList::fill_rect_into(out, bb, st.background, radii, op);
        }
        if (!painted_masked_bg && !st.bg_clip_text && st.bg_gradient.type != CssGradient::Type::None && st.bg_gradient.stops.size() >= 2 && !bb.empty()) {
            if (st.bg_gradient.stops.size() <= static_cast<size_t>(kMaxGpuGradientStops)) {
                DrawCmd cmd;
                cmd.op = DrawOp::Gradient;
                cmd.rect = bb;
                cmd.radii = radii;
                cmd.opacity = op;
                cmd.gradient = build_gpu_gradient_params(st.bg_gradient, bb.w, bb.h, radii, op);
                out.push_back(std::move(cmd));
            } else {
                DrawCmd cmd;
                cmd.op = DrawOp::Image;
                cmd.rect = bb;
                cmd.image = rasterize_gradient_cached(st.bg_gradient, bb.w, bb.h);
                cmd.object_fit = ObjectFit::Fill;
                cmd.opacity = op;
                cmd.radii = radii;
                out.push_back(std::move(cmd));
            }
        }
        if (!st.bg_clip_text && box.bg_image && box.bg_image->valid() && !bb.empty()) {
            if (st.bg_size == BgSize::Cover || st.bg_size == BgSize::Contain) {
                DrawCmd cmd;
                cmd.op = DrawOp::Image;
                cmd.rect = bb;
                cmd.image = box.bg_image;
                cmd.object_fit = (st.bg_size == BgSize::Cover) ? ObjectFit::Cover : ObjectFit::Contain;
                cmd.opacity = op;
                cmd.radii = radii;
                out.push_back(std::move(cmd));
            } else {
                float iw = static_cast<float>(box.bg_image->width);
                float ih = static_cast<float>(box.bg_image->height);
                if (st.bg_size == BgSize::Explicit) {
                    bool has_w = !st.bg_size_w.is_auto();
                    bool has_h = !st.bg_size_h.is_auto();
                    float rw = has_w ? st.bg_size_w.resolve(bb.w, st.font_size, 16.0f, bb.w, bb.h) : 0.0f;
                    float rh = has_h ? st.bg_size_h.resolve(bb.h, st.font_size, 16.0f, bb.w, bb.h) : 0.0f;
                    if (has_w && has_h) { iw = rw; ih = rh; }
                    else if (has_w && iw > 0.0f) { ih = rw * (ih / iw); iw = rw; }
                    else if (has_h && ih > 0.0f) { iw = rh * (iw / ih); ih = rh; }
                }
                if (iw >= 1.0f && ih >= 1.0f) {
                    auto resolve_pos = [&](const Length& l, float box_d, float img_d) -> float {
                        if (l.unit == Length::Unit::Percent) return (box_d - img_d) * (l.value * 0.01f);
                        return l.resolve(box_d, st.font_size, 16.0f, bb.w, bb.h);
                    };
                    float px = resolve_pos(st.bg_pos_x, bb.w, iw);
                    float py = resolve_pos(st.bg_pos_y, bb.h, ih);

                    DisplayList::push_clip_into(out, bb, radii);
                    if (st.bg_repeat == BgRepeat::NoRepeat) {
                        DrawCmd cmd;
                        cmd.op = DrawOp::Image;
                        cmd.rect = {bb.x + px, bb.y + py, iw, ih};
                        cmd.image = box.bg_image;
                        cmd.opacity = op;
                        cmd.radius = 0.0f;
                        out.push_back(std::move(cmd));
                    } else {
                        bool rx = (st.bg_repeat == BgRepeat::Repeat || st.bg_repeat == BgRepeat::RepeatX);
                        bool ry = (st.bg_repeat == BgRepeat::Repeat || st.bg_repeat == BgRepeat::RepeatY);
                        float sx = rx ? (px - std::ceil(px / iw) * iw) : px;
                        float sy = ry ? (py - std::ceil(py / ih) * ih) : py;
                        DrawCmd cmd;
                        cmd.op = DrawOp::Image;
                        cmd.tile = {bb.x + sx, bb.y + sy, iw, ih};
                        cmd.rect = {rx ? bb.x : cmd.tile.x, ry ? bb.y : cmd.tile.y, rx ? bb.w : iw, ry ? bb.h : ih};
                        cmd.repeat_x = rx;
                        cmd.repeat_y = ry;
                        cmd.image = box.bg_image;
                        cmd.opacity = op;
                        out.push_back(std::move(cmd));
                    }
                    DisplayList::pop_clip_into(out);
                }
            }
        }

        // 2b. Inset box shadow (CSS Backgrounds & Borders L3 §7.1: inside padding box, above background, below borders)
        if (st.shadow.present && st.shadow.inset && !st.shadow.color.transparent()) {
            Rect pb_sh{bb.x + st.border_left,
                       bb.y + st.border_top,
                       std::max(0.0f, bb.w - st.border_left - st.border_right),
                       std::max(0.0f, bb.h - st.border_top - st.border_bottom)};
            if (!pb_sh.empty()) {
                DrawCmd cmd;
                cmd.op = DrawOp::ShadowRect;
                cmd.rect = pb_sh;
                cmd.color = st.shadow.color;
                cmd.radii = {
                    (radii.tl > 0.0f) ? std::max(0.0f, radii.tl - std::max(st.border_top, st.border_left)) : 0.0f,
                    (radii.tr > 0.0f) ? std::max(0.0f, radii.tr - std::max(st.border_top, st.border_right)) : 0.0f,
                    (radii.br > 0.0f) ? std::max(0.0f, radii.br - std::max(st.border_bottom, st.border_right)) : 0.0f,
                    (radii.bl > 0.0f) ? std::max(0.0f, radii.bl - std::max(st.border_bottom, st.border_left)) : 0.0f,
                };
                cmd.blur = st.shadow.blur;
                cmd.shadow_dx = st.shadow.offset_x;
                cmd.shadow_dy = st.shadow.offset_y;
                cmd.shadow_spread = st.shadow.spread;
                cmd.shadow_inset = true;
                cmd.opacity = op;
                out.push_back(std::move(cmd));
            }
        }

        // 3. Borders
        if (st.border_top > 0 || st.border_right > 0 || st.border_bottom > 0 || st.border_left > 0) {
            DrawCmd cmd;
            cmd.op = DrawOp::BorderRect;
            cmd.rect = bb;
            cmd.radii = radii;
            cmd.opacity = op;
            cmd.bt = st.border_top; cmd.br = st.border_right;
            cmd.bb = st.border_bottom; cmd.bl = st.border_left;
            cmd.ct = st.border_top_color; cmd.cr = st.border_right_color;
            cmd.cb = st.border_bottom_color; cmd.cl = st.border_left_color;
            cmd.border_style = st.border_style;
            out.push_back(std::move(cmd));
        }
    }

    // 4. Optional clipping (clip to padding box so children never overwrite borders; preserve inner border-radius)
    Rect pb{};
    CornerRadii clip_radii{};
    pushed_clip = box_clip_rect(box, pb, clip_radii);
    if (pushed_clip) {
        DisplayList::push_clip_into(out, pb, clip_radii);
    }

    // 4b. CSS Multi-column vertical column-rule lines (inside overflow clip, below column content)
    if (st.visible && !box.column_rules.empty() && st.column_rule_style != BorderStyle::None && st.column_rule_width > 0.0f) {
        const Color rc = st.column_rule_color_set ? st.column_rule_color : st.color;
        const float rw = st.column_rule_width;
        if (!rc.transparent()) {
            for (const ColumnRuleLine& rule : box.column_rules) {
                if (rule.h <= 0.0f) continue;
                const Rect rr{rule.x - rw * 0.5f, rule.y, rw, rule.h};
                if (st.column_rule_style == BorderStyle::Solid) {
                    DisplayList::fill_rect_into(out, rr, rc, 0.0f, op);
                } else {
                    DrawCmd cmd;
                    cmd.op = DrawOp::BorderRect;
                    cmd.rect = rr;
                    cmd.opacity = op;
                    cmd.bl = rw;
                    cmd.cl = rc;
                    cmd.border_style = st.column_rule_style;
                    out.push_back(std::move(cmd));
                }
            }
        }
    }

    // 5. Image / inline SVG payload (including deferred below-the-fold SVGs and live iframe/canvas/video media_image)
    std::shared_ptr<Image> draw_img = box.image;
    if (box.node && box.node->is_element() &&
        (box.node->tag == "iframe" || box.node->tag == "canvas" || box.node->tag == "video") &&
        box.node->media_image && box.node->media_image->valid()) {
        draw_img = box.node->media_image;
    }
    if (st.visible && draw_img && draw_img->has_content()) {
        if (box.node && box.node->tag == "canvas" && draw_img == box.node->media_image) draw_img->published = true;
        DrawCmd cmd;
        cmd.op = DrawOp::Image;
        cmd.rect = cb;
        cmd.image = std::move(draw_img);
        cmd.object_fit = st.object_fit;
        cmd.opacity = op;
        cmd.radii = {
            std::max(0.0f, radii.tl - std::max(st.border_top, st.border_left)),
            std::max(0.0f, radii.tr - std::max(st.border_top, st.border_right)),
            std::max(0.0f, radii.br - std::max(st.border_bottom, st.border_right)),
            std::max(0.0f, radii.bl - std::max(st.border_bottom, st.border_left)),
        };
        out.push_back(std::move(cmd));
    }

    // 5b. Native form control indicators (checked checkbox/radio, range slider, select chevron)
    if (st.visible && box.node && box.node->is_element()) {
        if (box.node->tag == "input" && ascii_ieq(box.node->attr("type"), "range") && bb.w >= 4.0f && bb.h >= 4.0f) {
            float rmin = 0.0f, rmax = 100.0f;
            if (box.node->has_attr("min")) parse_float(box.node->attr("min"), rmin);
            if (box.node->has_attr("max")) parse_float(box.node->attr("max"), rmax);
            if (rmax <= rmin) rmax = rmin + 100.0f;
            float rval = (rmin + rmax) * 0.5f;
            std::string cv = box.node->get_control_value();
            if (!cv.empty()) parse_float(cv, rval);
            float frac = std::clamp((rval - rmin) / (rmax - rmin), 0.0f, 1.0f);
            const Color track_col = Color::rgba(148, 163, 184, 160);
            const Color fill_col  = Color::rgb(56, 189, 248);
            const Color thumb_col = Color::white();
            if (bb.w >= bb.h) {
                float th = std::clamp(bb.h * 0.25f, 3.0f, 6.0f);
                float ty = bb.y + (bb.h - th) * 0.5f;
                DisplayList::fill_rect_into(out, {bb.x, ty, bb.w, th}, track_col, th * 0.5f, op);
                if (frac > 0.0f) DisplayList::fill_rect_into(out, {bb.x, ty, bb.w * frac, th}, fill_col, th * 0.5f, op);
                float knob = std::clamp(std::min(bb.h, 14.0f), 8.0f, 16.0f);
                float kx = bb.x + frac * std::max(0.0f, bb.w - knob);
                DisplayList::fill_rect_into(out, {kx, bb.y + (bb.h - knob) * 0.5f, knob, knob}, thumb_col, knob * 0.5f, op);
            } else {
                float tw = std::clamp(bb.w * 0.45f, 3.0f, 6.0f);
                float tx = bb.x + (bb.w - tw) * 0.5f;
                DisplayList::fill_rect_into(out, {tx, bb.y, tw, bb.h}, track_col, tw * 0.5f, op);
                float knob = std::clamp(std::min(bb.w + 4.0f, 14.0f), 8.0f, 16.0f);
                float ky = bb.y + (1.0f - frac) * std::max(0.0f, bb.h - knob);
                DisplayList::fill_rect_into(out, {bb.x + (bb.w - knob) * 0.5f, ky, knob, knob}, thumb_col, knob * 0.5f, op);
            }
        } else if (box.node->tag == "input" && box.node->is_checked()) {
            std::string_view type = box.node->attr("type");
            if (ascii_ieq(type, "radio")) {
                float dot = std::max(4.0f, std::min(bb.w, bb.h) * 0.42f);
                DisplayList::fill_rect_into(out, {bb.x + (bb.w - dot) * 0.5f, bb.y + (bb.h - dot) * 0.5f, dot, dot},
                                            Color::white(), dot * 0.5f, op);
            } else if (ascii_ieq(type, "checkbox")) {
                float cx = bb.x + bb.w * 0.25f;
                float cy = bb.y + bb.h * 0.25f;
                DisplayList::fill_rect_into(out, {cx, cy + bb.h * 0.22f, bb.w * 0.22f, bb.h * 0.24f}, Color::white(), 1.0f, op);
                DisplayList::fill_rect_into(out, {cx + bb.w * 0.18f, cy + bb.h * 0.04f, bb.w * 0.36f, bb.h * 0.42f}, Color::white(), 1.0f, op);
            }
        } else if (box.node->tag == "select" && bb.w > 20.0f) {
            float sx = bb.x + bb.w - 14.0f;
            float sy = bb.y + bb.h * 0.5f - 2.0f;
            DisplayList::fill_rect_into(out, {sx, sy, 8.0f, 1.5f}, Color::rgb(71, 85, 105), 0.5f, op);
            DisplayList::fill_rect_into(out, {sx + 1.5f, sy + 2.0f, 5.0f, 1.5f}, Color::rgb(71, 85, 105), 0.5f, op);
            DisplayList::fill_rect_into(out, {sx + 3.0f, sy + 4.0f, 2.0f, 1.5f}, Color::rgb(71, 85, 105), 0.5f, op);
        }
    }

    // 6. Inline text runs
    for (const auto& run : box.inline_runs) {
        if (!run.visible || run.opacity <= 0.0f || run.font_size <= 0.0f) continue;
        const float rop = op * run.opacity;
        Rect rr = run.rect;
        if (!run.background.transparent()) {
            DisplayList::fill_rect_into(out, rr, run.background, run.border_radii, rop);
        }
        DrawCmd cmd;
        cmd.op = DrawOp::Text;
        cmd.rect = {rr.x + run.pad_x, rr.y + run.pad_y, rr.w - run.pad_x * 2.0f, rr.h - run.pad_y * 2.0f};
        cmd.text = run.text;
        cmd.color = run.color;
        if (st.bg_clip_text && cmd.color.transparent()) {
            if (!st.bg_gradient.stops.empty()) {
                cmd.color = st.bg_gradient.stops[st.bg_gradient.stops.size() / 2].second;
            } else if (!st.background.transparent()) {
                cmd.color = st.background;
            }
        }
        cmd.font_size = run.font_size;
        cmd.font_weight = run.font_weight;
        cmd.font_italic = run.font_italic;
        cmd.font_family = run.font_family;
        cmd.font_families = run.font_families;
        cmd.letter_spacing = run.letter_spacing;
        cmd.underline = run.underline;
        cmd.line_through = run.line_through;
        cmd.opacity = rop;
        out.push_back(std::move(cmd));
    }

    // 7. Focused text input / textarea caret
    if (st.visible && box.has_caret) {
        DisplayList::fill_rect_into(out, box.caret_rect, st.color, 0.0f, op);
    }

    // 8. Built-in <video controls> / <audio controls> overlay bar
    if (st.visible && box.node && box.node->is_element() &&
        (box.node->tag == "video" || box.node->tag == "audio") &&
        box.node->has_attr("controls") && bb.w >= 80.0f && bb.h >= 24.0f) {
        const auto& mui = box.node->media_ui;
        const float bar_h = (box.node->tag == "audio") ? bb.h : std::min(34.0f, bb.h);
        const float bar_y = bb.y + bb.h - bar_h;
        DisplayList::fill_rect_into(out, {bb.x, bar_y, bb.w, bar_h}, Color::rgba(15, 23, 42, 215),
                                    (box.node->tag == "audio") ? radii : CornerRadii::zero(), op);

        // Play / Pause button
        const float btn_y = bar_y + (bar_h - 16.0f) * 0.5f;
        if (mui.playing) {
            DisplayList::fill_rect_into(out, {bb.x + 12.0f, btn_y + 2.0f, 3.5f, 12.0f}, Color::white(), 0.5f, op);
            DisplayList::fill_rect_into(out, {bb.x + 18.5f, btn_y + 2.0f, 3.5f, 12.0f}, Color::white(), 0.5f, op);
        } else {
            DrawCmd pl;
            pl.op = DrawOp::Text;
            pl.rect = {bb.x + 11.0f, btn_y - 1.0f, 18.0f, 18.0f};
            pl.text = ">";
            pl.color = Color::white();
            pl.font_size = 14.0f;
            pl.font_weight = 700;
            pl.opacity = op;
            out.push_back(std::move(pl));
        }

        // Mute / Unmute icon on right
        const float mute_x = bb.x + bb.w - 26.0f;
        DisplayList::fill_rect_into(out, {mute_x, btn_y + 4.0f, 6.0f, 8.0f},
                                    mui.muted ? Color::rgb(248, 113, 113) : Color::rgb(226, 232, 240), 1.0f, op);
        DisplayList::fill_rect_into(out, {mute_x + 7.0f, btn_y + 2.0f, 4.0f, 12.0f},
                                    mui.muted ? Color::rgb(248, 113, 113) : Color::rgb(226, 232, 240), 1.0f, op);

        // Timeline scrub bar
        const float track_x = bb.x + 36.0f;
        const float track_w = std::max(16.0f, bb.w - 72.0f);
        const float track_y = bar_y + bar_h * 0.5f - 2.5f;
        DisplayList::fill_rect_into(out, {track_x, track_y, track_w, 5.0f}, Color::rgb(71, 85, 105), 2.5f, op);
        const float fill_w = track_w * std::clamp(mui.progress, 0.0f, 1.0f);
        if (fill_w > 0.5f) {
            DisplayList::fill_rect_into(out, {track_x, track_y, fill_w, 5.0f}, Color::rgb(56, 189, 248), 2.5f, op);
        }
        DisplayList::fill_rect_into(out, {track_x + fill_w - 4.0f, track_y - 2.5f, 8.0f, 10.0f}, Color::white(), 4.0f, op);
    }
}

using LayerPtr = std::shared_ptr<const LayerParams>;

// Opacity, filters and blending of a stacking context, or null if it has none.
LayerPtr layer_params_for(const ComputedStyle& st) {
    if (st.opacity >= 1.0f && !st.filters && st.mix_blend_mode == BlendMode::Normal) return nullptr;
    auto lp = std::make_shared<LayerParams>();
    lp->opacity = st.opacity;
    lp->blend = st.mix_blend_mode;
    if (st.filters) lp->filters = *st.filters;
    for (FilterOp& f : lp->filters) if (f.current_color) f.color = st.color;
    return lp;
}

// Closes the layer opened at `start`. If its commands do not overlap, a plain opacity is the same
// for each of them alone, which saves the offscreen surface.
void close_layer(std::vector<DrawCmd>& out, size_t start) {
    constexpr size_t kMaxFold = 16; // the overlap test is quadratic
    const size_t n = out.size() - start - 1;
    if (n == 0) { out.pop_back(); return; }
    const LayerParams& lp = *out[start].layer;
    bool fold = n <= kMaxFold && lp.blend == BlendMode::Normal && lp.filters.empty();
    std::vector<Rect> ink;
    for (size_t i = start + 1; fold && i < out.size(); ++i) {
        const Rect r = cmd_ink_bounds(out[i]);
        fold = !r.empty() && out[i].op != DrawOp::BackdropBlur;
        for (const Rect& o : ink) fold = fold && rect_intersect(o, r).empty();
        ink.push_back(r);
    }
    if (!fold) { DisplayList::pop_layer_into(out); return; }
    const float op = lp.opacity;
    out.erase(out.begin() + static_cast<ptrdiff_t>(start));
    for (size_t i = start; i < out.size(); ++i) out[i].opacity *= op;
}

struct ScLayer {
    const LayoutBox* box = nullptr;
    float opacity = 1.0f;
    int   z_index = 0;
    uint32_t paint_order = 0;
    bool  is_sc = false;
    std::vector<ClipEntry> clips;
};

struct ScScratchFrame {
    std::vector<ScLayer>   neg_sc;
    std::vector<ScLayer>   zero_pos;
    std::vector<ScLayer>   pos_sc;
    std::vector<ScLayer>   sticky_sc;
    std::vector<ScLayer>   fixed_sc;
    std::vector<ClipEntry> root_clips;

    void clear() {
        neg_sc.clear();
        zero_pos.clear();
        pos_sc.clear();
        sticky_sc.clear();
        fixed_sc.clear();
        root_clips.clear();
    }
};

struct PaintScratch {
    std::vector<std::unique_ptr<ScScratchFrame>> frames;

    ScScratchFrame& acquire(size_t depth) {
        if (depth >= frames.size()) frames.resize(depth + 1);
        if (!frames[depth]) frames[depth] = std::make_unique<ScScratchFrame>();
        frames[depth]->clear();
        return *frames[depth];
    }
};

void paint_stacking_context(const LayoutBox& box, std::vector<DrawCmd>& target,
                            std::vector<StickyLayer>& sticky_out,
                            std::vector<DrawCmd>& fixed_out, float inherited_opacity,
                            bool in_fixed_layer, bool in_sticky_layer, bool is_root,
                            PaintScratch& scratch, std::vector<LayerPtr>& effects, size_t sc_depth = 0,
                            bool has_clip = false, Rect clip_rect = {});

void collect_sc_layers(const LayoutBox& parent, float inherited_opacity, bool in_fixed_layer,
                       bool in_sticky_layer, bool parent_is_root_sc,
                       std::vector<ClipEntry>& active_clips, uint32_t& visit_seq,
                       std::vector<ScLayer>& neg_sc, std::vector<ScLayer>& zero_pos,
                       std::vector<ScLayer>& pos_sc, std::vector<ScLayer>& sticky_sc,
                       std::vector<ScLayer>& fixed_sc) {
    if (stack_low()) return;
    const bool pfg = is_flex_or_grid_container(parent);
    for_each_paint_child(parent, [&](const LayoutBox* ch) {
        const auto& cst = ch->style;
        if (cst.visually_hidden) return;
        const float op = inherited_opacity * cst.opacity;
        if (op <= 0.0f) return;

        const uint32_t seq = visit_seq++;
        if (!in_fixed_layer && parent_is_root_sc && cst.position == Position::Fixed) {
            int z = cst.z_index_auto ? 0 : cst.z_index;
            if (z < 0) {
                neg_sc.push_back({ch, inherited_opacity, z, seq, true, {}});
            } else {
                fixed_sc.push_back({ch, inherited_opacity, z, seq, true, {}});
            }
            return;
        }
        if (!in_fixed_layer && !in_sticky_layer && ch->is_sticky) {
            sticky_sc.push_back({ch, inherited_opacity, cst.z_index_auto ? 0 : cst.z_index, seq, true,
                                 filter_clips_for(Position::Sticky, active_clips)});
            return;
        }
        if (establishes_stacking_context(*ch, false, pfg)) {
            int z = cst.z_index_auto ? 0 : cst.z_index;
            ScLayer item{ch, inherited_opacity, z, seq, true, filter_clips_for(cst.position, active_clips)};
            if (z < 0) neg_sc.push_back(std::move(item));
            else if (z > 0) pos_sc.push_back(std::move(item));
            else zero_pos.push_back(std::move(item));
            return;
        }
        if (cst.position != Position::Static) {
            zero_pos.push_back({ch, inherited_opacity, 0, seq, false, filter_clips_for(cst.position, active_clips)});
        }

        // Propagate active overflow clips in-place (zero per-node vector copies)
        Rect cpb{};
        CornerRadii cradii{};
        const bool ch_clips = box_clip_rect(*ch, cpb, cradii);
        const bool ch_pos = (cst.position != Position::Static);
        const size_t prev_clip_count = active_clips.size();
        uint64_t cleared_abs_mask = 0;
        std::vector<size_t> cleared_abs_overflow;
        if (ch_pos && prev_clip_count > 0) {
            for (size_t ci = 0; ci < prev_clip_count; ++ci) {
                if (!active_clips[ci].applies_to_abs) {
                    active_clips[ci].applies_to_abs = true;
                    if (ci < 64) cleared_abs_mask |= (uint64_t(1) << ci);
                    else cleared_abs_overflow.push_back(ci);
                }
            }
        }
        if (ch_clips) active_clips.push_back({cpb, cradii, ch_pos});

        collect_sc_layers(*ch, op, in_fixed_layer, in_sticky_layer, parent_is_root_sc,
                          active_clips, visit_seq, neg_sc, zero_pos, pos_sc, sticky_sc, fixed_sc);

        if (ch_clips) active_clips.pop_back();
        if (cleared_abs_mask != 0) {
            for (size_t ci = 0; ci < prev_clip_count && ci < 64; ++ci) {
                if (cleared_abs_mask & (uint64_t(1) << ci)) {
                    active_clips[ci].applies_to_abs = false;
                }
            }
        }
        for (size_t ci : cleared_abs_overflow) {
            active_clips[ci].applies_to_abs = false;
        }
    });
}

void paint_normal_flow_children(const LayoutBox& parent, std::vector<DrawCmd>& out, float inherited_opacity) {
    if (stack_low()) return;
    const bool pfg = is_flex_or_grid_container(parent);
    for_each_paint_child(parent, [&](const LayoutBox* ch) {
        const auto& cst = ch->style;
        if (cst.visually_hidden) return;
        const float op = inherited_opacity * cst.opacity;
        if (op <= 0.0f) return;
        if (cst.position != Position::Static || establishes_stacking_context(*ch, false, pfg)) return;
        bool clip = false;
        paint_box_self(*ch, out, op, clip);
        paint_normal_flow_children(*ch, out, op);
        paint_box_scrollbars(*ch, out, op);
        if (clip) DisplayList::pop_clip_into(out);
    });
}

void paint_stacking_context(const LayoutBox& box, std::vector<DrawCmd>& target,
                            std::vector<StickyLayer>& sticky_out,
                            std::vector<DrawCmd>& fixed_out, float inherited_opacity,
                            bool in_fixed_layer, bool in_sticky_layer, bool is_root,
                            PaintScratch& scratch, std::vector<LayerPtr>& effects, size_t sc_depth,
                            bool has_clip, Rect clip_rect) {
    const auto& st = box.style;
    if (st.visually_hidden || stack_low()) return;
    if (inherited_opacity * st.opacity <= 0.0f) return;
    const float op = inherited_opacity; // the context's own opacity applies to its layer

    const bool enter_fixed = (!in_fixed_layer && is_root && st.position == Position::Fixed);
    std::vector<DrawCmd>& out = enter_fixed ? fixed_out : target;
    const bool now_fixed = in_fixed_layer || enter_fixed;

    float xform_m[6];
    const bool pushed_transform =
        st.compute_transform_matrix(box.border_box.x, box.border_box.y,
                                    box.border_box.w, box.border_box.h, xform_m) &&
        !ComputedStyle::is_pure_translation(xform_m);
    if (pushed_transform) {
        DisplayList::push_transform_into(out, xform_m, box.border_box);
    }

    const bool pushed_clip_path = push_clip_path_if_any(box, out);

    // The backdrop is everything painted so far, so it is blurred before the layer of the box starts.
    if (st.visible && st.backdrop_blur > 0.5f && !box.border_box.empty()) {
        const Rect& bb = box.border_box;
        DrawCmd cmd;
        cmd.op = DrawOp::BackdropBlur;
        cmd.rect = bb;
        cmd.radii = st.resolve_border_radii(bb.w, bb.h);
        cmd.blur = st.backdrop_blur;
        cmd.opacity = op * st.opacity;
        out.push_back(std::move(cmd));
    }

    LayerPtr layer = layer_params_for(st);
    const size_t layer_at = out.size();
    if (layer) out.push_back(DisplayList::push_layer_cmd(layer));

    bool clip = false;
    paint_box_self(box, out, op, clip);

    if (box.children.empty()) {
        paint_box_scrollbars(box, out, op);
        if (clip) DisplayList::pop_clip_into(out);
        if (layer) close_layer(out, layer_at);
        if (pushed_clip_path) DisplayList::pop_clip_into(out);
        if (pushed_transform) DisplayList::pop_transform_into(out);
        return;
    }

    bool child_has_clip = has_clip;
    Rect child_clip = clip_rect;
    Rect self_clip_pb{};
    CornerRadii self_clip_radii{};
    if (clip) {
        if (box_clip_rect(box, self_clip_pb, self_clip_radii)) {
            intersect_clip_rect(child_has_clip, child_clip, self_clip_pb);
        } else {
            self_clip_pb = box.border_box;
            intersect_clip_rect(child_has_clip, child_clip, box.border_box);
        }
    }
    const bool is_fixed_cb = st.has_any_transform() || st.backdrop_blur > 0.0f ||
                             st.filters ||
                             st.isolate;

    ScScratchFrame& sf = scratch.acquire(sc_depth);
    auto& neg_sc     = sf.neg_sc;
    auto& zero_pos   = sf.zero_pos;
    auto& pos_sc     = sf.pos_sc;
    auto& sticky_sc  = sf.sticky_sc;
    auto& fixed_sc   = sf.fixed_sc;
    auto& root_clips = sf.root_clips;
    uint32_t visit_seq = 0;
    collect_sc_layers(box, op, now_fixed, in_sticky_layer, is_root,
                      root_clips, visit_seq, neg_sc, zero_pos, pos_sc, sticky_sc, fixed_sc);

    // CSS 2.1 Appendix E: if a root-level position:fixed layer is overlapped by a non-fixed
    // layer that paints after it (higher z-index, or equal z-index with later paint order),
    // paint it in its true z-order slot rather than hoisting it into fixed_out above that content.
    // Compute subtree bounds lazily only for layers that could actually cover a fixed layer.
    if (!fixed_sc.empty() && (!pos_sc.empty() || !zero_pos.empty())) {
        auto rects_overlap = [](const Rect& a, const Rect& b) {
            return a.w > 0.0f && a.h > 0.0f && b.w > 0.0f && b.h > 0.0f &&
                   a.x < b.x + b.w && a.x + a.w > b.x &&
                   a.y < b.y + b.h && a.y + a.h > b.y;
        };
        std::vector<Rect> fixed_bounds(fixed_sc.size());
        std::vector<uint8_t> fixed_computed(fixed_sc.size(), 0);
        std::vector<Rect> pos_bounds(pos_sc.size());
        std::vector<uint8_t> pos_computed(pos_sc.size(), 0);
        std::vector<Rect> zero_bounds(zero_pos.size());
        std::vector<uint8_t> zero_computed(zero_pos.size(), 0);

        auto get_fixed_bounds = [&](size_t i) -> const Rect& {
            if (!fixed_computed[i]) {
                fixed_bounds[i] = compute_subtree_bounds(*fixed_sc[i].box, false);
                fixed_computed[i] = 1;
            }
            return fixed_bounds[i];
        };
        auto get_pos_bounds = [&](size_t j) -> const Rect& {
            if (!pos_computed[j]) {
                pos_bounds[j] = compute_subtree_bounds(*pos_sc[j].box, !pos_sc[j].is_sc);
                pos_computed[j] = 1;
            }
            return pos_bounds[j];
        };
        auto get_zero_bounds = [&](size_t j) -> const Rect& {
            if (!zero_computed[j]) {
                zero_bounds[j] = compute_subtree_bounds(*zero_pos[j].box, !zero_pos[j].is_sc);
                zero_computed[j] = 1;
            }
            return zero_bounds[j];
        };

        std::vector<bool> demoted(fixed_sc.size(), false);
        bool changed = true;
        while (changed) {
            changed = false;
            for (size_t i = 0; i < fixed_sc.size(); ++i) {
                if (demoted[i]) continue;
                const auto& fsc = fixed_sc[i];
                bool covered = false;
                for (size_t j = 0; j < pos_sc.size(); ++j) {
                    const auto& psc = pos_sc[j];
                    if (psc.z_index > fsc.z_index ||
                        (psc.z_index == fsc.z_index && psc.paint_order > fsc.paint_order)) {
                        const Rect& fr = get_fixed_bounds(i);
                        if (fr.empty()) break;
                        if (rects_overlap(fr, get_pos_bounds(j))) {
                            covered = true;
                            break;
                        }
                    }
                }
                if (!covered && fsc.z_index == 0) {
                    for (size_t j = 0; j < zero_pos.size(); ++j) {
                        const auto& zsc = zero_pos[j];
                        if (zsc.paint_order > fsc.paint_order) {
                            const Rect& fr = get_fixed_bounds(i);
                            if (fr.empty()) break;
                            if (rects_overlap(fr, get_zero_bounds(j))) {
                                covered = true;
                                break;
                            }
                        }
                    }
                }
                if (covered) {
                    demoted[i] = true;
                    changed = true;
                    const Rect fr = get_fixed_bounds(i);
                    if (fsc.z_index == 0) {
                        zero_pos.push_back(fsc);
                        zero_bounds.push_back(fr);
                        zero_computed.push_back(1);
                    } else {
                        pos_sc.push_back(fsc);
                        pos_bounds.push_back(fr);
                        pos_computed.push_back(1);
                    }
                }
            }
        }
        std::vector<ScLayer> kept_fixed;
        kept_fixed.reserve(fixed_sc.size());
        for (size_t i = 0; i < fixed_sc.size(); ++i) {
            if (!demoted[i]) kept_fixed.push_back(std::move(fixed_sc[i]));
        }
        fixed_sc = std::move(kept_fixed);
    }

    auto by_z_and_order = [](const ScLayer& a, const ScLayer& b) {
        if (a.z_index != b.z_index) return a.z_index < b.z_index;
        return a.paint_order < b.paint_order;
    };
    std::stable_sort(neg_sc.begin(), neg_sc.end(), by_z_and_order);
    std::stable_sort(zero_pos.begin(), zero_pos.end(), [](const ScLayer& a, const ScLayer& b) {
        return a.paint_order < b.paint_order;
    });
    std::stable_sort(pos_sc.begin(), pos_sc.end(), by_z_and_order);
    std::stable_sort(sticky_sc.begin(), sticky_sc.end(), by_z_and_order);
    std::stable_sort(fixed_sc.begin(), fixed_sc.end(), by_z_and_order);

    // A stacking context isolates the blending of its descendants from what is below it.
    if (!layer && !is_root) {
        auto blends = [](const std::vector<ScLayer>& v) {
            return std::any_of(v.begin(), v.end(), [](const ScLayer& sc) {
                return sc.is_sc && sc.box->style.mix_blend_mode != BlendMode::Normal;
            });
        };
        if (blends(neg_sc) || blends(zero_pos) || blends(pos_sc)) {
            layer = std::make_shared<LayerParams>();
            out.insert(out.begin() + static_cast<ptrdiff_t>(layer_at), DisplayList::push_layer_cmd(layer));
        }
    }
    if (layer) effects.push_back(layer);

    auto paint_sc_item = [&](const ScLayer& sc) {
        // CSS 2.1 §11.1.1 / CSS Transforms L1: overflow clips only apply to descendants whose
        // containing block chain passes through `box`. Do not clip `position: fixed` descendants
        // (unless `box` establishes a fixed-pos CB) or `position: absolute` descendants of a static box.
        const Position sc_pos = sc.box->style.position;
        const bool bypass_self_clip = clip && !is_fixed_cb &&
            (sc_pos == Position::Fixed || (sc_pos == Position::Absolute && st.position == Position::Static));
        if (bypass_self_clip) DisplayList::pop_clip_into(out);

        bool eff_has_clip = (sc_pos == Position::Fixed && !is_fixed_cb) ? false
                          : (bypass_self_clip ? has_clip : child_has_clip);
        Rect eff_clip = (sc_pos == Position::Fixed && !is_fixed_cb) ? Rect{}
                      : (bypass_self_clip ? clip_rect : child_clip);
        for (const auto& ce : sc.clips) {
            DisplayList::push_clip_into(out, ce.rect, ce.radii);
            intersect_clip_rect(eff_has_clip, eff_clip, ce.rect);
        }
        if (sc.is_sc) {
            paint_stacking_context(*sc.box, out, sticky_out, fixed_out, sc.opacity, now_fixed, in_sticky_layer, false, scratch, effects, sc_depth + 1, eff_has_clip, eff_clip);
        } else {
            const float iop = sc.opacity * sc.box->style.opacity;
            bool iclip = false;
            paint_box_self(*sc.box, out, iop, iclip);
            paint_normal_flow_children(*sc.box, out, iop);
            paint_box_scrollbars(*sc.box, out, iop);
            if (iclip) DisplayList::pop_clip_into(out);
        }
        for (size_t i = 0; i < sc.clips.size(); ++i) DisplayList::pop_clip_into(out);
        if (bypass_self_clip) DisplayList::push_clip_into(out, self_clip_pb, self_clip_radii);
    };

    // CSS 2.1 Appendix E painting order:
    // (1) Negative z-index stacking contexts
    for (const auto& sc : neg_sc) paint_sc_item(sc);
    // (2) Non-positioned normal flow descendants in order-modified document order
    paint_normal_flow_children(box, out, op);
    // (3) Positioned z-index: auto / 0 boxes and z-index: 0 stacking contexts in order-modified document order
    for (const auto& item : zero_pos) paint_sc_item(item);
    // (4) Positive z-index stacking contexts
    for (const auto& sc : pos_sc) paint_sc_item(sc);

    paint_box_scrollbars(box, out, op);
    if (clip) DisplayList::pop_clip_into(out);
    if (layer) close_layer(out, layer_at);
    if (pushed_clip_path) DisplayList::pop_clip_into(out);
    if (pushed_transform) DisplayList::pop_transform_into(out);

    // Content that leaves this list takes the effects of its ancestors along.
    auto paint_routed = [&](const LayoutBox& b, std::vector<DrawCmd>& dst, float opacity, bool fixed, bool sticky,
                            bool with_clip, Rect clip_to) {
        const size_t first = dst.size();
        for (const LayerPtr& e : effects) dst.push_back(DisplayList::push_layer_cmd(e));
        std::vector<LayerPtr> inner = effects;
        paint_stacking_context(b, dst, sticky_out, fixed_out, opacity, fixed, sticky, false, scratch, inner,
                               sc_depth + 1, with_clip, clip_to);
        for (size_t i = effects.size(); i-- > 0;) close_layer(dst, first + i);
    };

    // Sticky layers route into sticky_out (composited & clamped against scroll_y without tile invalidation)
    for (const auto& ssc : sticky_sc) {
        bool eff_has_clip = child_has_clip;
        Rect eff_clip = child_clip;
        for (const auto& ce : ssc.clips) intersect_clip_rect(eff_has_clip, eff_clip, ce.rect);
        if (eff_has_clip && eff_clip.empty()) continue;
        StickyLayer sl;
        sl.orig_y = ssc.box->border_box.y;
        sl.sticky_top = ssc.box->sticky_top;
        sl.min_y = ssc.box->sticky_min_y;
        sl.max_y = ssc.box->sticky_max_y;
        sl.has_clip = eff_has_clip;
        sl.clip_rect = eff_clip;
        paint_routed(*ssc.box, sl.cmds, ssc.opacity, false, true, eff_has_clip, eff_clip);
        if (!sl.cmds.empty()) sticky_out.push_back(std::move(sl));
    }

    // Viewport-anchored fixed layers route into fixed_out (outside scrollable clip)
    for (const auto& fsc : fixed_sc)
        paint_routed(*fsc.box, fixed_out, fsc.opacity, true, in_sticky_layer, false, {});
    if (layer) effects.pop_back();
}

} // namespace

void build_display_list(const LayoutBox* root, DisplayList& out, bool transparent_canvas) {
    out.cmds.clear();
    out.sticky_layers.clear();
    out.fixed_cmds.clear();
    ++out.generation;
    if (!root) {
        out.content_height = 0.0f;
        return;
    }

    Color clear = root->style.background;
    if (clear.transparent()) {
        for (const auto& ch : root->children) {
            if (ch->node && ch->node->tag == "body" && !ch->style.background.transparent()) {
                clear = ch->style.background;
                break;
            }
        }
    }
    if (!transparent_canvas) {
        if (clear.transparent()) {
            clear = Color::white();
        } else if (clear.a < 255) {
            // Top-level canvas backdrop is opaque white (CSS Backgrounds L3 §2.11.2)
            const uint32_t a = clear.a;
            const uint32_t inv = 255u - a;
            clear = Color::rgb(
                static_cast<uint8_t>((static_cast<uint32_t>(clear.r) * a + 255u * inv + 127u) / 255u),
                static_cast<uint8_t>((static_cast<uint32_t>(clear.g) * a + 255u * inv + 127u) / 255u),
                static_cast<uint8_t>((static_cast<uint32_t>(clear.b) * a + 255u * inv + 127u) / 255u));
        }
    }
    out.clear_color = clear;
    out.content_height = std::max(root->border_box.h, root->scroll_h);

    PaintScratch scratch;
    std::vector<LayerPtr> effects;
    paint_stacking_context(*root, out.cmds, out.sticky_layers, out.fixed_cmds, 1.0f, false, false, true, scratch, effects, 0);
}

} // namespace brwsr
