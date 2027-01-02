// Dependency-free SVG 1.1/2 vector path & shape rasterizer
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/svg.h"
#include "core/memory_profile.h"
#include "core/stack.h"
#include "core/str.h"
#include "core/url.h"
#include "core/text.h"
#include "css/css.h"
#include "css/style.h"
#include "gfx/display_index.h"
#include "gfx/glyph_outline.h"
#include "gfx/image_sampler.h"
#include "gfx/layer_ops.h"
#include "gfx/paint.h"
#include "gfx/path_raster.h"
#include "gfx/pixel_ops.h"
#include "gfx/svg_file.h"
#include "gfx/svg_filter.h"
#include "gfx/clip_shape.h"
#include "html/parser.h"

#include <algorithm>
#include <cmath>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace brwsr {

namespace {

constexpr float kSvgPi = 3.14159265358979323846f;

using Mat2D = Affine;

struct GradientStop {
    float offset = 0.0f;
    Color color = Color::black();
};

struct ResolvedGradient {
    enum class Type : uint8_t { Linear, Radial };
    enum class Spread : uint8_t { Pad, Reflect, Repeat };
    Type type = Type::Linear;
    Spread spread = Spread::Pad;
    Mat2D px_to_grad;
    float x1 = 0.0f, y1 = 0.0f, dx = 1.0f, dy = 0.0f, inv_len2 = 1.0f;
    bool linear_degenerate = false;
    float cx = 0.5f, cy = 0.5f, r = 0.5f, fx = 0.5f, fy = 0.5f;
    float ex = 0.0f, ey = 0.0f, radial_A = 0.25f;
    bool radial_degenerate = false;
    std::vector<GradientStop> stops;

    Color sample(float px, float py) const {
        if (stops.empty()) return Color::clear();
        if (stops.size() == 1) return stops[0].color;
        auto [gx, gy] = px_to_grad.apply(px, py);
        float t = 0.0f;
        if (type == Type::Linear) {
            if (linear_degenerate) return stops.back().color;
            t = ((gx - x1) * dx + (gy - y1) * dy) * inv_len2;
        } else {
            if (radial_degenerate) return stops.back().color;
            float rx_ = gx - fx;
            float ry_ = gy - fy;
            float d_dot_e = rx_ * ex + ry_ * ey;
            float d2 = rx_ * rx_ + ry_ * ry_;
            float disc = std::max(0.0f, d_dot_e * d_dot_e + radial_A * d2);
            t = (-d_dot_e + std::sqrt(disc)) / radial_A;
        }

        if (spread == Spread::Pad) {
            t = std::clamp(t, 0.0f, 1.0f);
        } else if (spread == Spread::Repeat) {
            t = t - std::floor(t);
        } else {
            float f = std::fmod(std::fabs(t), 2.0f);
            t = (f > 1.0f) ? (2.0f - f) : f;
        }

        if (t <= stops.front().offset) return stops.front().color;
        if (t >= stops.back().offset) return stops.back().color;
        for (size_t i = 0; i + 1 < stops.size(); ++i) {
            if (t >= stops[i].offset && t <= stops[i + 1].offset) {
                float span = stops[i + 1].offset - stops[i].offset;
                if (span < 1e-6f) return stops[i + 1].color;
                float f = (t - stops[i].offset) / span;
                const Color& c0 = stops[i].color;
                const Color& c1 = stops[i + 1].color;
                float a0 = static_cast<float>(c0.a);
                float a1 = static_cast<float>(c1.a);
                float a = a0 + (a1 - a0) * f;
                if (a < 0.5f) return Color::clear();
                if (c0.a == c1.a) {
                    return {
                        clamp_u8(static_cast<float>(c0.r) + (static_cast<float>(c1.r) - static_cast<float>(c0.r)) * f),
                        clamp_u8(static_cast<float>(c0.g) + (static_cast<float>(c1.g) - static_cast<float>(c0.g)) * f),
                        clamp_u8(static_cast<float>(c0.b) + (static_cast<float>(c1.b) - static_cast<float>(c0.b)) * f),
                        clamp_u8(a)
                    };
                }
                float w0 = a0 * (1.0f - f);
                float w1 = a1 * f;
                float inv_a = 1.0f / a;
                return {
                    clamp_u8((static_cast<float>(c0.r) * w0 + static_cast<float>(c1.r) * w1) * inv_a),
                    clamp_u8((static_cast<float>(c0.g) * w0 + static_cast<float>(c1.g) * w1) * inv_a),
                    clamp_u8((static_cast<float>(c0.b) * w0 + static_cast<float>(c1.b) * w1) * inv_a),
                    clamp_u8(a)
                };
            }
        }
        return stops.back().color;
    }
};

// pointer-events (SVG 2, 15.6)
enum class PointerEvents : uint8_t { VisiblePainted, VisibleFill, VisibleStroke, Visible, Painted, Fill, Stroke, All, BoundingBox, None };
constexpr std::pair<std::string_view, PointerEvents> kPointerEvents[] = {
    {"auto", PointerEvents::VisiblePainted}, {"visiblePainted", PointerEvents::VisiblePainted}, {"visibleFill", PointerEvents::VisibleFill},
    {"visibleStroke", PointerEvents::VisibleStroke}, {"visible", PointerEvents::Visible}, {"painted", PointerEvents::Painted},
    {"fill", PointerEvents::Fill}, {"stroke", PointerEvents::Stroke}, {"all", PointerEvents::All}, {"bounding-box", PointerEvents::BoundingBox},
    {"none", PointerEvents::None}, {"initial", PointerEvents::VisiblePainted}};

struct SvgStyle {
    Color current_color = Color::black();
    Color fill = Color::black();
    const Node* fill_grad = nullptr;
    bool  has_fill = true;
    bool  fill_is_current = false;
    float fill_opacity = 1.0f;
    bool  evenodd = false;
    bool  clip = false, clip_evenodd = false; // in a <clipPath>: only the shapes count, not their paint
    Color stroke = Color::clear();
    const Node* stroke_grad = nullptr;
    bool  has_stroke = false;
    bool  stroke_is_current = false;
    float stroke_w = 1.0f;
    float stroke_opacity = 1.0f;
    StrokeStyle line{1.0f, LineCap::Butt, LineJoin::Miter, 4.0f, {}, 0.0f}; // the width is stroke_w
    float opacity = 1.0f;
    bool  visible = true;
    PointerEvents pointer = PointerEvents::VisiblePainted;
    const Node* markers[3] = {}; // start, mid, end
    SvgFont font;
    std::string anchor, baseline; // text-anchor and dominant-baseline
    std::shared_ptr<const CustomPropMap> vars;
};

// Effects of one element, which are not inherited.
struct FilterStep {
    std::string id;  // of a <filter>, or
    FilterList  ops; // functions, in user units
};

struct SvgEffects {
    bool  display_none = false;
    bool  open = false; // overflow
    float opacity = 1.0f;
    std::string clip_path, mask; // IDs
    std::vector<FilterStep> filters;
    std::shared_ptr<const ClipPath> clip_shape;
    bool clipped() const { return clip_shape || !clip_path.empty(); }
    MaskMode mask_mode = MaskMode::MatchSource;
    FillStyleRef mask_fill; // of other than one <mask>
};

// Effects that a call of render_svg_rec leaves to its caller, from the outermost to the innermost.
enum : uint8_t { kClipDone = 1, kMaskDone = 2, kOpacityDone = 4, kFilterDone = 8, kAllDone = 15 };

bool is_transform_property(std::string_view p) {
    return p == "transform" || p == "translate" || p == "rotate" || p == "scale" || p == "transform-origin" || p == "transform-box" || p == "-webkit-transform" || p == "-webkit-transform-origin";
}

bool has_transforms(std::string_view css) {
    return css.find("transform") != css.npos || css.find("translate") != css.npos || css.find("rotate") != css.npos || css.find("scale") != css.npos;
}

// Whether this value of `filter` may draw outside of the shapes
bool may_spread(std::string_view value) {
    const std::string low = ascii_lower(value);
    for (const char* f : {"url(", "blur(", "drop-shadow(", "var("}) if (low.find(f) != low.npos) return true;
    return false;
}
bool filters_spread(std::string_view css) { return css.find("filter") != css.npos && may_spread(css); }

struct SvgContext {
    const Node* svg_root = nullptr;
    const Node* doc_root = nullptr;
    FontEngine* fonts = nullptr;
    std::shared_ptr<const CustomPropMap> vars; // of the root
    float vb_w = 24.0f;
    float vb_h = 24.0f;
    size_t elements = 0;              // of the tree itself
    size_t bbox_visits = 0;
    int64_t repeated = 0;             // work for what references draw once more, about a microsecond each
    std::vector<Stylesheet> sheets;
    bool has_box = false;             // the root is an element of a page
    const SvgValues* values = nullptr; // which has these
    bool spreads = false;             // a filter or marker may draw outside the shapes
    std::vector<const Node*> active;  // elements whose references are being followed
    std::unordered_map<const Node*, std::shared_ptr<Image>> images; // decoded <image> elements
    std::unordered_map<std::string, std::shared_ptr<Image>> data_images; // and those of masks, by their data: URL
    bool css_transforms = false;      // rules of the picture itself have some
    const Node* bare = nullptr;       // whose own transform is left out
    Mat2D content;                    // from the units of the root to its content box, in a picture of content_w x content_h
    float content_w = 0.0f, content_h = 0.0f;
    int64_t canvas_px = 0;            // size of the picture
    int64_t live_px = 0;              // offscreen buffers that exist now
    int64_t layer_px = 0;             // cost of all offscreen buffers so far, in pixels
    std::unordered_map<std::string, const Node*, StringViewHash, StringViewEq> id_map;

    void index_tree(const Node* n, bool collect_styles) {
        if (!n || stack_low()) return;
        if (n->is_element()) {
            ++elements;
            std::string_view id = n->id_attr();
            if (!id.empty() && id_map.find(id) == id_map.end()) {
                id_map.emplace(std::string(id), n);
            }
            spreads = spreads || n->tag == "filter" || n->tag == "marker" || may_spread(n->attr("filter")) || filters_spread(n->attr("style"));
            if (n->svg_css) for (const auto& [name, value] : *n->svg_css) spreads = spreads || (name == "filter" && may_spread(value));
            css_transforms = css_transforms || has_transforms(n->attr("style"));
            if (collect_styles && n->tag == "style") {
                std::string css = n->text_content();
                css_transforms = css_transforms || has_transforms(css);
                spreads = spreads || filters_spread(css);
                if (!css.empty()) sheets.push_back(parse_css(css));
            }
        }
        for (const auto& ch : n->children) index_tree(ch.get(), collect_styles);
    }

    // References to references multiply without end. The bound counts work, so that the picture is always the same.
    bool may_repeat(const Node* n) {
        if (repeated > 500000 + canvas_px / 2) return false;
        repeated += 1 + static_cast<int64_t>((n->attr("d").size() + n->attr("points").size()) / 64);
        return true;
    }
    void add_repeated_area(float w, float h) {
        if (w > 0.0f && h > 0.0f) repeated += static_cast<int64_t>(w * h / 512.0f);
    }

    const Node* find_by_id(std::string_view id) {
        if (id.empty()) return nullptr;
        if (auto it = id_map.find(id); it != id_map.end()) return it->second;
        // O(1) document-level ID lookup via Document::_id_map instead of O(N_DOM) re-indexing per <svg>.
        if (svg_root && svg_root->owner_doc) {
            return svg_root->owner_doc->get_element_by_id(id);
        }
        if (doc_root && doc_root != svg_root) {
            // Detached synthetic subtree without owner_doc: lazily index once
            index_tree(doc_root, false);
            doc_root = svg_root;
            if (auto it = id_map.find(id); it != id_map.end()) return it->second;
        }
        return nullptr;
    }
};

// A reference from `site` to `n` that is being followed. Fails if it leads back into `n`.
class ActiveRef {
public:
    ActiveRef(SvgContext& ctx, const Node* n, const Node* site) : _ctx(ctx) {
        int64_t steps = 0;
        auto outside = [&](const Node* p) {
            for (; p && p != n; p = p->parent) ++steps;
            return p == nullptr;
        };
        ok = outside(site) && std::all_of(ctx.active.begin(), ctx.active.end(), outside);
        ctx.repeated += steps / 256;
        if (ok) ctx.active.push_back(site);
    }
    ~ActiveRef() { if (ok) _ctx.active.pop_back(); }
    ActiveRef(const ActiveRef&) = delete;
    ActiveRef& operator=(const ActiveRef&) = delete;
    bool ok = false;

private:
    SvgContext& _ctx;
};

// Accounts for an offscreen buffer. Beyond the budget, effects and what they apply to are not drawn, because
// a few elements that refer to each other could otherwise need any amount of memory and time.
class LayerScope {
public:
    LayerScope(SvgContext& ctx, int w, int h, int cost = 1) : _ctx(ctx), _px(static_cast<int64_t>(w) * h) {
        ctx.layer_px += _px * cost;
        const int64_t live = std::max<int64_t>(active_memory_profile().image_cache_bytes, 128 << 20) / 4;
        ok = ctx.live_px + _px <= live && ctx.layer_px <= std::max(kMaxPixels, 256 * ctx.canvas_px);
        if (!ok) return;
        ctx.live_px += _px;
    }
    ~LayerScope() {
        if (!ok) return;
        _ctx.live_px -= _px;
    }
    LayerScope(const LayerScope&) = delete;
    LayerScope& operator=(const LayerScope&) = delete;
    bool ok = false;

private:
    static constexpr int64_t kMaxPixels = 1024ll << 20;
    SvgContext& _ctx;
    const int64_t _px;
};

// One tile of a <pattern>, rendered for the scale at which it is used.
struct PatternTile {
    std::vector<uint8_t> rgba;
    int w = 0, h = 0;
    Mat2D px_to_tile;
    bool premul = false, repeat = true;
};

void blend_px(uint8_t* dst, Color c, uint8_t sa) {
    if (sa == 0) return;
    if (sa == 255 && dst[3] == 255) {
        dst[0] = c.r; dst[1] = c.g; dst[2] = c.b; dst[3] = 255;
        return;
    }
    uint32_t a = sa, da = dst[3];
    uint32_t out_a = a + ((da * (255u - a) + 127u) / 255u);
    if (out_a == 0) return;
    uint32_t inv = 255u - a;
    dst[0] = static_cast<uint8_t>((c.r * a * 255u + dst[0] * da * inv + out_a * 127u) / (out_a * 255u));
    dst[1] = static_cast<uint8_t>((c.g * a * 255u + dst[1] * da * inv + out_a * 127u) / (out_a * 255u));
    dst[2] = static_cast<uint8_t>((c.b * a * 255u + dst[2] * da * inv + out_a * 127u) / (out_a * 255u));
    dst[3] = static_cast<uint8_t>(std::min(255u, out_a));
}

void composite_layer_rect(uint8_t* dst_rgba, int dst_w, int dst_h,
                          int off_x, int off_y,
                          const uint8_t* src_rgba, int src_w, int src_h,
                          float opacity, const uint8_t* mask_rgba = nullptr) {
    float eff = std::clamp(opacity, 0.0f, 1.0f);
    if (eff <= 0.001f || src_w <= 0 || src_h <= 0) return;
    const uint32_t op_u8 = clamp_u8(eff * 255.0f);
    if (op_u8 == 0) return;
    const int y0 = std::max(0, -off_y);
    const int y1 = std::min(src_h, dst_h - off_y);
    const int x0 = std::max(0, -off_x);
    const int x1 = std::min(src_w, dst_w - off_x);
    for (int sy = y0; sy < y1; ++sy) {
        const size_t src_row_off = static_cast<size_t>(sy) * static_cast<size_t>(src_w);
        const size_t dst_row_off = static_cast<size_t>(off_y + sy) * static_cast<size_t>(dst_w) + static_cast<size_t>(off_x);
        for (int sx = x0; sx < x1; ++sx) {
            const size_t si = src_row_off + static_cast<size_t>(sx);
            uint32_t sa = src_rgba[si * 4u + 3u];
            if (sa == 0) continue;
            if (mask_rgba) {
                uint32_t ma = mask_rgba[si * 4u + 3u];
                if (ma == 0) continue;
                sa = (sa * ma + 127u) / 255u;
            }
            if (op_u8 < 255u) {
                sa = (sa * op_u8 + 127u) / 255u;
            }
            if (sa == 0) continue;
            uint8_t* dst = dst_rgba + (dst_row_off + static_cast<size_t>(sx)) * 4u;
            uint32_t da = dst[3];
            uint32_t inv_sa = 255u - sa;
            uint32_t oa = sa + (da * inv_sa + 127u) / 255u;
            if (oa == 0) continue;
            for (int c = 0; c < 3; ++c) {
                uint32_t pm = src_rgba[si * 4u + static_cast<size_t>(c)] * sa + (dst[c] * da * inv_sa + 127u) / 255u;
                dst[c] = static_cast<uint8_t>(std::min<uint32_t>(255u, (pm + oa / 2u) / oa));
            }
            dst[3] = static_cast<uint8_t>(std::min<uint32_t>(255u, oa));
        }
    }
}

void raster_polys(uint8_t* rgba, int w, int h,
                  const std::vector<Subpath>& polys,
                  Color color, float opacity, bool evenodd,
                  const ResolvedGradient* grad = nullptr, const PatternTile* tile = nullptr) {
    const float eff_op = std::clamp(opacity, 0.0f, 1.0f);
    const uint32_t base_a = clamp_u8((grad || tile ? 255.0f : static_cast<float>(color.a)) * eff_op);
    if (base_a == 0) return;
    ImageSampler sampler;
    std::vector<uint8_t> row;
    if (tile) {
        sampler = ImageSampler(tile->rgba.data(), tile->w, tile->h, tile->premul);
        const auto edge = tile->repeat ? ImageSampler::Edge::Repeat : ImageSampler::Edge::Clamp;
        sampler.set_edges(edge, edge);
    }
    fill_path(polys, evenodd, {0, 0, w, h}, [&](int y, int x0, int x1, const uint8_t* cov) {
        uint8_t* px = rgba + (static_cast<size_t>(y) * w + static_cast<size_t>(x0)) * 4u;
        if (tile) {
            const Mat2D& t = tile->px_to_tile;
            const double cx = x0 + 0.5, cy = y + 0.5;
            row.resize(static_cast<size_t>(x1 - x0) * 4u);
            sampler.row(t.a * cx + t.c * cy + t.e, t.b * cx + t.d * cy + t.f, t.a, t.b, x1 - x0, row.data());
        }
        for (int x = x0; x < x1; ++x, px += 4) {
            const uint32_t c = cov[x - x0];
            if (!c) continue;
            if (tile) {
                const uint8_t* p = row.data() + static_cast<size_t>(x - x0) * 4u;
                const uint32_t a = p[3];
                if (!a) continue;
                auto straight = [a](uint32_t v) { return static_cast<uint8_t>(std::min(255u, (v * 255u + a / 2u) / a)); };
                blend_px(px, {straight(p[0]), straight(p[1]), straight(p[2]), p[3]}, div255_round(div255_round(a * base_a) * c));
                continue;
            }
            if (grad) {
                const Color gc = grad->sample(static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f);
                blend_px(px, gc, div255_round(div255_round(gc.a * base_a) * c));
            } else {
                blend_px(px, color, div255_round(base_a * c));
            }
        }
    });
}

Mat2D parse_transform(std::string_view s) {
    Mat2D m;
    size_t i = 0, n = s.size();
    while (i < n) {
        while (i < n && (is_ascii_space(s[i]) || s[i] == ',')) ++i;
        size_t ns = i;
        while (i < n && is_ascii_alpha(s[i])) ++i;
        std::string_view fn = s.substr(ns, i - ns);
        while (i < n && is_ascii_space(s[i])) ++i;
        if (i >= n || s[i] != '(') break;
        ++i;
        size_t close = s.find(')', i);
        if (close == std::string_view::npos) break;
        std::string_view body = s.substr(i, close - i);
        i = close + 1;

        float v[6]{};
        int cnt = 0;
        size_t p = 0;
        while (p < body.size() && cnt < 6) {
            while (p < body.size() && (is_ascii_space(body[p]) || body[p] == ',')) ++p;
            size_t st = p;
            while (p < body.size() && !is_ascii_space(body[p]) && body[p] != ',') ++p;
            if (p > st && parse_float(body.substr(st, p - st), v[cnt])) ++cnt;
        }
        Mat2D t;
        if (ascii_ieq(fn, "translate") && cnt >= 1) {
            t.e = v[0]; t.f = (cnt >= 2) ? v[1] : 0.0f;
        } else if (ascii_ieq(fn, "scale") && cnt >= 1) {
            t.a = v[0]; t.d = (cnt >= 2) ? v[1] : v[0];
        } else if (ascii_ieq(fn, "rotate") && cnt >= 1) {
            float rad = v[0] * kSvgPi / 180.0f;
            float co = std::cos(rad), si = std::sin(rad);
            if (cnt >= 3) {
                Mat2D t1{1, 0, 0, 1, v[1], v[2]}, r{co, si, -si, co, 0, 0}, t2{1, 0, 0, 1, -v[1], -v[2]};
                t = t1.mul(r).mul(t2);
            } else {
                t = {co, si, -si, co, 0, 0};
            }
        } else if (ascii_ieq(fn, "skewX") && cnt >= 1) {
            t.c = std::tan(v[0] * kSvgPi / 180.0f);
        } else if (ascii_ieq(fn, "skewY") && cnt >= 1) {
            t.b = std::tan(v[0] * kSvgPi / 180.0f);
        } else if (ascii_ieq(fn, "matrix") && cnt == 6) {
            t = {v[0], v[1], v[2], v[3], v[4], v[5]};
        }
        m = m.mul(t);
    }
    return m;
}

bool parse_viewbox(std::string_view vb, float& x, float& y, float& w, float& h) {
    float vals[4]{};
    int cnt = 0;
    size_t p = 0;
    while (p < vb.size() && cnt < 4) {
        while (p < vb.size() && (is_ascii_space(vb[p]) || vb[p] == ',')) ++p;
        size_t s = p;
        while (p < vb.size() && !is_ascii_space(vb[p]) && vb[p] != ',') ++p;
        if (p > s && parse_float(vb.substr(s, p - s), vals[cnt])) ++cnt;
    }
    if (cnt == 4 && vals[2] > 0.0f && vals[3] > 0.0f) {
        x = vals[0]; y = vals[1]; w = vals[2]; h = vals[3];
        return true;
    }
    return false;
}

// `em` is the size of the font, that of the initial one where no style is known
bool parse_svg_px_length(std::string_view raw, float& out, float em = 16.0f) {
    raw = trim_view(raw);
    if (raw.empty() || raw.back() == '%') return false;
    float v = 0.0f;
    if (!parse_float(raw, v)) return false;

    size_t u = 0;
    while (u < raw.size() && (is_ascii_digit(raw[u]) || raw[u] == '.' || raw[u] == '-' || raw[u] == '+')) ++u;
    if (u + 1 < raw.size() && (raw[u] == 'e' || raw[u] == 'E') && (is_ascii_digit(raw[u + 1]) || raw[u + 1] == '-' || raw[u + 1] == '+'))
        for (u += 2; u < raw.size() && is_ascii_digit(raw[u]);) ++u;
    std::string_view unit = trim_view(raw.substr(u));
    if (unit.empty() || ascii_ieq(unit, "px")) { out = v; return true; }
    if (ascii_ieq(unit, "in")) { out = v * 96.0f; return true; }
    if (ascii_ieq(unit, "cm")) { out = v * (96.0f / 2.54f); return true; }
    if (ascii_ieq(unit, "mm")) { out = v * (96.0f / 25.4f); return true; }
    if (ascii_ieq(unit, "pt")) { out = v * (96.0f / 72.0f); return true; }
    if (ascii_ieq(unit, "pc")) { out = v * 16.0f; return true; }
    if (ascii_ieq(unit, "q"))  { out = v * (96.0f / 101.6f); return true; }
    if (ascii_ieq(unit, "em")) { out = v * em; return true; }
    if (ascii_ieq(unit, "rem")) { out = v * 16.0f; return true; }
    if (ascii_ieq(unit, "ex") || ascii_ieq(unit, "ch")) { out = v * em * 0.5f; return true; }
    return false;
}

std::string_view extract_ref_id(std::string_view raw) {
    raw = trim_view(raw);
    if (raw.size() >= 2 && ((raw.front() == '"' && raw.back() == '"') ||
                            (raw.front() == '\'' && raw.back() == '\''))) {
        raw = trim_view(raw.substr(1, raw.size() - 2));
    }
    if (!raw.empty() && raw.front() == '#') return raw.substr(1);
    return {};
}

std::string_view extract_url_or_ref_id(std::string_view raw) {
    raw = trim_view(raw);
    if (ascii_istarts_with(raw, "url(")) {
        size_t close = raw.find(')');
        if (close != std::string_view::npos) {
            return extract_ref_id(raw.substr(4, close - 4));
        }
        return {};
    }
    return extract_ref_id(raw);
}

bool parse_grad_coord(std::string_view raw, bool user_space, float vb_ref, float& out) {
    raw = trim_view(raw);
    if (raw.empty()) return false;
    bool pct = (raw.back() == '%');
    if (pct) raw = trim_view(raw.substr(0, raw.size() - 1));
    float v = 0.0f;
    if (!parse_float(raw, v)) return false;
    if (pct) {
        out = user_space ? (v * 0.01f * vb_ref) : (v * 0.01f);
    } else {
        out = v;
    }
    return true;
}

void collect_gradient_stops(const Node* grad, Color current_color, SvgContext& ctx,
                            std::vector<GradientStop>& out) {
    float prev_off = 0.0f;
    for (const auto& ch : grad->children) {
        if (!ch->is_element() || ch->tag != "stop") continue;
        float off = prev_off;
        if (ch->has_attr("offset")) {
            std::string_view ov = trim_view(ch->attr("offset"));
            if (!ov.empty()) {
                bool pct = (ov.back() == '%');
                float v = 0.0f;
                if (parse_float(pct ? ov.substr(0, ov.size() - 1) : ov, v)) {
                    off = std::clamp(pct ? (v * 0.01f) : v, 0.0f, 1.0f);
                }
            }
        }
        off = std::max(prev_off, off);
        prev_off = off;

        Color sc = Color::black();
        float so = 1.0f;
        std::string resolved;
        auto check_kv = [&](std::string_view k, std::string_view v) {
            if (contains_var(v)) {
                resolved.clear();
                if (!replace_vars(v, ctx.vars.get(), resolved)) return;
                v = resolved;
            }
            v = trim_view(v);
            if (ascii_ieq(k, "stop-color")) {
                parse_css_color_with_current(v, current_color, sc);
            } else if (ascii_ieq(k, "stop-opacity")) {
                float o = 1.0f;
                if (parse_float(v, o)) so = std::clamp(o, 0.0f, 1.0f);
            }
        };
        for (const auto& kv : ch->attrs) {
            if (!ascii_ieq(kv.first, "style")) check_kv(kv.first, kv.second);
        }
        if (ch->svg_css) {
            for (const auto& kv : *ch->svg_css) check_kv(kv.first, kv.second);
            sc.a = clamp_u8(static_cast<float>(sc.a) * so);
            out.push_back({off, sc});
            continue;
        }
        for (const auto& sheet : ctx.sheets) {
            for (const auto& rule : sheet.rules) {
                bool matched = false;
                for (const auto& sel : rule.selectors) {
                    if (matches_selector(ch.get(), sel)) { matched = true; break; }
                }
                if (!matched) continue;
                for (const auto& d : rule.declarations) check_kv(d.property, d.value);
            }
        }
        if (ch->has_attr("style")) {
            for (const auto& d : parse_inline_style(ch->attr("style"))) check_kv(d.property, d.value);
        }
        sc.a = clamp_u8(static_cast<float>(sc.a) * so);
        out.push_back({off, sc});
    }
}

// The gradient and those it refers to, each once
std::vector<const Node*> gradient_chain(const Node* g, SvgContext& ctx) {
    std::vector<const Node*> chain;
    while (g && (g->tag == "lineargradient" || g->tag == "radialgradient") && std::find(chain.begin(), chain.end(), g) == chain.end()) {
        chain.push_back(g);
        g = ctx.find_by_id(extract_ref_id(g->has_attr("href") ? g->attr("href") : g->attr("xlink:href")));
    }
    return chain;
}

bool resolve_gradient(const Node* grad_node, const Mat2D& elem_xf,
                      float bx0, float by0, float bx1, float by1,
                      Color current_color, SvgContext& ctx, ResolvedGradient& out) {
    if (!grad_node) return false;
    const std::vector<const Node*> chain = gradient_chain(grad_node, ctx);

    auto find_attr = [&](std::string_view name, std::string_view& val) -> bool {
        for (const Node* g : chain) {
            if (g->has_attr(name)) {
                val = g->attr(name);
                return true;
            }
        }
        return false;
    };

    out = ResolvedGradient{};
    out.type = (grad_node->tag == "radialgradient") ? ResolvedGradient::Type::Radial
                                                    : ResolvedGradient::Type::Linear;

    for (const Node* g : chain) {
        collect_gradient_stops(g, current_color, ctx, out.stops);
        if (!out.stops.empty()) break;
    }
    if (out.stops.empty()) return false;

    bool user_space = false;
    std::string_view v;
    if (find_attr("gradientunits", v) && ascii_ieq(trim_view(v), "userSpaceOnUse")) {
        user_space = true;
    }
    if (find_attr("spreadmethod", v)) {
        v = trim_view(v);
        if (ascii_ieq(v, "reflect")) out.spread = ResolvedGradient::Spread::Reflect;
        else if (ascii_ieq(v, "repeat")) out.spread = ResolvedGradient::Spread::Repeat;
        else out.spread = ResolvedGradient::Spread::Pad;
    }
    Mat2D grad_xf;
    if (find_attr("gradienttransform", v)) {
        grad_xf = parse_transform(v);
    }

    Mat2D g2p;
    if (user_space) {
        g2p = elem_xf.mul(grad_xf);
    } else {
        float bw = bx1 - bx0;
        float bh = by1 - by0;
        if (bw < 1e-5f) bw = 1.0f;
        if (bh < 1e-5f) bh = 1.0f;
        Mat2D bbox_xf{bw, 0.0f, 0.0f, bh, bx0, by0};
        g2p = elem_xf.mul(bbox_xf).mul(grad_xf);
    }
    if (!g2p.invert(out.px_to_grad)) return false;

    if (out.type == ResolvedGradient::Type::Linear) {
        float x1 = 0.0f, y1 = 0.0f;
        float x2 = user_space ? ctx.vb_w : 1.0f;
        float y2 = 0.0f;
        if (find_attr("x1", v)) parse_grad_coord(v, user_space, ctx.vb_w, x1);
        if (find_attr("y1", v)) parse_grad_coord(v, user_space, ctx.vb_h, y1);
        if (find_attr("x2", v)) parse_grad_coord(v, user_space, ctx.vb_w, x2);
        if (find_attr("y2", v)) parse_grad_coord(v, user_space, ctx.vb_h, y2);
        out.x1 = x1;
        out.y1 = y1;
        out.dx = x2 - x1;
        out.dy = y2 - y1;
        float len2 = out.dx * out.dx + out.dy * out.dy;
        if (len2 < 1e-12f) {
            out.linear_degenerate = true;
        } else {
            out.inv_len2 = 1.0f / len2;
        }
    } else {
        float vb_diag = std::hypot(ctx.vb_w, ctx.vb_h) * 0.70710678f;
        float cx = user_space ? (ctx.vb_w * 0.5f) : 0.5f;
        float cy = user_space ? (ctx.vb_h * 0.5f) : 0.5f;
        float r  = user_space ? (vb_diag * 0.5f) : 0.5f;
        if (find_attr("cx", v)) parse_grad_coord(v, user_space, ctx.vb_w, cx);
        if (find_attr("cy", v)) parse_grad_coord(v, user_space, ctx.vb_h, cy);
        if (find_attr("r", v)) parse_grad_coord(v, user_space, vb_diag, r);
        float fx = cx, fy = cy;
        if (find_attr("fx", v)) parse_grad_coord(v, user_space, ctx.vb_w, fx);
        if (find_attr("fy", v)) parse_grad_coord(v, user_space, ctx.vb_h, fy);
        out.cx = cx; out.cy = cy; out.r = r;
        if (r <= 1e-6f) {
            out.radial_degenerate = true;
        } else {
            float dfx = fx - cx, dfy = fy - cy;
            float dist = std::hypot(dfx, dfy);
            if (dist >= r * 0.999f && dist > 1e-9f) {
                float s = (r * 0.999f) / dist;
                fx = cx + dfx * s;
                fy = cy + dfy * s;
            }
            out.fx = fx;
            out.fy = fy;
            out.ex = cx - fx;
            out.ey = cy - fy;
            out.radial_A = std::max(1e-9f, r * r - (out.ex * out.ex + out.ey * out.ey));
        }
    }
    return true;
}

bool resolve_gradient_color(const Node* grad, Color current_color, SvgContext& ctx, Color& out) {
    std::vector<GradientStop> stops;
    for (const Node* g : gradient_chain(grad, ctx)) {
        collect_gradient_stops(g, current_color, ctx, stops);
        if (stops.empty()) continue;
        out = stops[stops.size() / 2].color;
        return true;
    }
    return false;
}

bool parse_svg_paint(std::string_view val, Color current_color, SvgContext& ctx,
                     Color& out, const Node*& grad_out, bool& enabled, bool& is_current) {
    val = trim_view(val);
    if (val.empty() || ascii_ieq(val, "inherit")) return false;
    if (ascii_ieq(val, "none")) {
        grad_out = nullptr;
        enabled = false;
        is_current = false;
        return true;
    }
    if (ascii_ieq(val, "currentColor")) {
        out = current_color;
        grad_out = nullptr;
        enabled = true;
        is_current = true;
        return true;
    }
    if (ascii_istarts_with(val, "url(")) {
        size_t close = val.find(')');
        if (close != std::string_view::npos) {
            std::string_view inside = val.substr(4, close - 4);
            std::string_view rid = extract_ref_id(inside);
            if (!rid.empty()) {
                if (const Node* ref = ctx.find_by_id(rid)) {
                    if (ref->tag == "lineargradient" || ref->tag == "radialgradient" || ref->tag == "pattern") {
                        Color gc = current_color;
                        resolve_gradient_color(ref, current_color, ctx, gc);
                        out = gc;
                        grad_out = ref;
                        enabled = true;
                        is_current = false;
                        return true;
                    }
                }
            }
            std::string_view rest = trim_view(val.substr(close + 1));
            Color c;
            if (!rest.empty() && parse_css_color_with_current(rest, current_color, c)) {
                out = c;
                grad_out = nullptr;
                enabled = true;
                is_current = false;
                return true;
            }
        }
        out = current_color;
        grad_out = nullptr;
        enabled = true;
        is_current = true;
        return true;
    }
    Color c;
    if (parse_css_color_with_current(val, current_color, c)) {
        out = c;
        grad_out = nullptr;
        enabled = true;
        is_current = false;
        return true;
    }
    return false;
}

void parse_dasharray(std::string_view v, std::vector<float>& out) {
    v = trim_view(v);
    if (v.empty() || ascii_ieq(v, "inherit")) return;
    if (ascii_ieq(v, "none")) {
        out.clear();
        return;
    }
    std::vector<float> vals;
    size_t p = 0, n = v.size();
    while (p < n) {
        while (p < n && (is_ascii_space(v[p]) || v[p] == ',')) ++p;
        size_t s = p;
        while (p < n && !is_ascii_space(v[p]) && v[p] != ',') ++p;
        if (p > s) {
            float f = 0.0f;
            if (!parse_float(v.substr(s, p - s), f) || f < 0.0f) return;
            vals.push_back(f);
        }
    }
    if (vals.empty()) return;
    out = std::move(vals);
}

struct SvgRule {
    int tier;
    uint32_t spec;
    uint32_t order;
    std::string_view prop;
    std::string_view val;
};

// The declarations for an element in cascade order:
// 0: presentation attributes, 1: <style> normal, 2: inline normal,
// 3: <style> !important, 4: inline !important, 5: animations.
// The page's rules are in this order already and come with `style`.
std::vector<SvgRule> svg_rules(const Node* node, const SvgContext& ctx, std::vector<Declaration>& inline_decls) {
    std::vector<SvgRule> entries;
    uint32_t seq = 0;
    auto add = [&](int tier, const std::pair<std::string, std::string>& kv) {
        if (ascii_ieq(kv.first, "style")) return;
        // The box of the <svg> has these
        if (node == ctx.svg_root && ctx.has_box && is_svg_box_property(kv.first)) return;
        entries.push_back({tier, 0, seq++, kv.first, kv.second});
    };
    if (node == ctx.svg_root && ctx.values) for (const auto& v : ctx.values->list) entries.push_back({-1, 0, seq++, v.first, v.second});
    // The rules of a page come with the attributes, apart from transform-origin, where numbers are lengths
    for (const auto& kv : node->attrs) if (!node->svg_css || kv.first == "transform-origin") add(0, kv);
    if (node->svg_css) for (const auto& kv : *node->svg_css) add(1, kv);
    if (!node->svg_css) for (const auto& sheet : ctx.sheets) {
        for (const auto& rule : sheet.rules) {
            uint32_t best_spec = 0;
            bool matched = false;
            for (const auto& sel : rule.selectors) {
                if (matches_selector(node, sel)) {
                    uint32_t sp = sel.specificity.packed();
                    if (!matched || sp > best_spec) best_spec = sp;
                    matched = true;
                }
            }
            if (!matched) continue;
            for (const auto& d : rule.declarations) {
                entries.push_back({d.important ? 3 : 1, best_spec, rule.order, d.property, d.value});
            }
        }
    }
    if (node->svg_shown) for (const auto& kv : *node->svg_shown) add(5, kv);

    if (!node->svg_css && node->has_attr("style")) {
        inline_decls = parse_inline_style(node->attr("style"));
        uint32_t iseq = 0;
        for (const auto& d : inline_decls) {
            entries.push_back({d.important ? 4 : 2, 0, iseq++, d.property, d.value});
        }
    }

    std::stable_sort(entries.begin(), entries.end(), [](const SvgRule& a, const SvgRule& b) {
        if (a.tier != b.tier) return a.tier < b.tier;
        if (a.spec != b.spec) return a.spec < b.spec;
        return a.order < b.order;
    });
    return entries;
}

// CSS Masking 1, 5.1: what a <clipPath> can be made of
bool clips(const Node& n) {
    for (const char* tag : {"path", "rect", "circle", "ellipse", "polygon", "polyline", "line", "text", "use"}) if (n.tag == tag) return true;
    return false;
}

// A shape of clip-path in user units, none for a reference and what is not valid
std::shared_ptr<const ClipPath> parse_clip_shape(std::string_view value, const SvgStyle& st, const SvgContext& ctx) {
    const Declaration d{"clip-path", std::string(value), false, PropId::ClipPath};
    ComputedStyle own;
    own.font_size = st.font.size;
    apply_declarations(own, nullptr, {&d}, 16.0f, MediaEnv{ctx.vb_w, ctx.vb_h});
    const ClipPath& clip = *own.clip_path;
    return clip.kind == ClipPath::Kind::None || clip.kind == ClipPath::Kind::Url ? nullptr : std::make_shared<const ClipPath>(clip);
}

// The layers of the mask of an element, none for a single <mask>
FillStyleRef parse_mask_fill(const std::vector<SvgRule>& entries, const SvgStyle& st, const SvgContext& ctx) {
    std::deque<Declaration> decls;
    std::vector<const Declaration*> list;
    for (const SvgRule& e : entries) {
        if (!ascii_istarts_with(e.prop, "mask") && !ascii_istarts_with(e.prop, "-webkit-mask")) continue;
        const std::string name = ascii_lower(e.prop);
        decls.push_back({name, std::string(e.val), false, lookup_prop_id(name)});
        list.push_back(&decls.back());
    }
    ComputedStyle own;
    own.font_size = st.font.size;
    own.color = st.current_color;
    apply_declarations(own, nullptr, list, 16.0f, MediaEnv{ctx.vb_w, ctx.vb_h});
    if (!own.mask || std::all_of(own.mask->images.begin(), own.mask->images.end(), [](const FillImage& i) { return i.none(); })) return {};
    return own.mask->images.size() > 1 || own.mask->images[0].element.empty() ? own.mask : FillStyleRef{};
}

// The functions and references of `filter`; those of an <svg> with a box are drawn with the box.
void parse_filters(std::string_view value, const SvgStyle& st, const SvgContext& ctx, bool boxed, std::vector<FilterStep>& out) {
    if (boxed) { out.clear(); return; }
    std::vector<FilterStep> steps;
    std::string functions;
    const auto flush = [&] {
        FilterStep step;
        if (trim_view(functions).empty()) return true;
        if (!parse_css_filter(functions, st.font.size, ctx.vb_w, ctx.vb_h, step.ops)) return false;
        for (FilterOp& op : step.ops) if (op.current_color) op.color = st.current_color;
        functions.clear();
        if (!step.ops.empty()) steps.push_back(std::move(step));
        return true;
    };
    while (!(value = trim_view(value)).empty()) {
        size_t end = 0;
        char quote = 0;
        for (int depth = 0; end < value.size(); ++end) {
            const char c = value[end];
            if (quote) quote = c == quote ? '\0' : quote;
            else if (c == '"' || c == '\'') quote = c;
            else if (c == '(') ++depth;
            else if (c == ')' && --depth <= 0) break;
        }
        const std::string_view part = value.substr(0, end + 1);
        value.remove_prefix(part.size());
        if (!ascii_istarts_with(part, "url(")) { functions.append(part).append(" "); continue; }
        if (!flush()) return;
        steps.push_back({std::string(extract_url_or_ref_id(part)), {}});
    }
    if (!flush()) return;
    out = std::move(steps);
}

// `fx` gets the effects of `node` alone, `st` is inherited.
void apply_svg_style(const Node* node, SvgStyle& st, SvgContext& ctx, SvgEffects& fx) {
    fx = {};
    std::vector<Declaration> inline_decls;
    std::vector<SvgRule> entries = svg_rules(node, ctx, inline_decls);

    std::shared_ptr<CustomPropMap> own_vars;
    std::deque<std::string> resolved;
    auto resolve = [&](std::string_view& v) {
        if (!contains_var(v)) return true;
        std::string& to = resolved.emplace_back();
        if (!replace_vars(v, st.vars.get(), to)) return false;
        v = to;
        return true;
    };
    for (SvgRule& e : entries) {
        if (!e.prop.starts_with("--") || e.tier == 0 || !resolve(e.val)) continue;
        if (!own_vars) {
            own_vars = std::make_shared<CustomPropMap>();
            own_vars->parent = st.vars;
        }
        own_vars->set_local(e.prop, trim_view(e.val));
    }
    if (own_vars) st.vars = std::move(own_vars);
    entries.erase(std::remove_if(entries.begin(), entries.end(), [&](SvgRule& e) { return e.prop.starts_with("--") || !resolve(e.val); }), entries.end());

    // Pass 1: resolve `color` first so `currentColor` on the same element sees it.
    for (const auto& e : entries) {
        if (!ascii_ieq(e.prop, "color")) continue;
        std::string_view v = trim_view(e.val);
        if (ascii_ieq(v, "inherit") || ascii_ieq(v, "currentColor")) continue;
        Color c;
        if (parse_css_color_with_current(v, st.current_color, c)) {
            st.current_color = c;
            if (st.fill_is_current) st.fill = c;
            if (st.stroke_is_current) st.stroke = c;
        }
    }

    bool layered_mask = false;
    // Pass 2: apply remaining paint, stroke, opacity, visibility, clip-path, and rule properties.
    for (const auto& e : entries) {
        std::string_view k = e.prop;
        std::string_view v = trim_view(e.val);
        if (ascii_istarts_with(k, "-webkit-mask")) k.remove_prefix(8);
        if (ascii_ieq(k, "fill")) {
            parse_svg_paint(v, st.current_color, ctx, st.fill, st.fill_grad, st.has_fill, st.fill_is_current);
        } else if (ascii_ieq(k, "stroke")) {
            parse_svg_paint(v, st.current_color, ctx, st.stroke, st.stroke_grad, st.has_stroke, st.stroke_is_current);
        } else if (ascii_ieq(k, "stroke-width")) {
            float sw = st.stroke_w;
            if (!ascii_ieq(v, "inherit") && parse_float(v, sw)) st.stroke_w = std::max(0.0f, sw);
        } else if (ascii_ieq(k, "fill-rule")) {
            if (ascii_ieq(v, "evenodd")) st.evenodd = true;
            else if (ascii_ieq(v, "nonzero")) st.evenodd = false;
        } else if (ascii_ieq(k, "clip-rule")) {
            if (ascii_ieq(v, "evenodd")) st.clip_evenodd = true;
            else if (ascii_ieq(v, "nonzero")) st.clip_evenodd = false;
        } else if (ascii_ieq(k, "opacity")) {
            float o = 1.0f;
            if (!ascii_ieq(v, "inherit") && parse_float(v, o)) fx.opacity = std::clamp(o, 0.0f, 1.0f);
        } else if (ascii_ieq(k, "fill-opacity")) {
            float o = 1.0f;
            if (!ascii_ieq(v, "inherit") && parse_float(v, o)) st.fill_opacity = std::clamp(o, 0.0f, 1.0f);
        } else if (ascii_ieq(k, "stroke-opacity")) {
            float o = 1.0f;
            if (!ascii_ieq(v, "inherit") && parse_float(v, o)) st.stroke_opacity = std::clamp(o, 0.0f, 1.0f);
        } else if (ascii_ieq(k, "stroke-linecap")) {
            if (ascii_ieq(v, "round")) st.line.cap = LineCap::Round;
            else if (ascii_ieq(v, "square")) st.line.cap = LineCap::Square;
            else if (ascii_ieq(v, "butt")) st.line.cap = LineCap::Butt;
        } else if (ascii_ieq(k, "stroke-linejoin")) {
            if (ascii_ieq(v, "round")) st.line.join = LineJoin::Round;
            else if (ascii_ieq(v, "bevel")) st.line.join = LineJoin::Bevel;
            else if (ascii_ieq(v, "miter")) st.line.join = LineJoin::Miter;
        } else if (ascii_ieq(k, "stroke-miterlimit")) {
            float lim = 0.0f;
            if (parse_float(v, lim) && lim >= 1.0f) st.line.miter_limit = lim;
        } else if (ascii_ieq(k, "stroke-dasharray")) {
            parse_dasharray(v, st.line.dash);
        } else if (ascii_ieq(k, "stroke-dashoffset")) {
            float d = 0.0f;
            if (!ascii_ieq(v, "inherit") && parse_float(v, d)) st.line.dash_offset = d;
        } else if (ascii_ieq(k, "clip-path")) {
            fx.clip_path = extract_url_or_ref_id(v);
            fx.clip_shape = fx.clip_path.empty() ? parse_clip_shape(v, st, ctx) : nullptr;
        } else if (ascii_ieq(k, "mask") || ascii_ieq(k, "mask-image")) {
            fx.mask = extract_url_or_ref_id(v);
            layered_mask = layered_mask || v.find(',') != v.npos || (fx.mask.empty() && v.find('(') != v.npos);
            if (k.size() == 4) fx.mask_mode = MaskMode::MatchSource;
        } else if (ascii_ieq(k, "mask-mode")) {
            fx.mask_mode = ascii_ieq(v, "alpha") ? MaskMode::Alpha : ascii_ieq(v, "luminance") ? MaskMode::Luminance : MaskMode::MatchSource;
        } else if (ascii_ieq(k, "filter")) {
            parse_filters(v, st, ctx, node == ctx.svg_root && ctx.has_box, fx.filters);
        } else if (ascii_istarts_with(k, "marker") && !ascii_ieq(v, "inherit")) {
            const Node* mk = ctx.find_by_id(extract_url_or_ref_id(v));
            if (mk && mk->tag != "marker") mk = nullptr;
            const std::string_view which = k.substr(6);
            if (which.empty() || ascii_ieq(which, "-start")) st.markers[0] = mk;
            if (which.empty() || ascii_ieq(which, "-mid")) st.markers[1] = mk;
            if (which.empty() || ascii_ieq(which, "-end")) st.markers[2] = mk;
        } else if (ascii_ieq(k, "overflow")) {
            fx.open = ascii_istarts_with(v, "visible") || ascii_istarts_with(v, "auto");
        } else if (ascii_ieq(k, "display")) {
            fx.display_none = ascii_ieq(v, "none");
        } else if (ascii_ieq(k, "visibility")) {
            if (ascii_ieq(v, "hidden") || ascii_ieq(v, "collapse")) st.visible = false;
            else if (ascii_ieq(v, "visible")) st.visible = true;
        } else if (ascii_ieq(k, "pointer-events")) {
            for (const auto& [name, value] : kPointerEvents) if (ascii_ieq(v, name)) st.pointer = value;
        } else if ((ascii_ieq(k, "text-anchor") || ascii_ieq(k, "dominant-baseline") || ascii_ieq(k, "alignment-baseline")) && !ascii_ieq(v, "inherit")) {
            (ascii_ieq(k, "text-anchor") ? st.anchor : st.baseline) = ascii_lower(v);
        }
    }
    if (layered_mask && !st.clip && (fx.mask_fill = parse_mask_fill(entries, st, ctx))) fx.mask.clear();
    if (st.clip) {
        st.fill = Color::white();
        st.fill_grad = nullptr;
        st.has_fill = true;
        st.fill_is_current = st.has_stroke = false;
        st.fill_opacity = fx.opacity = 1.0f;
        st.evenodd = st.clip_evenodd;
        for (auto& marker : st.markers) marker = nullptr;
        fx.mask.clear();
        fx.mask_fill = {};
        fx.filters.clear();
    }
    if (node->svg_font) {
        st.font = *node->svg_font;
        return;
    }
    // A file of its own has no computed styles
    std::vector<Declaration> fonts;
    for (const auto& e : entries) {
        const PropId id = lookup_prop_id(e.prop);
        if (id != PropId::Font && id != PropId::FontFamily && id != PropId::FontSize && id != PropId::FontWeight && id != PropId::FontStyle && id != PropId::LetterSpacing && id != PropId::WordSpacing) continue;
        Declaration d;
        d.property = e.prop;
        d.value = e.val;
        // A bare number is in px
        const std::string_view number = trim_view(e.val);
        if ((id == PropId::FontSize || id == PropId::LetterSpacing || id == PropId::WordSpacing) && !number.empty() && (is_ascii_digit(number.back()) || number.back() == '.')) d.value += "px";
        d.prop_id = id;
        fonts.push_back(std::move(d));
    }
    if (fonts.empty() || ctx.has_box) return;
    ComputedStyle parent, own;
    parent.font_family = st.font.family;
    parent.font_families = st.font.families;
    parent.font_size = st.font.size;
    parent.font_weight = st.font.weight;
    parent.font_italic = st.font.italic;
    parent.letter_spacing = st.font.spacing.letter;
    parent.word_spacing = st.font.spacing.word;
    inherit_style(own, parent);
    std::vector<const Declaration*> decls;
    for (const Declaration& d : fonts) decls.push_back(&d);
    apply_declarations(own, &parent, decls, 16.0f, MediaEnv{});
    st.font = SvgFont(own);
}

// What an element that is referred to inherits from where it stands; false: there or above is display: none
bool inherit_in_place(const Node* n, SvgStyle& st, SvgContext& ctx) {
    std::vector<const Node*> outer;
    for (const Node* up = n; up && up->is_element(); up = up->parent) outer.push_back(up);
    SvgEffects fx;
    for (size_t i = outer.size(); i-- > 0;) {
        SvgStyle own = st;
        apply_svg_style(outer[i], own, ctx, fx);
        if (fx.display_none && outer[i]->tag != "g") return false; // a <g> keeps them, as in other browsers
        if (i) st = std::move(own);
    }
    return true;
}

void compute_polys_bbox(const std::vector<Subpath>& polys,
                        float& min_x, float& min_y, float& max_x, float& max_y) {
    bool any = false;
    min_x = min_y = max_x = max_y = 0.0f;
    for (const auto& sp : polys) {
        for (const auto& pt : sp.pts) {
            if (!any) {
                min_x = max_x = pt.first;
                min_y = max_y = pt.second;
                any = true;
            } else {
                min_x = std::min(min_x, pt.first);
                min_y = std::min(min_y, pt.second);
                max_x = std::max(max_x, pt.first);
                max_y = std::max(max_y, pt.second);
            }
        }
    }
}

void build_rounded_rect(float x, float y, float rw, float rh, float rx, float ry,
                        float scale, std::vector<Subpath>& polys) {
    Subpath sp;
    sp.closed = true;
    if (rx <= 1e-4f || ry <= 1e-4f) {
        sp.pts = {{x, y}, {x + rw, y}, {x + rw, y + rh}, {x, y + rh}};
        polys.push_back(std::move(sp));
        return;
    }
    rx = std::min(rx, rw * 0.5f);
    ry = std::min(ry, rh * 0.5f);
    const int corner = arc_segments(std::max(rx, ry) * scale, kSvgPi * 0.5f);
    auto add_arc = [&](float cx, float cy, float a0, float a1) {
        for (int k = 0; k <= corner; ++k) {
            float a = a0 + (a1 - a0) * (static_cast<float>(k) / static_cast<float>(corner));
            sp.pts.emplace_back(cx + std::cos(a) * rx, cy + std::sin(a) * ry);
        }
    };
    add_arc(x + rw - rx, y + ry,      -kSvgPi * 0.5f, 0.0f);
    add_arc(x + rw - rx, y + rh - ry,  0.0f,          kSvgPi * 0.5f);
    add_arc(x + rx,      y + rh - ry,  kSvgPi * 0.5f, kSvgPi);
    add_arc(x + rx,      y + ry,       kSvgPi,        kSvgPi * 1.5f);
    polys.push_back(std::move(sp));
}

// preserveAspectRatio: [none | x(Min|Mid|Max)Y(Min|Mid|Max)] [meet | slice]. Where a content of cw x ch is put in `box`.
Rect aspect_fit(std::string_view par, const Rect& box, float cw, float ch) {
    const std::string fit = ascii_lower(trim_view(par));
    auto has = [&](std::string_view word) { return std::string_view(fit).find(word) != std::string_view::npos; };
    if (has("none")) return box;
    const float k = has("slice") ? std::max(box.w / cw, box.h / ch) : std::min(box.w / cw, box.h / ch);
    Rect at{box.x, box.y, cw * k, ch * k};
    at.x += (box.w - at.w) * (has("xmin") ? 0.0f : has("xmax") ? 1.0f : 0.5f);
    at.y += (box.h - at.h) * (has("ymin") ? 0.0f : has("ymax") ? 1.0f : 0.5f);
    return at;
}

// Maps the viewBox of an element to a viewport of w x h at the origin.
Mat2D viewbox_fit(const Node* n, float w, float h) {
    float vx = 0, vy = 0, vw = 0, vh = 0;
    if (!n->has_attr("viewbox") || !parse_viewbox(n->attr("viewbox"), vx, vy, vw, vh)) return {};
    const Rect at = aspect_fit(n->attr("preserveaspectratio"), {0.0f, 0.0f, w, h}, vw, vh);
    const float sx = at.w / vw, sy = at.h / vh;
    return {sx, 0, 0, sy, at.x - vx * sx, at.y - vy * sy};
}

// A length in user units; percentages are of the nearest viewport (SVG 2, 8.9)
float svg_length(const Node* n, std::string_view key, const SvgContext& ctx, float def = 0.0f) {
    const std::string_view raw = trim_view(n->attr(key));
    float v = def;
    if (raw.empty() || !parse_float(raw, v)) return def;
    if (raw.back() == '%') {
        const bool down = key == "height" || key == "y" || key == "y1" || key == "y2" || key == "cy" || key == "ry" || key == "dy";
        return v * 0.01f * (key == "r" ? std::hypot(ctx.vb_w, ctx.vb_h) * 0.70710678f : down ? ctx.vb_h : ctx.vb_w);
    }
    parse_svg_px_length(raw, v, n->svg_font ? n->svg_font->size : 16.0f);
    return v;
}

// The geometry of a shape in user units, fine enough for a picture of this scale; none for other elements
std::vector<Subpath> shape_outline(const Node* n, float scale, const SvgContext& ctx) {
    std::vector<Subpath> polys;
    const auto attr_f = [&](std::string_view k) { return svg_length(n, k, ctx, 0.0f); };
    if (n->tag == "path" && n->has_attr("d")) {
        parse_path_d(n->attr("d"), scale, polys);
    } else if (n->tag == "rect") {
        float x = attr_f("x"), y = attr_f("y"), rw = attr_f("width"), rh = attr_f("height");
        if (rw > 0.0f && rh > 0.0f) {
            bool has_rx = n->has_attr("rx"), has_ry = n->has_attr("ry");
            float rx = has_rx ? std::max(0.0f, attr_f("rx")) : 0.0f;
            float ry = has_ry ? std::max(0.0f, attr_f("ry")) : 0.0f;
            if (has_rx && !has_ry) ry = rx;
            else if (has_ry && !has_rx) rx = ry;
            build_rounded_rect(x, y, rw, rh, rx, ry, scale, polys);
        }
    } else if (n->tag == "circle" || n->tag == "ellipse") {
        float cx = attr_f("cx"), cy = attr_f("cy");
        float rx = (n->tag == "circle") ? attr_f("r") : attr_f("rx");
        float ry = (n->tag == "circle") ? rx : attr_f("ry");
        if (rx > 0.0f && ry > 0.0f) {
            const int segs = std::max(8, arc_segments(std::max(rx, ry) * scale, 2.0f * kSvgPi));
            Subpath sp;
            sp.closed = true;
            sp.pts.reserve(static_cast<size_t>(segs));
            for (int k = 0; k < segs; ++k) {
                float a = 2.0f * kSvgPi * static_cast<float>(k) / static_cast<float>(segs);
                sp.pts.emplace_back(cx + std::cos(a) * rx, cy + std::sin(a) * ry);
            }
            polys.push_back(std::move(sp));
        }
    } else if (n->tag == "polygon" || n->tag == "polyline") {
        std::string_view pts_s = n->attr("points");
        Subpath sp;
        sp.closed = (n->tag == "polygon");
        size_t p = 0;
        auto next_f = [&](float& out) -> bool {
            while (p < pts_s.size() && (is_ascii_space(pts_s[p]) || pts_s[p] == ',')) ++p;
            size_t stp = p;
            while (p < pts_s.size() && !is_ascii_space(pts_s[p]) && pts_s[p] != ',') ++p;
            return p > stp && parse_float(pts_s.substr(stp, p - stp), out);
        };
        float x = 0, y = 0;
        while (next_f(x) && next_f(y)) sp.pts.emplace_back(x, y);
        if (sp.pts.size() >= 2) polys.push_back(std::move(sp));
    } else if (n->tag == "line") {
        Subpath sp;
        sp.closed = false;
        sp.pts = {{attr_f("x1"), attr_f("y1")}, {attr_f("x2"), attr_f("y2")}};
        polys.push_back(std::move(sp));
    }
    return polys;
}

// The viewport of a nested <svg> or of a <symbol> that a <use> shows, for as long as its content is drawn
struct SvgViewport {
    SvgContext& ctx;
    const float w = ctx.vb_w, h = ctx.vb_h;
    Rect port; // before the viewBox
    explicit SvgViewport(SvgContext& c) : ctx(c) {}
    ~SvgViewport() { ctx.vb_w = w; ctx.vb_h = h; }
    SvgViewport(const SvgViewport&) = delete;
    SvgViewport& operator=(const SvgViewport&) = delete;

    // Without a size they are as large as the one around (SVG 2, 5.5 and 8.2)
    Mat2D enter(const Node* frame, const Node* use) {
        auto size = [&](std::string_view key) {
            for (const Node* n : {use, frame})
                if (n && n->has_attr(key)) if (const float v = svg_length(n, key, ctx, -1.0f); v >= 0.0f) return v;
            return key == "width" ? w : h;
        };
        const float nw = size("width"), nh = size("height");
        port = {0.0f, 0.0f, nw, nh};
        const Mat2D m = viewbox_fit(frame, nw, nh);
        float x = 0, y = 0, vw = nw, vh = nh;
        if (frame->has_attr("viewbox")) parse_viewbox(frame->attr("viewbox"), x, y, vw, vh);
        ctx.vb_w = vw;
        ctx.vb_h = vh;
        return m;
    }
};

Rect object_bbox(const Node* n, const Mat2D& m, SvgContext& ctx, bool inside = false);

// From the user units of an element to those around it: its CSS transform, or the attribute (CSS Transforms 1, 4 and 8)
Mat2D own_transform(const Node* n, SvgContext& ctx) {
    if (n == ctx.bare) return {};
    std::string_view attr = n->attr("transform");
    bool css = n->has_attr("transform-origin");
    if (n->svg_css) css = css || std::any_of(n->svg_css->begin(), n->svg_css->end(), [](const auto& kv) { return is_transform_property(kv.first); });
    else css = css || ctx.css_transforms;
    if (n->svg_shown) css = css || std::any_of(n->svg_shown->begin(), n->svg_shown->end(), [](const auto& kv) { return is_transform_property(kv.first); });
    if (!css || n == ctx.svg_root) return attr.empty() ? Mat2D{} : parse_transform(attr);

    std::vector<Declaration> inline_decls, decls;
    bool box = false, replaced = false;
    for (const SvgRule& e : svg_rules(n, ctx, inline_decls)) {
        if (!is_transform_property(e.prop) || (e.tier == 0 && e.prop != "transform-origin")) continue;
        Declaration d{std::string(e.prop), std::string(trim_view(e.val)), false, lookup_prop_id(e.prop)};
        if (e.prop == "transform-box") box = ascii_ieq(d.value, "fill-box") || ascii_ieq(d.value, "content-box") || ascii_ieq(d.value, "stroke-box") || ascii_ieq(d.value, "border-box");
        else if (e.tier == 0) { // numbers are lengths in an attribute
            std::string with_units;
            for (size_t at = 0, end; at < d.value.size(); at = end + 1) {
                end = std::min(d.value.find(' ', at), d.value.size());
                const std::string_view tok = trim_view(std::string_view(d.value).substr(at, end - at));
                float v = 0.0f;
                if (!tok.empty()) with_units += std::string(with_units.empty() ? "" : " ") + std::string(tok) + (parse_float(tok, v) && tok.back() <= '9' && tok.back() >= '0' ? "px" : "");
            }
            d.value = std::move(with_units);
        }
        decls.push_back(std::move(d));
    }
    if (decls.empty()) return attr.empty() ? Mat2D{} : parse_transform(attr);
    ComputedStyle st;
    st.transform_origin_x = st.transform_origin_y = Length::px(0.0f);
    std::vector<const Declaration*> list;
    for (const Declaration& d : decls) {
        list.assign(1, &d);
        apply_declarations(st, nullptr, list, 16.0f, MediaEnv{ctx.vb_w, ctx.vb_h});
        if (d.prop_id == PropId::Transform)
            replaced = replaced || !st.transforms.empty() || ascii_ieq(d.value, "none") || ascii_ieq(d.value, "initial") || ascii_ieq(d.value, "unset");
    }
    if (!replaced && !attr.empty()) {
        const Mat2D a = parse_transform(attr);
        TransformOp op;
        op.kind = TransformOp::Kind::Matrix;
        for (size_t i = 0; const float v : {a.a, a.b, a.c, a.d, a.e, a.f}) op.v[i++] = v;
        st.transforms.assign(1, op);
    }
    if (!st.has_any_transform()) return {};
    const Rect r = box ? object_bbox(n, {}, ctx) : Rect{0.0f, 0.0f, ctx.vb_w, ctx.vb_h};
    const Planar p(st.transform_matrix(r.x, r.y, r.w, r.h));
    const float w = p.v[8] != 0.0f ? p.v[8] : 1.0f;
    return {p.v[0] / w, p.v[1] / w, p.v[2] / w, p.v[3] / w, p.v[4] / w, p.v[5] / w};
}

// A piece of text with one style, at a place in user units
struct SvgTextRun {
    std::string text;
    float x = 0.0f, y = 0.0f, w = 0.0f;
    float px = 1.0f; // pixels of the glyphs to a user unit
    SvgStyle st;
    float cos = 1.0f, sin = 0.0f; // turned around its place, on a path
    float stretch = 1.0f;         // and before that made wider by textLength; not in `w`
    const Node* of = nullptr;     // the element with this text

    float extent() const { return w * stretch; }
    bool turned() const { return cos != 1.0f || sin != 0.0f || stretch != 1.0f; }
    Mat2D turn() const {
        const float a = cos * stretch, b = sin * stretch;
        return {a, b, -sin, cos, x - a * x + sin * y, y - b * x - cos * y};
    }

    float glyph_px() const { return st.font.size * px; }
    FontMetrics metrics(SvgContext& ctx) const { return ctx.fonts->metrics(st.font.family, glyph_px(), st.font.weight, st.font.italic, st.font.families.get()); }
    float measure(SvgContext& ctx, std::string_view part) const {
        const float more = st.font.spacing.any() ? st.font.spacing.of(part) : 0.0f;
        return ctx.fonts->measure_text(part, st.font.family, glyph_px(), st.font.weight, st.font.italic, st.font.families.get()) / px + more;
    }
};

// The style of an element that is measured alone
SvgStyle svg_style_of(const Node* n, SvgContext& ctx) {
    std::vector<const Node*> up;
    for (const Node* p = n; p && p->is_element(); p = p == ctx.svg_root ? nullptr : p->parent) up.push_back(p);
    SvgStyle st;
    SvgEffects fx;
    while (!up.empty()) {
        apply_svg_style(up.back(), st, ctx, fx);
        up.pop_back();
    }
    return st;
}

bool is_text_part(const Node* n) { return n->is_element() && (n->tag == "tspan" || n->tag == "a" || n->tag == "textpath"); }

// SVG 2, 11.5: lays out a <text>. `scale` is that of the picture
class SvgTextLayout {
public:
    SvgTextLayout(SvgContext& ctx, float scale) : _ctx(ctx), _scale(std::max(1e-3f, scale)) {}

    std::vector<SvgTextRun> runs(const Node* text, SvgStyle top) {
        count(text);
        walk(text, std::move(top), 0);
        place_chunks();
        return placed(false);
    }

    // A run for each character, also for those beyond the ends of a path
    std::vector<SvgTextRun> characters(const Node* text, SvgStyle top) {
        count(text);
        walk(text, std::move(top), 0);
        split(0, true);
        place_chunks();
        return placed(true);
    }

private:
    struct Place { // of one character, by the attributes
        std::optional<float> x, y;
        float dx = 0.0f, dy = 0.0f;
    };
    struct Path {
        PathTrack track;
        Mat2D placed;
        float start = 0.0f;
    };
    struct Piece {
        SvgTextRun run;
        float flow = 0.0f;      // where it starts if nothing has an x
        std::optional<float> x{};
        bool chunk = false;     // text-anchor begins anew
        const Path* path = nullptr;
        bool fitted = false;    // by textLength
        bool gap = true;        // behind it is space for the textLength of an ancestor
        float end() const { return flow + run.extent(); }
    };

    SvgContext& _ctx;
    const float _scale;
    std::vector<Piece> _pieces;
    std::deque<Path> _paths;
    const Path* _path = nullptr;
    std::map<size_t, Place> _places; // by character
    size_t _at = 0;
    float _flow = 0.0f, _y = 0.0f;
    std::optional<float> _x;
    bool _chunk = true;
    bool _space = true;  // the last character, or the start
    size_t _to_come = 0; // characters that are not spaces

    std::vector<SvgTextRun> placed(bool all) {
        std::vector<SvgTextRun> out;
        for (Piece& p : _pieces) {
            if (p.path) bend(p, out, all);
            else out.push_back(std::move(p.run));
        }
        return out;
    }

    void count(const Node* n) {
        if (n->is_text()) _to_come += static_cast<size_t>(std::count_if(n->text.begin(), n->text.end(), [](char c) { return !is_ascii_space(c); }));
        if (n->is_element()) for (const auto& ch : n->children) if (ch->is_text() || is_text_part(ch.get())) count(ch.get());
    }

    std::vector<float> numbers(const Node* n, std::string_view key, float em) const {
        std::vector<float> v;
        std::string_view s = n->attr(key);
        for (size_t p = 0; p < s.size();) {
            while (p < s.size() && (is_ascii_space(s[p]) || s[p] == ',')) ++p;
            const size_t from = p;
            while (p < s.size() && !is_ascii_space(s[p]) && s[p] != ',') ++p;
            if (p == from) break;
            const std::string_view one = s.substr(from, p - from);
            float f = 0.0f;
            if (one.back() == '%' && parse_float(one.substr(0, one.size() - 1), f)) f *= (key.back() == 'x' ? _ctx.vb_w : _ctx.vb_h) * 0.01f;
            else if (!parse_svg_px_length(one, f, em)) break;
            v.push_back(f);
        }
        return v;
    }

    void add(const Node* of, std::string_view part, const SvgStyle& st) {
        const float px = std::clamp(st.font.size * _scale, kMinGlyphPx, kMaxGlyphPx) / std::max(1e-3f, st.font.size);
        float dx = 0.0f;
        if (const auto it = _places.find(_at); it != _places.end()) {
            const Place& own = it->second;
            if (own.x) _x = own.x, _chunk = true;
            if (own.y && !_path) _y = *own.y, _chunk = true;
            dx = own.dx;
            _y += own.dy;
        }
        _flow += dx;
        Piece p{{std::string(part), 0.0f, _y, 0.0f, px, st}, _flow};
        if (_x) p.x = *_x + dx;
        p.chunk = std::exchange(_chunk, false);
        p.path = _path;
        _x.reset();
        SvgTextRun& run = p.run;
        run.of = of;
        const FontMetrics fm = run.metrics(_ctx);
        const float up = fm.ascent / px, down = fm.descent / px;
        const std::string& b = st.baseline;
        if (b == "middle") run.y += st.font.size * 0.26f; // half of the height of an x
        else if (b == "central") run.y += (up - down) * 0.5f;
        else if (b == "hanging") run.y += up * 0.8f;
        else if (b == "text-before-edge" || b == "before-edge") run.y += up;
        else if (b == "text-after-edge" || b == "after-edge" || b == "ideographic") run.y -= down;
        run.w = run.measure(_ctx, part);
        _flow += run.w;
        _to_come -= std::min(_to_come, static_cast<size_t>(std::count_if(part.begin(), part.end(), [](char c) { return c != ' '; })));
        _pieces.push_back(std::move(p));
    }

    // A space at the end counts for nothing
    void trim(size_t first) {
        if (_pieces.size() <= first || !_pieces.back().run.text.ends_with(" ")) return;
        Piece& last = _pieces.back();
        last.run.text.pop_back();
        last.run.w = last.run.measure(_ctx, last.run.text);
        _flow = last.end();
        if (last.run.text.empty()) _pieces.pop_back();
    }

    void split(size_t first, bool all = false) {
        std::vector<Piece> whole(std::make_move_iterator(_pieces.begin() + static_cast<ptrdiff_t>(first)), std::make_move_iterator(_pieces.end()));
        _pieces.resize(first);
        for (Piece& p : whole) {
            if (p.fitted && !all) {
                _pieces.push_back(std::move(p));
                continue;
            }
            const SvgTextRun whole_run = p.run;
            const std::string& text = whole_run.text;
            const float from = p.flow;
            float before = 0.0f;
            for (size_t i = 0, next; i < text.size(); i = next) {
                next = next_grapheme(text, i);
                const float after = whole_run.measure(_ctx, std::string_view(text).substr(0, next));
                p.run.text = text.substr(i, next - i);
                p.run.w = after - before;
                p.flow = from + before * p.run.stretch;
                before = after;
                _pieces.push_back(p);
                p.x.reset();
                p.chunk = false;
            }
        }
    }

    // textLength: the space between the characters, or also they themselves, changes
    void fit(const Node* n, size_t first) {
        const float want = svg_length(n, "textlength", _ctx);
        if (!(want > 0.0f) || first >= _pieces.size()) return;
        const float from = _pieces[first].flow, natural = _pieces.back().end() - from;
        if (!(natural > 0.0f)) return;
        if (n->attr("lengthadjust") == "spacingAndGlyphs") {
            const float by = want / natural;
            for (size_t i = first; i < _pieces.size(); ++i) {
                Piece& p = _pieces[i];
                p.flow = from + (p.flow - from) * by;
                if (!p.fitted) p.run.stretch = by;
                p.fitted = true;
                p.gap = i == first;
            }
            _flow = from + want;
            return;
        }
        split(first);
        const auto gaps = std::count_if(_pieces.begin() + static_cast<ptrdiff_t>(first), _pieces.end(), [](const Piece& p) { return p.gap; }) - 1;
        if (gaps <= 0) return;
        const float each = (want - natural) / static_cast<float>(gaps);
        float shift = 0.0f;
        for (size_t i = first; i < _pieces.size(); ++i) {
            Piece& p = _pieces[i];
            p.flow += shift;
            if (p.gap) shift += each;
            p.fitted = true;
            p.gap = i == first;
        }
        _flow += shift;
    }

    void walk_path(const Node* n, const SvgStyle& st, int depth) {
        const Node* path = _ctx.find_by_id(extract_ref_id(n->has_attr("href") ? n->attr("href") : n->attr("xlink:href")));
        if (!path || !path->is_element()) return;
        Path way{PathTrack(shape_outline(path, 16.0f * _scale, _ctx)), own_transform(path, _ctx)};
        const float length = way.track.length();
        if (!(length > 0.0f)) return;
        way.start = svg_length(n, "startoffset", _ctx);
        if (std::string_view raw = trim_view(n->attr("startoffset")); raw.ends_with("%") && parse_float(raw, way.start)) way.start *= length * 0.01f;
        else if (float all = 0.0f; parse_float(path->attr("pathlength"), all) && all > 0.0f) way.start *= length / all;
        _paths.push_back(std::move(way));
        _path = &_paths.back();
        _x = _y = 0.0f;
        _chunk = true;
        walk(n, st, depth);
        const PathTrack::Place end = _path->track.at(length);
        const auto [x, y] = _path->placed.apply(end.x, end.y);
        _path = nullptr;
        _x = x;
        _y = y;
        _chunk = true;
    }

    void walk(const Node* n, SvgStyle st, int depth) {
        if (depth > 64 || stack_low()) return;
        SvgEffects fx;
        if (depth) apply_svg_style(n, st, _ctx, fx);
        if (fx.display_none) return;
        st.opacity *= fx.opacity;
        std::map<size_t, Place> around; // what the ancestors say for the characters from here on
        if (n->tag != "textpath") {
            around.insert(_places.lower_bound(_at), _places.end());
            const float em = st.font.size;
            size_t i = _at;
            for (float v : numbers(n, "x", em)) _places[i++].x = v;
            i = _at;
            for (float v : numbers(n, "y", em)) _places[i++].y = v;
            i = _at;
            for (float v : numbers(n, "dx", em)) _places[i++].dx = v;
            i = _at;
            for (float v : numbers(n, "dy", em)) _places[i++].dy = v;
        }
        const size_t first = _pieces.size();
        for (const auto& ch : n->children) {
            if (ch->is_element()) {
                if (ch->tag == "textpath") {
                    if (n->tag != "tspan" && !_path) walk_path(ch.get(), st, depth + 1);
                } else if (is_text_part(ch.get())) {
                    walk(ch.get(), st, depth + 1);
                }
                continue;
            }
            if (!ch->is_text()) continue;
            std::string s;
            for (const char c : ch->text) {
                const bool is_space = is_ascii_space(c);
                if (!is_space || !_space) s += is_space ? ' ' : c;
                _space = is_space;
            }
            for (size_t p = 0, next; p < s.size(); p = next) { // up to the next character with a place of its own
                const auto placed = _places.upper_bound(_at);
                size_t chars = 1;
                if (placed == _places.end()) next = s.size();
                else for (next = next_grapheme(s, p); next < s.size() && _at + chars < placed->first; ++chars) next = next_grapheme(s, next);
                add(n, std::string_view(s).substr(p, next - p), st);
                _at += chars;
            }
        }
        if (!_to_come || !depth) trim(first);
        fit(n, first);
        if (n->tag == "textpath") return;
        _places.erase(_places.lower_bound(_at), _places.end());
        _places.insert(around.lower_bound(_at), around.end());
    }

    void place_chunks() {
        float base = 0.0f; // from `flow` to x
        for (size_t from = 0, to; from < _pieces.size(); from = to) {
            const Piece& head = _pieces[from];
            if (head.x) base = *head.x - head.flow;
            for (to = from + 1; to < _pieces.size() && !_pieces[to].chunk;) ++to;
            const std::string& anchor = head.run.st.anchor;
            const float by = anchor == "middle" ? 0.5f : anchor == "end" ? 1.0f : 0.0f, shift = by * (_pieces[to - 1].end() - head.flow);
            for (size_t i = from; i < to; ++i) _pieces[i].run.x = base + _pieces[i].flow - shift;
        }
    }

    // SVG 2, 11.8: along the path, a character at a time and by its middle
    void bend(const Piece& p, std::vector<SvgTextRun>& out, bool all) const {
        const SvgTextRun& run = p.run;
        const Mat2D& placed = p.path->placed;
        float before = 0.0f;
        for (size_t i = 0, next; i < run.text.size(); i = next) {
            next = next_grapheme(run.text, i);
            const float after = run.measure(_ctx, std::string_view(run.text).substr(0, next)), w = after - before;
            const float middle = p.path->start + run.x + (before + after) * 0.5f * run.stretch;
            before = after;
            if (!all && (middle < 0.0f || middle > p.path->track.length())) continue;
            const PathTrack::Place at = p.path->track.at(middle);
            const float dx = placed.a * at.cos + placed.c * at.sin, dy = placed.b * at.cos + placed.d * at.sin, len = std::hypot(dx, dy);
            SvgTextRun one = run;
            one.text = run.text.substr(i, next - i);
            one.w = w;
            if (len > 0.0f) one.cos = dx / len, one.sin = dy / len;
            const auto [x, y] = placed.apply(at.x, at.y);
            one.x = x - one.cos * one.extent() * 0.5f - one.sin * run.y;
            one.y = y - one.sin * one.extent() * 0.5f + one.cos * run.y;
            out.push_back(std::move(one));
        }
    }
};

void estimate_svg_bbox_rec(const Node* n, const Mat2D& xf, SvgContext& ctx,
                           bool& bounded, bool& has_any,
                           float& min_x, float& min_y, float& max_x, float& max_y,
                           float inherited_sw, bool is_ref_root = false,
                           float exact_scale = 0.0f) {
    if (!bounded || !n || !n->is_element() || stack_low()) return;
    // Nested effects measure their content again. Without bounds they take the whole picture.
    if (++ctx.bbox_visits > std::max<size_t>(20000, 64 * ctx.elements)) {
        bounded = false;
        return;
    }
    if (!is_ref_root) {
        if (n->tag == "defs" || n->tag == "symbol" || n->tag == "title" || n->tag == "desc" ||
            n->tag == "metadata" || n->tag == "lineargradient" || n->tag == "radialgradient" ||
            n->tag == "clippath" || n->tag == "mask" || n->tag == "filter" || n->tag == "style" ||
            n->tag == "script" || n->tag == "pattern" || n->tag == "marker")
            return;
    }

    Mat2D m = xf.mul(own_transform(n, ctx));
    float sw = inherited_sw;
    if (n->has_attr("stroke-width")) {
        float v = sw;
        if (parse_float(n->attr("stroke-width"), v) && v >= 0.0f) sw = v;
    }
    // With `exact_scale`, which converts to pixels, the box is that of the bare geometry.
    const float pad = exact_scale > 0.0f ? 0.0f : std::max(2.0f, sw * m.scale_factor() * 0.75f + 2.0f);

    auto expand_pt = [&](float lx, float ly) {
        auto [px, py] = m.apply(lx, ly);
        if (!has_any) {
            min_x = px - pad; max_x = px + pad;
            min_y = py - pad; max_y = py + pad;
            has_any = true;
        } else {
            min_x = std::min(min_x, px - pad);
            min_y = std::min(min_y, py - pad);
            max_x = std::max(max_x, px + pad);
            max_y = std::max(max_y, py + pad);
        }
    };
    auto expand_local_rect = [&](float x, float y, float rw, float rh) {
        expand_pt(x, y);
        expand_pt(x + rw, y);
        expand_pt(x + rw, y + rh);
        expand_pt(x, y + rh);
    };
    auto attr_f = [&](std::string_view k, float def = 0.0f) { return svg_length(n, k, ctx, def); };

    SvgViewport viewport(ctx);
    if (n->tag == "text") {
        if (exact_scale <= 0.0f || !ctx.fonts) {
            bounded = false;
            return;
        }
        for (const SvgTextRun& r : SvgTextLayout(ctx, m.scale_factor() * exact_scale).runs(n, svg_style_of(n, ctx))) {
            const FontMetrics fm = r.metrics(ctx);
            const float top = r.y - fm.ascent / r.px, high = (fm.ascent + fm.descent) / r.px;
            const Mat2D turn = r.turn();
            for (const auto& [x, y] : {std::pair{r.x, top}, {r.x + r.w, top}, {r.x + r.w, top + high}, {r.x, top + high}}) {
                const auto at = turn.apply(x, y);
                expand_pt(at.first, at.second);
            }
        }
        return;
    } else if (n->tag == "use") {
        std::string_view href = n->has_attr("href") ? n->attr("href") : n->attr("xlink:href");
        std::string_view rid = extract_ref_id(href);
        const Node* ref = ctx.find_by_id(rid);
        if (const ActiveRef followed(ctx, ref, n); ref && followed.ok) {
            float ux = attr_f("x"), uy = attr_f("y");
            if (ref->tag == "svg") ux += svg_length(ref, "x", ctx, 0.0f), uy += svg_length(ref, "y", ctx, 0.0f);
            Mat2D um = (ux != 0.0f || uy != 0.0f) ? m.mul(Mat2D{1, 0, 0, 1, ux, uy}) : m;
            if (ref->tag == "symbol" || ref->tag == "svg") um = um.mul(viewport.enter(ref, n));
            estimate_svg_bbox_rec(ref, um, ctx, bounded, has_any, min_x, min_y, max_x, max_y, sw, true, exact_scale);
        }
        return;
    } else if (n->tag == "svg" && n != ctx.svg_root && !is_ref_root) {
        float nx = attr_f("x"), ny = attr_f("y");
        if (nx != 0.0f || ny != 0.0f) m = m.mul(Mat2D{1, 0, 0, 1, nx, ny});
        m = m.mul(viewport.enter(n, nullptr));
    } else if (n->tag == "rect" || n->tag == "image" || n->tag == "foreignobject") {
        if (n->tag == "image" && (!n->has_attr("width") || !n->has_attr("height"))) {
            bounded = false;
            return;
        }
        float rw = attr_f("width"), rh = attr_f("height");
        if (rw > 0.0f && rh > 0.0f) expand_local_rect(attr_f("x"), attr_f("y"), rw, rh);
        if (n->tag == "foreignobject") return;
    } else if (n->tag == "circle" || n->tag == "ellipse") {
        float cx = attr_f("cx"), cy = attr_f("cy");
        float rx = (n->tag == "circle") ? attr_f("r") : attr_f("rx");
        float ry = (n->tag == "circle") ? rx : attr_f("ry");
        if (rx > 0.0f && ry > 0.0f) expand_local_rect(cx - rx, cy - ry, rx * 2.0f, ry * 2.0f);
    } else if (n->tag == "line") {
        expand_pt(attr_f("x1"), attr_f("y1"));
        expand_pt(attr_f("x2"), attr_f("y2"));
    } else if (n->tag == "polygon" || n->tag == "polyline") {
        std::string_view pts_s = n->attr("points");
        size_t p = 0;
        auto next_f = [&](float& out) -> bool {
            while (p < pts_s.size() && (is_ascii_space(pts_s[p]) || pts_s[p] == ',')) ++p;
            size_t stp = p;
            while (p < pts_s.size() && !is_ascii_space(pts_s[p]) && pts_s[p] != ',') ++p;
            return p > stp && parse_float(pts_s.substr(stp, p - stp), out);
        };
        float px = 0, py = 0;
        while (next_f(px) && next_f(py)) expand_pt(px, py);
    } else if (n->tag == "path" && n->has_attr("d")) {
        std::vector<Subpath> tmp;
        parse_path_d(n->attr("d"), std::max(0.25f, m.scale_factor() * (exact_scale > 0.0f ? exact_scale : 1.0f)), tmp);
        for (const auto& sp : tmp)
            for (const auto& pt : sp.pts) expand_pt(pt.first, pt.second);
    }

    for (const auto& ch : n->children) {
        estimate_svg_bbox_rec(ch.get(), m, ctx, bounded, has_any, min_x, min_y, max_x, max_y, sw, false, exact_scale);
        if (!bounded) return;
    }
}

void compute_clipped_layer_box(const Node* n, const Mat2D& xf, SvgContext& ctx,
                               int canvas_w, int canvas_h, float stroke_w, bool is_ref_root,
                               int& bx0, int& by0, int& bw, int& bh) {
    bool bounded = true, has_any = false;
    float min_x = 0, min_y = 0, max_x = 0, max_y = 0;
    if (ctx.spreads) bounded = false;
    estimate_svg_bbox_rec(n, xf, ctx, bounded, has_any, min_x, min_y, max_x, max_y, stroke_w, is_ref_root, 0);
    if (!bounded) {
        bx0 = 0; by0 = 0; bw = canvas_w; bh = canvas_h;
        return;
    }
    if (!has_any) {
        bx0 = by0 = bw = bh = 0;
        return;
    }
    int x0 = std::clamp(static_cast<int>(std::floor(min_x)), 0, canvas_w);
    int y0 = std::clamp(static_cast<int>(std::floor(min_y)), 0, canvas_h);
    int x1 = std::clamp(static_cast<int>(std::ceil(max_x)), 0, canvas_w);
    int y1 = std::clamp(static_cast<int>(std::ceil(max_y)), 0, canvas_h);
    bx0 = x0; by0 = y0;
    bw = std::max(0, x1 - x0);
    bh = std::max(0, y1 - y0);
}

void render_svg_rec(const Node* n, const Mat2D& xf, SvgStyle st, SvgContext& ctx,
                    uint8_t* rgba, int w, int h,
                    bool is_ref_root = false, uint8_t done = 0);

// Draws what `n`, a nested <svg> or a <symbol>, shows in its viewport, which cuts off what reaches over it.
// `at` maps the viewport to pixels, `m` the content. The elements are drawn by draw(shift, pixels, w, h).
template <class Draw>
void draw_in_port(const Node* n, const Rect& port, const Mat2D& at, const Mat2D& m, float stroke_w, SvgContext& ctx, uint8_t* rgba, int w, int h, Draw&& draw);

// Bounding box of an element without strokes, in its own user space; `m` maps that to pixels.
// `inside`: of what is in an <svg> or <defs>, in its own units
Rect object_bbox(const Node* n, const Mat2D& m, SvgContext& ctx, bool inside) {
    const Node* const outer = std::exchange(ctx.bare, n);
    bool bounded = true, has_any = false;
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    estimate_svg_bbox_rec(n, {}, ctx, bounded, has_any, x0, y0, x1, y1, 0.0f, inside, std::max(1e-3f, m.max_scale()));
    ctx.bare = outer;
    if (!bounded) return {0.0f, 0.0f, ctx.vb_w, ctx.vb_h};
    return {x0, y0, x1 - x0, y1 - y0};
}

// The same with strokes, for an element whose parent has the style `outer` (SVG 2, 8.10)
Rect stroke_bbox(const Node* n, const SvgStyle& outer, float scale, SvgContext& ctx, bool inside);

Mat2D box_units(const Rect& b) { return {b.w, 0.0f, 0.0f, b.h, b.x, b.y}; }

// Attribute of a mask or pattern: a fraction of the box or user units.
float region_length(std::string_view raw, bool user_space, float view, float box, float origin, float def) {
    float v = def;
    if (raw.empty() || !parse_grad_coord(raw, user_space, view, v)) return def * box + origin;
    return user_space ? v : v * box + origin;
}

std::vector<Subpath> rect_poly(const Rect& r, const Mat2D& m) {
    Subpath sp;
    sp.closed = true;
    sp.pts = {m.apply(r.x, r.y), m.apply(r.x + r.w, r.y), m.apply(r.x + r.w, r.y + r.h), m.apply(r.x, r.y + r.h)};
    return {std::move(sp)};
}

// Draws by draw(shift, pixels, w, h) what the polygons leave, which are in pixels
template <class Draw>
void draw_clipped(std::vector<Subpath> edge, bool evenodd, SvgContext& ctx, uint8_t* rgba, int w, int h, Draw&& draw) {
    const PixelRect b = path_bounds(edge).intersect({0, 0, w, h});
    if (b.empty()) return;
    const int bw = b.x1 - b.x0, bh = b.y1 - b.y0;
    const LayerScope scope(ctx, bw, bh);
    if (!scope.ok) return;
    const Mat2D shift{1.0f, 0.0f, 0.0f, 1.0f, -static_cast<float>(b.x0), -static_cast<float>(b.y0)};
    std::vector<uint8_t> layer(static_cast<size_t>(bw) * static_cast<size_t>(bh) * 4u), mask(layer.size());
    draw(shift, layer.data(), bw, bh);
    for (Subpath& sp : edge) for (auto& pt : sp.pts) pt = shift.apply(pt.first, pt.second);
    raster_polys(mask.data(), bw, bh, edge, Color::white(), 1.0f, evenodd);
    composite_layer_rect(rgba, w, h, b.x0, b.y0, layer.data(), bw, bh, 1.0f, mask.data());
}

template <class Draw>
void draw_in_port(const Node* n, const Rect& port, const Mat2D& at, const Mat2D& m, float stroke_w, SvgContext& ctx, uint8_t* rgba, int w, int h, Draw&& draw) {
    const std::vector<Subpath> edge = rect_poly(port, at);
    const PixelRect b = path_bounds(edge).intersect({0, 0, w, h});
    if (b.empty()) return;
    bool inside = false;
    if (at.b == 0.0f && at.c == 0.0f) {
        const auto [ax, ay] = edge[0].pts[0];
        const auto [bx, by] = edge[0].pts[2];
        const float x0 = std::min(ax, bx), y0 = std::min(ay, by), x1 = std::max(ax, bx), y1 = std::max(ay, by);
        constexpr float kSlack = 0.01f, kPad = 2.0f; // the estimate has that much around
        inside = x0 <= kSlack && y0 <= kSlack && x1 >= static_cast<float>(w) - kSlack && y1 >= static_cast<float>(h) - kSlack;
        if (!inside && !ctx.spreads) {
            bool bounded = true, any = false;
            float cx0 = 0, cy0 = 0, cx1 = 0, cy1 = 0;
            for (const auto& ch : n->children)
                if (bounded) estimate_svg_bbox_rec(ch.get(), m, ctx, bounded, any, cx0, cy0, cx1, cy1, stroke_w, false, 0);
            if (bounded && !any) return;
            inside = bounded && cx0 + kPad >= x0 - kSlack && cy0 + kPad >= y0 - kSlack && cx1 - kPad <= x1 + kSlack && cy1 - kPad <= y1 + kSlack;
        }
    }
    if (inside) draw(Mat2D{}, rgba, w, h);
    else draw_clipped(edge, false, ctx, rgba, w, h, draw);
}

// A shape of clip-path in pixels; `m` maps the user units of the element to them
std::vector<Subpath> clip_shape_edge(const Node* n, const ClipPath& clip, const Mat2D& m, const SvgStyle& outer, const SvgStyle& own, SvgContext& ctx, bool is_ref_root) {
    using Box = ClipPath::Box;
    Rect box{0.0f, 0.0f, ctx.vb_w, ctx.vb_h};
    if (clip.box == Box::Fill || clip.box == Box::Content || clip.box == Box::Padding) box = object_bbox(n, m, ctx, is_ref_root);
    else if (clip.box != Box::View) box = stroke_bbox(n, outer, m.max_scale(), ctx, is_ref_root);
    std::vector<Subpath> edge = clip_outline(clip, box, own.font.size, std::max(1e-3f, m.max_scale())).polygons(m.max_scale());
    for (Subpath& sp : edge) for (auto& pt : sp.pts) pt = m.apply(pt.first, pt.second);
    return edge;
}

// Draws mask `mk` for `box`, which `m` maps to pixels: `b` is where it lets something through, inside of the given one.
// The alpha of `mask` tells how much. False if there is nothing.
bool draw_mask(const Node* mk, const Node* site, const Rect& box, const Mat2D& m, MaskMode mode, Color current, SvgContext& ctx,
               PixelRect& b, std::vector<uint8_t>& mask) {
    const bool user = ascii_ieq(trim_view(mk->attr("maskunits")), "userSpaceOnUse");
    const Rect region{region_length(mk->attr("x"), user, ctx.vb_w, box.w, box.x, -0.1f),
                      region_length(mk->attr("y"), user, ctx.vb_h, box.h, box.y, -0.1f),
                      region_length(mk->attr("width"), user, ctx.vb_w, box.w, 0.0f, 1.2f),
                      region_length(mk->attr("height"), user, ctx.vb_h, box.h, 0.0f, 1.2f)};
    b = path_bounds(rect_poly(region, m)).intersect(b);
    if (b.empty()) return false;
    const int bw = b.x1 - b.x0, bh = b.y1 - b.y0;
    const LayerScope scope(ctx, bw, bh);
    if (!scope.ok) return false;
    const Mat2D shift{1.0f, 0.0f, 0.0f, 1.0f, -static_cast<float>(b.x0), -static_cast<float>(b.y0)};
    mask.assign(static_cast<size_t>(bw) * static_cast<size_t>(bh) * 4u, 0);
    Mat2D content = m;
    if (ascii_ieq(trim_view(mk->attr("maskcontentunits")), "objectBoundingBox")) content = m.mul(box_units(box));
    SvgStyle mst;
    mst.current_color = current;
    mst.vars = ctx.vars;
    {
        const ActiveRef ref(ctx, mk, site); // only for the mask: the element may use it for its children again
        if (!ref.ok) return false;
        render_svg_rec(mk, shift.mul(content), mst, ctx, mask.data(), bw, bh, true, kAllDone);
    }

    std::string type(mk->attr("mask-type"));
    if (mk->has_attr("style"))
        for (const Declaration& d : parse_inline_style(mk->attr("style")))
            if (ascii_ieq(d.property, "mask-type")) type = d.value;
    if (mk->svg_css) for (const auto& [name, value] : *mk->svg_css) if (ascii_ieq(name, "mask-type")) type = value;
    const bool alpha = mode == MaskMode::MatchSource ? ascii_ieq(trim_view(type), "alpha") : mode == MaskMode::Alpha;
    std::vector<uint8_t> cov(static_cast<size_t>(bw) * static_cast<size_t>(bh));
    fill_path(rect_poly(region, shift.mul(m)), false, {0, 0, bw, bh}, [&](int y, int x0, int x1, const uint8_t* c) {
        std::copy(c, c + (x1 - x0), cov.begin() + static_cast<ptrdiff_t>(y) * bw + x0);
    });
    for (size_t i = 0; i < cov.size(); ++i) {
        uint8_t* p = mask.data() + i * 4u;
        const uint32_t lum = alpha ? 255u : (54u * p[0] + 183u * p[1] + 19u * p[2] + 128u) >> 8;
        p[3] = div255_round(div255_round(lum * p[3]) * cov[i]);
    }
    return true;
}

std::shared_ptr<Image> data_picture(std::string_view url) {
    auto image = std::make_shared<Image>();
    std::vector<uint8_t> file;
    std::string type;
    decode_data_url(Url::parse(url).path, type, file);
    decode_image(file.data(), file.size(), *image);
    return image;
}

// The pictures in the layers of a mask, `m` maps to the pixels of a picture of w x h
std::vector<MaskPicture> mask_pictures(const Node* n, const FillStyle& mask, const Rect& box, const Mat2D& m, Color current, SvgContext& ctx, int w, int h) {
    std::vector<MaskPicture> out(mask.images.size());
    const SvgMaskPictures* loaded = n->svg_mask && n->svg_mask->images.size() == out.size() ? n->svg_mask.get() : nullptr;
    for (size_t i = 0; i < out.size(); ++i) {
        const FillImage& layer = mask.images[i];
        auto& image = out[i].image;
        if (!layer.element.empty()) {
            const Node* mk = ctx.find_by_id(layer.element);
            if (!mk || mk->tag != "mask") continue;
            image = std::make_shared<Image>();
            PixelRect b{0, 0, w, h};
            if (!draw_mask(mk, n, box, m, FillStyle::at(mask.modes, i, MaskMode::MatchSource), current, ctx, b, image->rgba)) continue;
            image->width = b.x1 - b.x0;
            image->height = b.y1 - b.y0;
            out[i].at = {static_cast<float>(b.x0), static_cast<float>(b.y0), static_cast<float>(image->width), static_cast<float>(image->height)};
        } else if (loaded && loaded->images[i]) {
            image = loaded->images[i];
        } else if (ascii_istarts_with(layer.url, "data:")) {
            auto& kept = ctx.data_images[layer.url];
            if (!kept) kept = data_picture(layer.url);
            image = kept;
        }
        if (image && image->svg_doc) image->svg_doc->use_fonts(ctx.fonts);
    }
    return out;
}

// Draws element `n` through mask `mk`; `m` includes the transform of `n`, `xf` does not.
void render_masked(const Node* n, const Mat2D& xf, const SvgStyle& st, SvgContext& ctx, uint8_t* rgba, int w, int h,
                   bool is_ref_root, uint8_t done, const Node* mk, MaskMode mode, const Mat2D& m) {
    PixelRect b{0, 0, w, h};
    std::vector<uint8_t> mask;
    if (!draw_mask(mk, n, object_bbox(n, m, ctx), m, mode, st.current_color, ctx, b, mask)) return;
    const int bw = b.x1 - b.x0, bh = b.y1 - b.y0;
    const LayerScope scope(ctx, bw, bh);
    if (!scope.ok) return;
    const Mat2D shift{1.0f, 0.0f, 0.0f, 1.0f, -static_cast<float>(b.x0), -static_cast<float>(b.y0)};
    std::vector<uint8_t> layer(mask.size());
    render_svg_rec(n, shift.mul(xf), st, ctx, layer.data(), bw, bh, is_ref_root, done | kClipDone | kMaskDone);
    composite_layer_rect(rgba, w, h, b.x0, b.y0, layer.data(), bw, bh, 1.0f, mask.data());
}

void draw_picture(const Node* n, const Rect& box, const Mat2D& m, float opacity, SvgContext& ctx, uint8_t* rgba, int w, int h);

struct Bounds {
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    bool empty() const { return x1 < x0 || y1 < y0; }
    void add(const Bounds& o) { x0 = std::min(x0, o.x0), y0 = std::min(y0, o.y0), x1 = std::max(x1, o.x1), y1 = std::max(y1, o.y1); }
    void cut(const Bounds& o) { x0 = std::max(x0, o.x0), y0 = std::max(y0, o.y0), x1 = std::min(x1, o.x1), y1 = std::min(y1, o.y1); }
    void grow(float dx, float dy) { x0 -= dx, y0 -= dy, x1 += dx, y1 += dy; }
};

Bounds painted_bounds(const Node* n, const Mat2D& xf, SvgStyle st, SvgContext& ctx, bool is_ref_root, bool bare = false);

struct FilterUse {
    const Node*       node = nullptr;
    const FilterList* ops = nullptr;
};

std::vector<FilterUse> filters_of(const SvgEffects& fx, SvgContext& ctx) {
    std::vector<FilterUse> out;
    for (const FilterStep& step : fx.filters) {
        if (!step.ops.empty()) out.push_back({nullptr, &step.ops});
        else if (const Node* f = ctx.find_by_id(step.id); f && f->tag == "filter") out.push_back({f, nullptr});
    }
    return out;
}

// What has to be drawn for the functions `ops` to give the pixels of a picture of w x h
PixelRect filter_source(const FilterList& ops, const Mat2D& m, const Bounds& content, int w, int h) {
    const float out = std::min(std::ceil(filter_outset(ops) * m.max_scale()), static_cast<float>(std::max(w, h)));
    Bounds b = content;
    b.cut({0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h)});
    if (out > 0.0f) {
        b = content;
        b.grow(out, out);
        b.cut({-out, -out, static_cast<float>(w) + out, static_cast<float>(h) + out});
    }
    if (b.empty()) return {};
    return {static_cast<int>(std::floor(b.x0)), static_cast<int>(std::floor(b.y0)), static_cast<int>(std::ceil(b.x1)), static_cast<int>(std::ceil(b.y1))};
}

void premultiply(std::vector<uint8_t>& px) {
    for (size_t i = 0; i < px.size(); i += 4) {
        const uint8_t from[4] = {px[i], px[i + 1], px[i + 2], px[i + 3]};
        premultiply_px(from, px.data() + i);
    }
}

void unpremultiply(std::vector<uint8_t>& px) {
    for (size_t i = 0; i < px.size(); i += 4) {
        const uint32_t a = px[i + 3];
        if (a && a < 255) for (size_t k = i; k < i + 3; ++k) px[k] = static_cast<uint8_t>(std::min((px[k] * 255u + a / 2) / a, 255u));
    }
}

// Draws what an <feImage> refers to into `at` of user space
void draw_filter_image(const Node& image, const Rect& at, const Mat2D& to_px, Color current_color, SvgContext& ctx, uint8_t* rgba, int w, int h) {
    const std::string_view href = trim_view(svg_href(&image));
    if (href.empty() || href.front() != '#') { draw_picture(&image, at, to_px, 1.0f, ctx, rgba, w, h); return; }
    const Node* target = ctx.find_by_id(extract_ref_id(href));
    if (!target) return;
    const ActiveRef ref(ctx, target, &image);
    if (!ref.ok) return;
    SvgStyle own;
    own.current_color = current_color;
    own.vars = ctx.vars;
    render_svg_rec(target, to_px.mul(Mat2D{1, 0, 0, 1, at.x, at.y}), own, ctx, rgba, w, h, true);
}

// Draws the element with the first `count` filters of `uses`, the last one on what those before it give.
void render_filtered(const Node* n, const Mat2D& xf, const SvgStyle& st, SvgContext& ctx, uint8_t* rgba, int w, int h,
                     bool is_ref_root, const std::vector<FilterUse>& uses, size_t count, const Mat2D& m, Color current_color) {
    const auto source = [&](const Mat2D& shift, uint8_t* to, int tw, int th) {
        if (count == 1) render_svg_rec(n, shift.mul(xf), st, ctx, to, tw, th, is_ref_root, kAllDone);
        else render_filtered(n, shift.mul(xf), st, ctx, to, tw, th, is_ref_root, uses, count - 1, shift.mul(m), current_color);
    };
    if (const FilterList* ops = uses[count - 1].ops) {
        const Bounds content = painted_bounds(n, xf, st, ctx, is_ref_root);
        const Bounds whole{0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h)};
        const PixelRect b = filter_source(*ops, m, content.empty() ? whole : content, w, h); // not all shapes have known bounds
        if (b.empty()) return;
        const int bw = b.x1 - b.x0, bh = b.y1 - b.y0;
        const LayerScope scope(ctx, bw, bh, static_cast<int>(std::min<size_t>(ops->size(), 1000)));
        if (!scope.ok) return;
        std::vector<uint8_t> layer(static_cast<size_t>(bw) * static_cast<size_t>(bh) * 4u);
        source({1.0f, 0.0f, 0.0f, 1.0f, -static_cast<float>(b.x0), -static_cast<float>(b.y0)}, layer.data(), bw, bh);
        premultiply(layer);
        apply_filters(layer.data(), bw, bh, *ops, m);
        unpremultiply(layer);
        composite_layer_rect(rgba, w, h, b.x0, b.y0, layer.data(), bw, bh, 1.0f);
        return;
    }
    const Node& filter = *uses[count - 1].node;
    const Rect box = object_bbox(n, m, ctx);
    SvgFilterFrame frame{m, box.x, box.y, box.w, box.h, ctx.vb_w, ctx.vb_h, current_color};
    int layer_w = 0, layer_h = 0;
    frame.picture = [&](const Node& image, const Rect& at, std::vector<uint8_t>& to) {
        draw_filter_image(image, at, frame.to_px, current_color, ctx, to.data(), layer_w, layer_h);
    };
    // What lies a little outside the picture can still be blurred or moved into it.
    const int gx = w / 4 + 1, gy = h / 4 + 1;
    const PixelRect b = svg_filter_area(filter, frame).intersect({-gx, -gy, w + gx, h + gy});
    if (b.empty()) return;
    const int bw = b.x1 - b.x0, bh = b.y1 - b.y0;
    layer_w = bw, layer_h = bh;
    const LayerScope scope(ctx, bw, bh, 2 + 4 * static_cast<int>(std::min<size_t>(filter.children.size(), 1000)));
    if (!scope.ok) return;
    const Mat2D shift{1.0f, 0.0f, 0.0f, 1.0f, -static_cast<float>(b.x0), -static_cast<float>(b.y0)};
    frame.to_px = shift.mul(m);
    std::vector<uint8_t> layer(static_cast<size_t>(bw) * static_cast<size_t>(bh) * 4u);
    source(shift, layer.data(), bw, bh);
    apply_svg_filter(filter, frame, layer.data(), bw, bh);
    composite_layer_rect(rgba, w, h, b.x0, b.y0, layer.data(), bw, bh, 1.0f);
}

// Renders one tile of pattern `node` for a shape with bounding box `box`; `m` maps user space to pixels.
bool resolve_pattern(const Node* node, const Node* site, const Mat2D& m, const Rect& box, SvgContext& ctx, Color current_color,
                     PatternTile& out) {
    std::vector<const Node*> chain;
    for (const Node* p = node; p && p->tag == "pattern" && std::find(chain.begin(), chain.end(), p) == chain.end();) {
        chain.push_back(p);
        p = ctx.find_by_id(extract_ref_id(p->has_attr("href") ? p->attr("href") : p->attr("xlink:href")));
    }
    auto owner = [&](std::string_view name) -> const Node* {
        for (const Node* p : chain) if (p->has_attr(name)) return p;
        return node;
    };
    auto attr = [&](std::string_view name) { return owner(name)->attr(name); };
    const Node* content = nullptr;
    for (const Node* p : chain)
        if (!content && std::any_of(p->children.begin(), p->children.end(), [](const auto& c) { return c->is_element(); })) content = p;
    if (!content) return false;

    const bool user = ascii_ieq(trim_view(attr("patternunits")), "userSpaceOnUse");
    const Rect t{region_length(attr("x"), user, ctx.vb_w, box.w, box.x, 0.0f), region_length(attr("y"), user, ctx.vb_h, box.h, box.y, 0.0f),
                 region_length(attr("width"), user, ctx.vb_w, box.w, 0.0f, 0.0f), region_length(attr("height"), user, ctx.vb_h, box.h, 0.0f, 0.0f)};
    if (!(t.w > 0.0f) || !(t.h > 0.0f)) return false;
    const Mat2D place = m.mul(parse_transform(attr("patterntransform"))).mul(Mat2D{1, 0, 0, 1, t.x, t.y});
    Mat2D inv;
    if (!place.invert(inv)) return false;
    float pw = std::ceil(t.w * std::hypot(place.a, place.b) - 0.01f), ph = std::ceil(t.h * std::hypot(place.c, place.d) - 0.01f);
    fit_svg_picture(pw, ph);
    out.w = static_cast<int>(pw);
    out.h = static_cast<int>(ph);
    const Mat2D to_texel{static_cast<float>(out.w) / t.w, 0, 0, static_cast<float>(out.h) / t.h, 0, 0};
    out.px_to_tile = to_texel.mul(inv);
    out.rgba.assign(static_cast<size_t>(out.w) * static_cast<size_t>(out.h) * 4u, 0);

    Mat2D inner;
    if (const Node* vb = owner("viewbox"); vb->has_attr("viewbox")) inner = viewbox_fit(vb, t.w, t.h);
    else if (ascii_ieq(trim_view(attr("patterncontentunits")), "objectBoundingBox")) inner = {box.w, 0, 0, box.h, 0, 0};
    const ActiveRef ref(ctx, content, site);
    const LayerScope scope(ctx, out.w, out.h);
    if (!ref.ok || !scope.ok) return false;
    SvgStyle pst;
    pst.current_color = current_color;
    render_svg_rec(content, to_texel.mul(inner), pst, ctx, out.rgba.data(), out.w, out.h, true, kAllDone);
    return true;
}

// Fills polygons with a colour, a gradient or a pattern.
void paint_polys(uint8_t* rgba, int w, int h, const std::vector<Subpath>& polys, const Node* site, const Node* server, Color color,
                 float opacity, bool evenodd, const Mat2D& m, const Rect& box, Color current_color, SvgContext& ctx) {
    if (!ctx.active.empty()) {
        float x0, y0, x1, y1;
        compute_polys_bbox(polys, x0, y0, x1, y1);
        ctx.add_repeated_area(std::min(x1, static_cast<float>(w)) - std::max(x0, 0.0f), std::min(y1, static_cast<float>(h)) - std::max(y0, 0.0f));
    }
    if (server && server->tag == "pattern") {
        PatternTile tile;
        if (resolve_pattern(server, site, m, box, ctx, current_color, tile))
            raster_polys(rgba, w, h, polys, color, opacity, evenodd, nullptr, &tile);
        return;
    }
    ResolvedGradient g;
    const bool has = server && resolve_gradient(server, m, box.x, box.y, box.x + box.w, box.y + box.h, current_color, ctx, g);
    raster_polys(rgba, w, h, polys, color, opacity, evenodd, has ? &g : nullptr);
}

void blend_glyph(const GlyphBitmap& g, int gx, int gy, Color fill, float opacity, uint8_t* rgba, int w, int h) {
    for (int row = std::max(0, -gy); row < g.height && gy + row < h; ++row) {
        for (int col = std::max(0, -gx); col < g.width && gx + col < w; ++col) {
            const size_t at = static_cast<size_t>(row) * static_cast<size_t>(g.width) + static_cast<size_t>(col);
            const uint32_t sa = static_cast<uint32_t>(std::lround(static_cast<float>(fill.a) * static_cast<float>(g.alpha[at]) * opacity / 255.0f));
            if (sa == 0) continue;
            uint8_t* dst = rgba + (static_cast<size_t>(gy + row) * static_cast<size_t>(w) + static_cast<size_t>(gx + col)) * 4;
            const uint32_t da = dst[3], inv_sa = 255u - sa, oa = sa + (da * inv_sa + 127u) / 255u;
            uint8_t sc[3] = {fill.r, fill.g, fill.b};
            if (g.color) std::copy_n(g.color->rgba.data() + at * 4u, 3, sc);
            for (int c = 0; c < 3; ++c) {
                const uint32_t pm = sc[c] * sa + (dst[c] * da * inv_sa + 127u) / 255u;
                dst[c] = static_cast<uint8_t>(std::min<uint32_t>(255u, (pm + oa / 2u) / oa));
            }
            dst[3] = static_cast<uint8_t>(std::min<uint32_t>(255u, oa));
        }
    }
}

// Draws one marker at (x, y), turned so that its x axis points along the unit vector (dx, dy).
void draw_marker(const Node* mk, const Node* site, float x, float y, float dx, float dy, const Mat2D& m, const SvgStyle& st,
                 SvgContext& ctx, uint8_t* rgba, int w, int h) {
    float mw = 3.0f, mh = 3.0f, rx = 0.0f, ry = 0.0f;
    if (mk->has_attr("markerwidth")) parse_float(mk->attr("markerwidth"), mw);
    if (mk->has_attr("markerheight")) parse_float(mk->attr("markerheight"), mh);
    parse_float(mk->attr("refx"), rx);
    parse_float(mk->attr("refy"), ry);
    const float unit = ascii_ieq(trim_view(mk->attr("markerunits")), "userSpaceOnUse") ? 1.0f : st.stroke_w;
    const ActiveRef ref(ctx, mk, site);
    if (!ref.ok || !(mw > 0.0f) || !(mh > 0.0f) || !(unit > 0.0f)) return;
    const Mat2D fit = viewbox_fit(mk, mw, mh);
    const auto at = fit.apply(rx, ry);
    const Mat2D port = m.mul(Mat2D{dx * unit, dy * unit, -dy * unit, dx * unit, x, y}).mul(Mat2D{1, 0, 0, 1, -at.first, -at.second});
    const std::string_view overflow = trim_view(mk->attr("overflow"));
    const bool open = ascii_ieq(overflow, "visible") || ascii_ieq(overflow, "auto");
    PixelRect b{0, 0, w, h};
    if (!open) b = path_bounds(rect_poly({0, 0, mw, mh}, port)).intersect(b);
    if (b.empty()) return;
    const int bw = b.x1 - b.x0, bh = b.y1 - b.y0;
    const LayerScope scope(ctx, bw, bh);
    if (!scope.ok) return;
    const Mat2D shift{1.0f, 0.0f, 0.0f, 1.0f, -static_cast<float>(b.x0), -static_cast<float>(b.y0)};
    std::vector<uint8_t> layer(static_cast<size_t>(bw) * static_cast<size_t>(bh) * 4u), mask;
    SvgStyle mst;
    mst.current_color = st.current_color;
    render_svg_rec(mk, shift.mul(port).mul(fit), mst, ctx, layer.data(), bw, bh, true, kAllDone);
    if (!open) {
        mask.resize(layer.size());
        raster_polys(mask.data(), bw, bh, rect_poly({0, 0, mw, mh}, shift.mul(port)), Color::white(), 1.0f, false);
    }
    composite_layer_rect(rgba, w, h, b.x0, b.y0, layer.data(), bw, bh, st.opacity, open ? nullptr : mask.data());
}

void draw_markers(const Node* n, const Mat2D& m, const SvgStyle& st, SvgContext& ctx, uint8_t* rgba, int w, int h) {
    std::vector<Subpath> polys;
    std::vector<std::vector<size_t>> ends;
    if (n->tag == "path") {
        // Finely divided, so that the first and last piece of a curve point along its tangent.
        parse_path_d(n->attr("d"), m.max_scale() * 64.0f, polys, &ends);
    } else if (n->tag == "line") {
        auto num = [&](std::string_view k) { float v = 0.0f; parse_float(n->attr(k), v); return v; };
        polys.push_back({{{num("x1"), num("y1")}, {num("x2"), num("y2")}}, false});
        ends = {{0, 1}};
    } else if (n->tag == "polyline" || n->tag == "polygon") {
        parse_path_d("M" + std::string(n->attr("points")) + (n->tag == "polygon" ? "Z" : ""), 1.0f, polys, &ends);
    }
    struct Vertex { float x, y; std::pair<float, float> in, out; };
    std::vector<Vertex> vs;
    for (size_t s = 0; s < polys.size(); ++s) {
        const auto& pts = polys[s].pts;
        const size_t cnt = pts.size();
        const bool closed = polys[s].closed;
        // Direction from or to the next different point, zero at an open end.
        auto toward = [&](size_t from, bool forward) -> std::pair<float, float> {
            for (size_t i = from, k = 1; k < cnt; ++k) {
                if (!closed && i == (forward ? cnt - 1 : 0)) break;
                i = forward ? (i + 1) % cnt : (i + cnt - 1) % cnt;
                float dx = pts[i].first - pts[from].first, dy = pts[i].second - pts[from].second;
                const float len = forward ? std::hypot(dx, dy) : -std::hypot(dx, dy);
                if (len != 0.0f) return {dx / len, dy / len};
            }
            return {0.0f, 0.0f};
        };
        auto add = [&](size_t i) { vs.push_back({pts[i].first, pts[i].second, toward(i, false), toward(i, true)}); };
        for (size_t i : ends[s]) add(i);
        if (closed) add(0);
    }
    for (size_t i = 0; i < vs.size(); ++i) {
        const Vertex& v = vs[i];
        const Node* mk = st.markers[i == 0 ? 0 : i + 1 == vs.size() ? 2 : 1];
        if (!mk) continue;
        const std::string_view orient = trim_view(mk->attr("orient"));
        float dx = 1.0f, dy = 0.0f, deg = 0.0f;
        if (ascii_istarts_with(orient, "auto")) {
            dx = v.in.first + v.out.first;
            dy = v.in.second + v.out.second;
            float len = std::hypot(dx, dy);
            if (len < 1e-6f) { dx = v.in.first; dy = v.in.second; len = std::hypot(dx, dy); } // turns back on itself
            if (len > 0.0f) { dx /= len; dy /= len; }
            else dx = 1.0f;
            if (i == 0 && ascii_ieq(orient, "auto-start-reverse")) { dx = -dx; dy = -dy; }
        } else if (parse_float(orient, deg)) {
            dx = std::cos(deg * kSvgPi / 180.0f);
            dy = std::sin(deg * kSvgPi / 180.0f);
        }
        draw_marker(mk, n, v.x, v.y, dx, dy, m, st, ctx, rgba, w, h);
    }
}

// Draws an <image>: of a data: URL, or what the page has loaded for it
void draw_image(const Node* n, const Mat2D& m, float opacity, SvgContext& ctx, uint8_t* rgba, int w, int h) {
    draw_picture(n, {svg_length(n, "x", ctx), svg_length(n, "y", ctx), svg_length(n, "width", ctx), svg_length(n, "height", ctx)}, m, opacity, ctx, rgba, w, h);
}

// Into a box, where a size of 0 is that of the picture
void draw_picture(const Node* n, const Rect& box, const Mat2D& m, float opacity, SvgContext& ctx, uint8_t* rgba, int w, int h) {
    const std::string_view href = trim_view(n->has_attr("href") ? n->attr("href") : n->attr("xlink:href"));
    auto& cached = ctx.images[n];
    if (!ascii_istarts_with(href, "data:")) {
        if (!(cached = n->media_image)) return;
        cached->stamp_paint();
    } else if (!cached) {
        cached = data_picture(href);
    }
    if (!cached->valid()) return;
    float iw = static_cast<float>(cached->width), ih = static_cast<float>(cached->height);
    const float x = box.x, y = box.y;
    float bw = box.w, bh = box.h;
    const bool has_w = bw > 0.0f, has_h = bh > 0.0f;
    if (!has_w) bw = has_h ? bh * iw / ih : iw;
    if (!has_h) bh = has_w ? bw * ih / iw : ih;
    if (!(bw > 0.0f) || !(bh > 0.0f)) return;

    if (!cached->natural.ratio) { iw = bw; ih = bh; }
    const Rect at = aspect_fit(n->attr("preserveaspectratio"), {x, y, bw, bh}, iw, ih);
    if (cached && cached->svg_doc) cached->svg_doc->use_fonts(ctx.fonts);
    const std::shared_ptr<Image> shown = svg_at_size(cached, at.w * std::hypot(m.a, m.b), at.h * std::hypot(m.c, m.d));
    const Image& img = *shown;
    PatternTile tile;
    tile.repeat = false;
    tile.premul = true;
    // Averages what is drawn much smaller
    auto side = [](float drawn, int full) { return std::clamp(static_cast<int>(std::ceil(drawn)), 1, full); };
    tile.w = side(at.w * std::hypot(m.a, m.b), img.width);
    tile.h = side(at.h * std::hypot(m.c, m.d), img.height);
    tile.rgba = area_downscale_premul(img.rgba.data(), img.width, img.height, false, tile.w, tile.h);
    Mat2D inv;
    if (tile.rgba.empty() || !m.mul(Mat2D{at.w / static_cast<float>(tile.w), 0, 0, at.h / static_cast<float>(tile.h), at.x, at.y}).invert(inv)) return;
    tile.px_to_tile = inv;
    const float x0 = std::max(x, at.x), y0 = std::max(y, at.y), x1 = std::min(x + bw, at.x + at.w), y1 = std::min(y + bh, at.y + at.h);
    raster_polys(rgba, w, h, rect_poly({x0, y0, x1 - x0, y1 - y0}, m), Color::white(), opacity, false, nullptr, &tile);
}

struct SvgPlace {
    Mat2D all, near; // from the units of an element to those around the root, and to those of its viewport
    SvgStyle st;
    bool shown = true, drawn = true;
    bool cut = false; // by something in the root
};

// Goes from the root with its matrix down to the element
SvgPlace place_in_svg(const Node* n, const Node* root, const Mat2D& root_to, const SvgStyle& st, SvgContext& ctx) {
    std::vector<const Node*> way;
    for (const Node* e = n; e; e = e == root ? nullptr : e->parent) way.push_back(e);
    std::reverse(way.begin(), way.end());
    size_t port = 0; // the viewport that is nearest
    for (size_t i = 1; i + 1 < way.size(); ++i) if (way[i]->tag == "svg") port = i;
    std::deque<SvgViewport> ports;
    SvgPlace p;
    p.st = st;
    for (size_t i = 0; i < way.size(); ++i) {
        const Node* e = way[i];
        SvgEffects fx;
        apply_svg_style(e, p.st, ctx, fx);
        p.shown = p.shown && !fx.display_none;
        for (const char* tag : {"defs", "symbol", "clippath", "mask", "pattern", "marker"}) p.drawn = p.drawn && e->tag != tag;
        p.cut = p.cut || (i > 0 && (fx.clipped() || !fx.mask.empty() || fx.mask_fill || !fx.filters.empty() || fx.opacity < 0.999f || (e->tag == "svg" && !fx.open)));
        Mat2D m = own_transform(e, ctx);
        if (i == 0 && e->tag == "svg") {
            m = root_to.mul(m);
        } else if (e->tag == "svg") {
            m = m.mul(Mat2D{1, 0, 0, 1, svg_length(e, "x", ctx, 0.0f), svg_length(e, "y", ctx, 0.0f)});
            m = m.mul(ports.emplace_back(ctx).enter(e, nullptr));
        }
        p.all = p.all.mul(m);
        p.near = i == port ? m : p.near.mul(m);
    }
    return p;
}

// Draws the picture that the layout has made of a <foreignObject>; it has the size of the whole <svg>
void draw_foreign(const Node* n, const Mat2D& m, float opacity, SvgContext& ctx, uint8_t* rgba, int w, int h) {
    const std::shared_ptr<Image> img = n->media_image;
    Mat2D inv;
    if (!img || !img->valid() || !ctx.active.empty() || !m.invert(inv) || !(ctx.content_w > 0.0f) || !(ctx.content_h > 0.0f)) return;
    PatternTile tile;
    tile.repeat = false;
    tile.premul = true;
    tile.w = img->width;
    tile.h = img->height;
    tile.rgba = area_downscale_premul(img->rgba.data(), img->width, img->height, false, tile.w, tile.h);
    const Mat2D to_picture = Mat2D{static_cast<float>(img->width) / ctx.content_w, 0, 0, static_cast<float>(img->height) / ctx.content_h, 0, 0}
                                 .mul(place_in_svg(n, ctx.svg_root, ctx.content, {}, ctx).all);
    tile.px_to_tile = to_picture.mul(inv);
    const Rect at{svg_length(n, "x", ctx), svg_length(n, "y", ctx), svg_length(n, "width", ctx), svg_length(n, "height", ctx)};
    raster_polys(rgba, w, h, rect_poly(at, m), Color::white(), opacity, false, nullptr, &tile);
}

void draw_svg_text(const SvgTextRun& run, const Node* site, const Mat2D& place, SvgContext& ctx, uint8_t* rgba, int w, int h) {
    const Mat2D m = run.turned() ? place.mul(run.turn()) : place;
    const SvgStyle& st = run.st;
    const SvgFont& f = st.font;
    if (!st.visible) return;
    // Upright text of one colour is as sharp as that of the page
    const float scale = m.scale_factor();
    const bool upright = std::fabs(m.b) < 1e-3f * scale && std::fabs(m.c) < 1e-3f * scale && m.a > 0.0f && std::fabs(m.a - m.d) < 0.01f * scale &&
                         std::fabs(scale - run.px) < 0.01f * scale;
    const bool plain = upright && !st.fill_grad && !st.has_stroke;
    const float eff_op = std::clamp(st.opacity * st.fill_opacity, 0.0f, 1.0f);
    const auto at = m.apply(run.x, run.y);
    std::vector<Subpath> shapes;
    auto glyphs = ctx.fonts->shape_text(run.text, f.family, run.glyph_px(), f.weight, f.italic, f.families.get());
    space_glyphs(glyphs, run.text, f.spacing, run.px);
    for (const ShapedGlyph& sg : glyphs) {
        const GlyphBitmap& g = ctx.fonts->glyph(sg.codepoint, f.family, run.glyph_px(), f.weight, f.italic, f.families.get());
        const float pen = sg.x + sg.dx;
        if (!plain && !g.color) {
            for (Subpath& sp : trace_glyph(g)) {
                for (auto& pt : sp.pts) pt = {run.x + (pen + pt.first) / run.px, run.y + (pt.second - sg.dy) / run.px};
                shapes.push_back(std::move(sp));
            }
            continue;
        }
        if (st.has_fill) blend_glyph(g, static_cast<int>(std::round(at.first + pen)) + g.bearing_x, static_cast<int>(std::round(at.second - sg.dy)) - g.bearing_y, st.fill, eff_op, rgba, w, h);
    }
    if (shapes.empty()) return;
    const FontMetrics fm = run.metrics(ctx);
    const Rect box{run.x, run.y - fm.ascent / run.px, run.w, (fm.ascent + fm.descent) / run.px};
    std::vector<Subpath> outline;
    if (st.has_stroke && st.stroke_w > 0.0f) {
        StrokeStyle line = st.line;
        line.width = st.stroke_w;
        outline = stroke_outline(shapes, line, m, {0, 0, w, h});
    }
    for (Subpath& sp : shapes) for (auto& pt : sp.pts) pt = m.apply(pt.first, pt.second);
    if (st.has_fill) paint_polys(rgba, w, h, shapes, site, st.fill_grad, st.fill, eff_op, false, place, box, st.current_color, ctx);
    if (!outline.empty()) paint_polys(rgba, w, h, outline, site, st.stroke_grad, st.stroke, st.opacity * st.stroke_opacity, false, place, box, st.current_color, ctx);
}

void render_svg_rec(const Node* n, const Mat2D& xf, SvgStyle st, SvgContext& ctx,
                    uint8_t* rgba, int w, int h, bool is_ref_root, uint8_t done) {
    if (!n || !n->is_element() || stack_low()) return;
    if (!ctx.active.empty() && !ctx.may_repeat(n)) return;

    if (!is_ref_root) {
        if (n->tag == "defs" || n->tag == "symbol" || n->tag == "title" || n->tag == "desc" ||
            n->tag == "metadata" || n->tag == "lineargradient" || n->tag == "radialgradient" ||
            n->tag == "clippath" || n->tag == "mask" || n->tag == "filter" || n->tag == "style" ||
            n->tag == "script" || n->tag == "pattern" || n->tag == "marker")
            return;
    }

    const SvgStyle orig_st = st;
    SvgEffects fx;
    apply_svg_style(n, st, ctx, fx);
    if (fx.display_none || fx.opacity <= 0.001f) return;

    Mat2D m = xf.mul(own_transform(n, ctx));

    if (!(done & kClipDone) && fx.clip_shape) {
        draw_clipped(clip_shape_edge(n, *fx.clip_shape, m, orig_st, st, ctx, is_ref_root), fx.clip_shape->even_odd, ctx, rgba, w, h,
                     [&](const Mat2D& shift, uint8_t* to, int tw, int th) { render_svg_rec(n, shift.mul(xf), orig_st, ctx, to, tw, th, is_ref_root, done | kClipDone); });
        return;
    }

    // SVG <clipPath> masking: clip offscreen layer & mask buffers tightly to element/clipPath bounding box
    if (!(done & kClipDone) && !fx.clip_path.empty()) {
        SvgStyle mst;
        if (const Node* cp = ctx.find_by_id(fx.clip_path); cp && cp->tag == "clippath" && inherit_in_place(cp, mst, ctx)) {
            mst.clip = true;
            Mat2D clip_xf = m;
            if (cp->has_attr("clippathunits") &&
                ascii_ieq(trim_view(cp->attr("clippathunits")), "objectBoundingBox")) {
                clip_xf = m.mul(box_units(object_bbox(n, m, ctx)));
            }
            int cx0 = 0, cy0 = 0, cw = w, ch = h;
            compute_clipped_layer_box(cp, clip_xf, ctx, w, h, 1.0f, true, cx0, cy0, cw, ch);
            int ex0 = 0, ey0 = 0, ew = w, eh = h;
            compute_clipped_layer_box(n, xf, ctx, w, h, st.stroke_w, is_ref_root, ex0, ey0, ew, eh);
            const int bx0 = std::max(cx0, ex0);
            const int by0 = std::max(cy0, ey0);
            const int bx1 = std::min(cx0 + cw, ex0 + ew);
            const int by1 = std::min(cy0 + ch, ey0 + eh);
            const int bw = bx1 - bx0;
            const int bh = by1 - by0;
            if (bw <= 0 || bh <= 0) return;
            const LayerScope scope(ctx, bw, bh);
            if (!scope.ok) return;

            std::vector<uint8_t> layer(static_cast<size_t>(bw) * static_cast<size_t>(bh) * 4u, 0);
            std::vector<uint8_t> mask(static_cast<size_t>(bw) * static_cast<size_t>(bh) * 4u, 0);
            const Mat2D shift{1.0f, 0.0f, 0.0f, 1.0f, -static_cast<float>(bx0), -static_cast<float>(by0)};
            if (const ActiveRef ref(ctx, cp, n); ref.ok) render_svg_rec(cp, shift.mul(clip_xf), mst, ctx, mask.data(), bw, bh, true, kAllDone & ~kClipDone);
            else return;
            render_svg_rec(n, shift.mul(xf), orig_st, ctx, layer.data(), bw, bh, is_ref_root, done | kClipDone);
            composite_layer_rect(rgba, w, h, bx0, by0, layer.data(), bw, bh, 1.0f, mask.data());
            return;
        }
    }

    if (!(done & kMaskDone) && !fx.mask.empty()) {
        const Node* mk = ctx.find_by_id(fx.mask);
        if (mk && mk->tag == "mask") {
            render_masked(n, xf, orig_st, ctx, rgba, w, h, is_ref_root, done, mk, fx.mask_mode, m);
            return;
        }
    }
    if (!(done & kMaskDone) && fx.mask_fill) {
        const Rect fill = object_bbox(n, m, ctx, is_ref_root), stroke = stroke_bbox(n, orig_st, m.max_scale(), ctx, is_ref_root);
        const auto& clips = fx.mask_fill->clips;
        const auto& layers = fx.mask_fill->images;
        const Rect view{0.0f, 0.0f, ctx.vb_w, ctx.vb_h};
        PixelRect b{0, 0, w, h};
        const bool bound = std::find(clips.begin(), clips.end(), FillBox::None) == clips.end() && std::all_of(layers.begin(), layers.end(), [](const FillImage& i) { return i.element.empty(); });
        if (bound) b = path_bounds(rect_poly(stroke, m)).intersect(b);
        if (b.empty()) return;
        const int bw = b.x1 - b.x0, bh = b.y1 - b.y0;
        const LayerScope scope(ctx, bw, bh, 2);
        if (!scope.ok) return;
        const Mat2D shift{1.0f, 0.0f, 0.0f, 1.0f, -static_cast<float>(b.x0), -static_cast<float>(b.y0)}, to = shift.mul(m);
        std::vector<uint8_t> layer(static_cast<size_t>(bw) * static_cast<size_t>(bh) * 4u), mask(layer.size());
        Rect all = stroke;
        if (Mat2D from; to.invert(from)) {
            Bounds seen;
            const std::vector<Subpath> edge = rect_poly({0.0f, 0.0f, static_cast<float>(bw), static_cast<float>(bh)}, from);
            for (const auto& [x, y] : edge[0].pts) seen.add(Bounds{x, y, x, y});
            all = {seen.x0, seen.y0, seen.x1 - seen.x0, seen.y1 - seen.y0};
        }
        const float v[6] = {to.a, to.b, to.c, to.d, to.e, to.f};
        const std::vector<MaskPicture> pictures = mask_pictures(n, *fx.mask_fill, fill, to, st.current_color, ctx, bw, bh);
        const bool masked = std::any_of(layers.begin(), layers.end(), [&](const FillImage& i) { return i.element.empty() || pictures[static_cast<size_t>(&i - layers.data())].image; });
        if (masked) draw_svg_mask_layers(*fx.mask_fill, pictures, stroke, fill, view, all, st.font.size, v, mask.data(), bw, bh);
        render_svg_rec(n, shift.mul(xf), orig_st, ctx, layer.data(), bw, bh, is_ref_root, done | kClipDone | kMaskDone);
        composite_layer_rect(rgba, w, h, b.x0, b.y0, layer.data(), bw, bh, 1.0f, masked ? mask.data() : nullptr);
        return;
    }
    std::vector<FilterUse> filters;
    if (!(done & kFilterDone)) filters = filters_of(fx, ctx);

    // SVG group / container opacity: clip offscreen buffer tightly to container bounding box
    const bool is_container = (n->tag == "g" || n->tag == "svg" || n->tag == "use" ||
                               n->tag == "symbol" || n->tag == "a" || !n->children.empty());
    if (!(done & kOpacityDone) && fx.opacity < 0.999f) {
        if (is_container || !filters.empty()) {
            int bx0 = 0, by0 = 0, bw = w, bh = h;
            compute_clipped_layer_box(n, xf, ctx, w, h, st.stroke_w, is_ref_root, bx0, by0, bw, bh);
            if (bw <= 0 || bh <= 0) return;
            const LayerScope scope(ctx, bw, bh);
            if (!scope.ok) return;
            std::vector<uint8_t> gbuf(static_cast<size_t>(bw) * static_cast<size_t>(bh) * 4u, 0);
            SvgStyle child_st = orig_st;
            child_st.opacity = 1.0f;
            const Mat2D shift{1.0f, 0.0f, 0.0f, 1.0f, -static_cast<float>(bx0), -static_cast<float>(by0)};
            render_svg_rec(n, shift.mul(xf), child_st, ctx, gbuf.data(), bw, bh, is_ref_root,
                           done | kClipDone | kMaskDone | kOpacityDone);
            composite_layer_rect(rgba, w, h, bx0, by0, gbuf.data(), bw, bh, orig_st.opacity * fx.opacity);
            return;
        }
        st.opacity *= fx.opacity;
    }
    if (!filters.empty()) {
        render_filtered(n, xf, orig_st, ctx, rgba, w, h, is_ref_root, filters, filters.size(), m, st.current_color);
        return;
    }

    auto attr_f = [&](std::string_view k, float def = 0.0f) { return svg_length(n, k, ctx, def); };

    SvgViewport viewport(ctx);
    if (n->tag == "use") {
        std::string_view href = n->has_attr("href") ? n->attr("href") : n->attr("xlink:href");
        std::string_view rid = extract_ref_id(href);
        const Node* ref = ctx.find_by_id(rid);
        if (const ActiveRef followed(ctx, ref, n); ref && followed.ok && (!st.clip || (clips(*ref) && ref->tag != "use"))) {
            float ux = attr_f("x"), uy = attr_f("y");
            if (ref->tag == "svg") ux += svg_length(ref, "x", ctx, 0.0f), uy += svg_length(ref, "y", ctx, 0.0f);
            Mat2D um = (ux != 0.0f || uy != 0.0f) ? m.mul(Mat2D{1, 0, 0, 1, ux, uy}) : m;
            const Mat2D at = um;
            SvgEffects of;
            const bool framed = ref->tag == "symbol" || ref->tag == "svg";
            if (framed) {
                um = um.mul(viewport.enter(ref, n));
                SvgStyle own = st;
                apply_svg_style(ref, own, ctx, of);
            }
            if (!framed || of.open) render_svg_rec(ref, um, st, ctx, rgba, w, h, true, 0);
            else draw_in_port(ref, viewport.port, at, um, st.stroke_w, ctx, rgba, w, h, [&](const Mat2D& shift, uint8_t* to, int tw, int th) {
                render_svg_rec(ref, shift.mul(um), st, ctx, to, tw, th, true, 0);
            });
        }
        return;
    }

    // Nested <svg> element (other than the root <svg> already transformed)
    if (n->tag == "svg" && n != ctx.svg_root && !is_ref_root) {
        float nx = attr_f("x"), ny = attr_f("y");
        if (nx != 0.0f || ny != 0.0f) m = m.mul(Mat2D{1, 0, 0, 1, nx, ny});
        const Mat2D at = m;
        m = m.mul(viewport.enter(n, nullptr));
        if (!fx.open) {
            draw_in_port(n, viewport.port, at, m, st.stroke_w, ctx, rgba, w, h, [&](const Mat2D& shift, uint8_t* to, int tw, int th) {
                for (const auto& ch : n->children) render_svg_rec(ch.get(), shift.mul(m), st, ctx, to, tw, th, false, 0);
            });
            return;
        }
    }

    float scale = m.scale_factor();
    std::vector<Subpath> polys;

    if (st.visible) {
        if (n->tag == "image") {
            if (!ctx.active.empty()) ctx.add_repeated_area(static_cast<float>(w), static_cast<float>(h));
            draw_image(n, m, st.opacity, ctx, rgba, w, h);
            return;
        }
        if (n->tag == "foreignobject" && ctx.has_box) return draw_foreign(n, m, st.opacity, ctx, rgba, w, h);
        if (n->tag == "text" && ctx.fonts) {
            for (const SvgTextRun& run : SvgTextLayout(ctx, scale).runs(n, st)) draw_svg_text(run, n, m, ctx, rgba, w, h);
            return;
        }
        polys = shape_outline(n, scale, ctx);

        if (!polys.empty()) {
            float bx0 = 0, by0 = 0, bx1 = 0, by1 = 0;
            if ((st.has_fill && st.fill_grad) || (st.has_stroke && st.stroke_grad)) {
                compute_polys_bbox(polys, bx0, by0, bx1, by1);
            }

            std::vector<Subpath> outline;
            if (st.has_stroke && st.stroke_w > 0.0f) {
                st.line.width = st.stroke_w;
                // Dashes are in the units that the author gave the path
                if (float all = 0.0f; !st.line.dash.empty() && parse_float(n->attr("pathlength"), all) && all > 0.0f) {
                    const float k = PathTrack(polys).length() / all;
                    for (float& d : st.line.dash) d *= k;
                    st.line.dash_offset *= k;
                }
                outline = stroke_outline(polys, st.line, m, {0, 0, w, h});
            }

            for (auto& sp : polys)
                for (auto& pt : sp.pts) pt = m.apply(pt.first, pt.second);

            if (st.has_fill && n->tag != "line") {
                paint_polys(rgba, w, h, polys, n, st.fill_grad, st.fill, st.opacity * st.fill_opacity, st.evenodd,
                            m, {bx0, by0, bx1 - bx0, by1 - by0}, st.current_color, ctx);
            }
            if (st.has_stroke && st.stroke_w > 0.0f) {
                paint_polys(rgba, w, h, outline, n, st.stroke_grad, st.stroke, st.opacity * st.stroke_opacity, false,
                            m, {bx0, by0, bx1 - bx0, by1 - by0}, st.current_color, ctx);
            }
            if (st.markers[0] || st.markers[1] || st.markers[2])
                draw_markers(n, m, st, ctx, rgba, w, h);
        }
    }

    for (const auto& ch : n->children)
        if (!st.clip || clips(*ch)) render_svg_rec(ch.get(), m, st, ctx, rgba, w, h, false, 0);
}

} // namespace

size_t svg_picture_bytes() { return std::max<size_t>(4u << 20, active_memory_profile().image_cache_bytes / 8); }

void fit_svg_picture(float& w, float& h) {
    static constexpr double kMaxSide = 16384.0; // of a texture
    const double dw = std::clamp(std::round(static_cast<double>(w)), 1.0, 1e9), dh = std::clamp(std::round(static_cast<double>(h)), 1.0, 1e9);
    const double k = std::min({1.0, std::sqrt(static_cast<double>(svg_picture_bytes() / 4) / (dw * dh)), kMaxSide / std::max(dw, dh)});
    w = static_cast<float>(k < 1.0 ? std::max(1.0, std::floor(dw * k)) : dw);
    h = static_cast<float>(k < 1.0 ? std::max(1.0, std::floor(dh * k)) : dh);
}

namespace {

// The geometry of a subtree in pixels; empty if it has no bounds
Bounds shape_bounds(const Node* n, const Mat2D& xf, SvgContext& ctx, bool is_ref_root) {
    bool bounded = true, any = false;
    Bounds b;
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    estimate_svg_bbox_rec(n, xf, ctx, bounded, any, x0, y0, x1, y1, 0.0f, is_ref_root, 1.0f);
    if (bounded && any) b = {x0, y0, x1, y1};
    return b;
}

// What a subtree paints, with strokes, clips and filters. With `bare` only its shapes and their strokes, exactly
Bounds painted_bounds(const Node* n, const Mat2D& xf, SvgStyle st, SvgContext& ctx, bool is_ref_root, bool bare) {
    Bounds all;
    if (!n->is_element() || stack_low() || (!ctx.active.empty() && !ctx.may_repeat(n))) return all;
    const bool group = n->tag == "g" || n->tag == "a" || n->tag == "switch" || n->tag == "svg" || (is_ref_root && (n->tag == "symbol" || (bare && n->tag == "clippath")));
    const bool shape = n->tag == "path" || n->tag == "rect" || n->tag == "circle" || n->tag == "ellipse" || n->tag == "line" ||
                       n->tag == "polygon" || n->tag == "polyline" || n->tag == "text" || n->tag == "image" || n->tag == "foreignobject";
    if (!group && !shape && n->tag != "use") return all;
    SvgEffects fx;
    const SvgStyle outer = st;
    apply_svg_style(n, st, ctx, fx);
    if (fx.display_none || (fx.opacity <= 0.001f && !bare)) return all;
    Mat2D m = xf.mul(own_transform(n, ctx));
    const Mat2D own = m;
    const auto cut_by_port = [&](const Rect& port, const Mat2D& at) {
        if (bare) return;
        const std::vector<Subpath> edge = rect_poly(port, at);
        Bounds b;
        for (const auto& [x, y] : edge[0].pts) b.add(Bounds{x, y, x, y});
        all.cut(b);
    };
    SvgViewport viewport(ctx);
    if (shape && bare) {
        std::vector<Subpath> polys = shape_outline(n, m.scale_factor(), ctx);
        if (!polys.empty() && st.has_stroke && st.stroke_w > 0.0f) {
            constexpr int kAll = 1 << 24;
            StrokeStyle line = st.line;
            line.width = st.stroke_w;
            line.dash.clear();
            for (const Subpath& sp : stroke_outline(polys, line, m, {-kAll, -kAll, kAll, kAll})) for (const auto& [x, y] : sp.pts) all.add(Bounds{x, y, x, y});
        }
        for (const Subpath& sp : polys) for (const auto& pt : sp.pts) { const auto [x, y] = m.apply(pt.first, pt.second); all.add(Bounds{x, y, x, y}); }
        if (polys.empty()) {
            if (const Rect box = object_bbox(n, m, ctx); !box.empty()) polys = rect_poly(box, m);
            for (const Subpath& sp : polys) for (const auto& [x, y] : sp.pts) all.add(Bounds{x, y, x, y});
        }
        return all;
    }
    if (shape) {
        if (!st.visible || (!st.has_fill && !st.has_stroke && n->tag != "image" && n->tag != "foreignobject")) return all;
        all = shape_bounds(n, xf, ctx, is_ref_root);
        const float more = 1.0f + (st.has_stroke ? st.stroke_w * m.scale_factor() : 0.0f);
        if (!all.empty()) all.grow(more, more);
    } else if (n->tag == "use") {
        const Node* ref = ctx.find_by_id(extract_ref_id(n->has_attr("href") ? n->attr("href") : n->attr("xlink:href")));
        if (const ActiveRef followed(ctx, ref, n); ref && followed.ok) {
            const bool framed = ref->tag == "symbol" || ref->tag == "svg";
            m = m.mul(Mat2D{1, 0, 0, 1, svg_length(n, "x", ctx), svg_length(n, "y", ctx)});
            if (ref->tag == "svg") m = m.mul(Mat2D{1, 0, 0, 1, svg_length(ref, "x", ctx), svg_length(ref, "y", ctx)});
            const Mat2D at = m;
            if (framed) m = m.mul(viewport.enter(ref, n));
            all = painted_bounds(ref, m, st, ctx, true, bare);
            SvgEffects of;
            SvgStyle inner = st;
            if (framed) apply_svg_style(ref, inner, ctx, of);
            if (framed && !of.open) cut_by_port(viewport.port, at);
        }
    } else {
        if (n->tag == "svg" && n != ctx.svg_root && !is_ref_root) {
            m = m.mul(Mat2D{1, 0, 0, 1, svg_length(n, "x", ctx), svg_length(n, "y", ctx)});
            const Mat2D at = m;
            m = m.mul(viewport.enter(n, nullptr));
            for (const auto& ch : n->children) all.add(painted_bounds(ch.get(), m, st, ctx, false, bare));
            if (!fx.open) cut_by_port(viewport.port, at);
        } else {
            for (const auto& ch : n->children) all.add(painted_bounds(ch.get(), m, st, ctx, false, bare));
        }
    }
    if (all.empty() || bare) return all;
    for (const FilterUse& use : filters_of(fx, ctx)) {
        if (use.node) {
            const Rect box = object_bbox(n, own, ctx);
            const PixelRect area = svg_filter_area(*use.node, {own, box.x, box.y, box.w, box.h, ctx.vb_w, ctx.vb_h, st.current_color});
            all = {static_cast<float>(area.x0), static_cast<float>(area.y0), static_cast<float>(area.x1), static_cast<float>(area.y1)};
        } else if (const float out = filter_outset(*use.ops) * own.max_scale(); out > 0.0f) {
            all.grow(out, out);
        }
    }
    if (fx.clip_shape) {
        Bounds left;
        for (const Subpath& sp : clip_shape_edge(n, *fx.clip_shape, own, outer, st, ctx, is_ref_root)) for (const auto& [x, y] : sp.pts) left.add(Bounds{x, y, x, y});
        all.cut(left);
    }
    if (const Node* cp = fx.clip_path.empty() ? nullptr : ctx.find_by_id(fx.clip_path); cp && cp->tag == "clippath") {
        const bool of_box = ascii_ieq(trim_view(cp->attr("clippathunits")), "objectBoundingBox");
        all.cut(shape_bounds(cp, of_box ? own.mul(box_units(object_bbox(n, own, ctx))) : own, ctx, true));
    }
    return all;
}

Rect stroke_bbox(const Node* n, const SvgStyle& outer, float scale, SvgContext& ctx, bool inside) {
    const float k = std::max(1e-3f, scale);
    const Node* const before = std::exchange(ctx.bare, n);
    const Bounds b = painted_bounds(n, Mat2D{k, 0, 0, k, 0, 0}, outer, ctx, inside, true); // in pixels, for the curves
    ctx.bare = before;
    return b.empty() ? Rect{} : Rect{b.x0 / k, b.y0 / k, (b.x1 - b.x0) / k, (b.y1 - b.y0) / k};
}

// The size of a picture, and what painting starts with
struct SvgPicture {
    int w = 0, h = 0;
    Rect view; // the viewBox, empty without one
    SvgReach reach;
    NaturalSize natural;
    Mat2D xf;
    SvgStyle style;
    SvgContext ctx;

    // The matrix of the root for the exact size, not that of a picture
    Mat2D exact(const SvgView& in) const {
        if (!(in.w > 0.0f) || !(in.h > 0.0f)) return {};
        if (view.empty()) return {in.colors.zoom, 0, 0, in.colors.zoom, 0, 0};
        const Rect fit = aspect_fit(in.svg->attr("preserveaspectratio"), {0.0f, 0.0f, in.w, in.h}, view.w, view.h);
        const float sx = fit.w / view.w, sy = fit.h / view.h;
        return {sx, 0, 0, sy, fit.x - view.x * sx, fit.y - view.y * sy};
    }

    bool set_up(const Node* svg_node, int target_w, int target_h, const SvgColors& colors, FontEngine* fonts,
                const std::shared_ptr<const CustomPropMap>& vars, bool as_image, bool open) {
        if (!svg_node || !svg_node->is_element()) return false;
        float vbx = 0, vby = 0, vbw = 0, vbh = 0;
        bool has_vb = svg_node->has_attr("viewbox") && parse_viewbox(svg_node->attr("viewbox"), vbx, vby, vbw, vbh);
        if (!has_vb) {
            for (const auto& ch : svg_node->children) {
                if (ch->is_element() && ch->tag == "g" && ch->has_attr("viewbox") &&
                    parse_viewbox(ch->attr("viewbox"), vbx, vby, vbw, vbh)) {
                    has_vb = true;
                    break;
                }
            }
        }

        if (has_vb) view = {vbx, vby, vbw, vbh};

        float attr_w = 0, attr_h = 0;
        bool has_aw = svg_node->has_attr("width") && parse_svg_px_length(svg_node->attr("width"), attr_w) && attr_w > 0.0f;
        bool has_ah = svg_node->has_attr("height") && parse_svg_px_length(svg_node->attr("height"), attr_h) && attr_h > 0.0f;

        natural = {has_aw, has_ah, has_aw && has_ah};
        const float vb_ratio = has_vb && ascii_lower(trim_view(svg_node->attr("preserveaspectratio"))).find("none") == std::string::npos ? vbw / vbh : 0.0f;
        if (as_image && !natural.ratio) { // CSS Images 3, 5.2, with 300x150 for what is missing
            natural.ratio = vb_ratio > 0.0f;
            if (natural.ratio && !has_aw && !has_ah) {
                attr_w = std::min(300.0f, 150.0f * vb_ratio);
                attr_h = attr_w / vb_ratio;
            } else {
                if (!has_aw) attr_w = natural.ratio ? attr_h * vb_ratio : 300.0f;
                if (!has_ah) attr_h = natural.ratio ? attr_w / vb_ratio : 150.0f;
                natural.w = natural.h = natural.ratio;
            }
            natural.w |= has_aw;
            natural.h |= has_ah;
        }

        if (!has_vb) { // user units are pixels of the box; a picture with a size of its own is scaled
            vbw = has_aw && (as_image || target_w <= 0) ? attr_w : target_w > 0 ? static_cast<float>(target_w) / colors.zoom : as_image ? attr_w : 24.0f;
            vbh = has_ah && (as_image || target_h <= 0) ? attr_h : target_h > 0 ? static_cast<float>(target_h) / colors.zoom : as_image ? attr_h : 24.0f;
        }

        float fw = static_cast<float>(target_w), fh = static_cast<float>(target_h);
        if (target_w <= 0 && target_h <= 0 && as_image) {
            fw = attr_w;
            fh = attr_h;
        } else if (target_w <= 0 && target_h <= 0) {
            fw = has_aw ? attr_w : has_ah && has_vb ? attr_h * vbw / vbh : vbw;
            fh = has_ah ? attr_h : has_aw && has_vb ? attr_w * vbh / vbw : vbh;
        } else if (target_h <= 0) {
            fh = fw * vbh / vbw;
        } else if (target_w <= 0) {
            fw = fh * vbw / vbh;
        }
        fit_svg_picture(fw, fh);
        w = static_cast<int>(fw);
        h = static_cast<int>(fh);

        // The sizes of a picture stand in for a viewBox that it does not have, and are stretched
        const std::string_view par = as_image && !has_vb ? std::string_view("none") : std::string_view(svg_node->attr("preserveaspectratio"));
        const Rect at = aspect_fit(par, {0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h)}, vbw, vbh);
        const float sx = at.w / vbw, sy = at.h / vbh;
        xf = Mat2D{sx, 0, 0, sy, at.x - vbx * sx, at.y - vby * sy};

        ctx.svg_root = svg_node;
        ctx.fonts = fonts;
        ctx.has_box = !as_image;
        ctx.content = xf;
        ctx.content_w = static_cast<float>(w);
        ctx.content_h = static_cast<float>(h);
        ctx.values = colors.values.p.get();
        ctx.vars = vars;
        ctx.vb_w = vbw;
        ctx.vb_h = vbh;
        ctx.canvas_px = static_cast<int64_t>(w) * h;
        const Node* dr = svg_node;
        while (dr->parent) dr = dr->parent;
        ctx.doc_root = dr;
        ctx.index_tree(svg_node, true);

        style.vars = vars;
        style.current_color = colors.current;
        style.fill = colors.fill_is_current ? colors.current : colors.fill;
        style.has_fill = !style.fill.transparent();
        style.fill_is_current = colors.fill_is_current;
        if (!open || w != target_w || h != target_h) return true;
        // Beyond the box as far as there is memory for it
        const Bounds all = painted_bounds(svg_node, xf, style, ctx, false);
        ctx.repeated = 0;
        ctx.bbox_visits = 0;
        if (all.empty()) return true;
        const auto beyond = [](float v) { return static_cast<int>(std::ceil(std::clamp(v, 0.0f, 1e6f))); };
        reach = {beyond(-all.x0), beyond(-all.y0), beyond(all.x1 - fw), beyond(all.y1 - fh)};
        const auto fits = [&] {
            const float aw = static_cast<float>(w + reach.left + reach.right), ah = static_cast<float>(h + reach.top + reach.bottom);
            float pw = aw, ph = ah;
            fit_svg_picture(pw, ph);
            return pw == aw && ph == ah;
        };
        while (reach != SvgReach{} && !fits()) reach = {reach.left / 2, reach.top / 2, reach.right / 2, reach.bottom / 2};
        w += reach.left + reach.right;
        h += reach.top + reach.bottom;
        xf = Mat2D{1, 0, 0, 1, static_cast<float>(reach.left), static_cast<float>(reach.top)}.mul(xf);
        ctx.canvas_px = static_cast<int64_t>(w) * h;
        return true;
    }
};

} // namespace

bool rasterize_svg_node(const Node* svg_node, int target_w, int target_h, const SvgColors& colors,
                        Image& out, FontEngine* fonts, const std::shared_ptr<const CustomPropMap>& vars, bool as_image, bool open) {
    const DarkScheme use_scheme(colors.dark);
    SvgPicture p;
    if (!p.set_up(svg_node, target_w, target_h, colors, fonts, vars, as_image, open)) return false;
    out.width = p.w;
    out.height = p.h;
    out.svg_reach = p.reach;
    out.natural = p.natural;
    out.rgba.assign(static_cast<size_t>(p.w) * static_cast<size_t>(p.h) * 4u, 0);
    render_svg_rec(svg_node, p.xf, p.style, p.ctx, out.rgba.data(), p.w, p.h);
    return true;
}

void apply_svg_filter_ref(const SvgFilterRef& ref, const Affine& to_px, const Rect& box, uint8_t* rgba, int w, int h) {
    if (!ref.filter) return;
    SvgContext ctx;
    ctx.svg_root = ref.filter.get();
    ctx.vb_w = box.w;
    ctx.vb_h = box.h;
    ctx.canvas_px = static_cast<int64_t>(w) * static_cast<int64_t>(h);
    ctx.index_tree(ctx.svg_root, true);
    SvgFilterFrame frame{to_px.mul(Mat2D{1, 0, 0, 1, box.x, box.y}), 0.0f, 0.0f, box.w, box.h, box.w, box.h, ref.current};
    frame.picture = [&](const Node& image, const Rect& at, std::vector<uint8_t>& to) {
        draw_filter_image(image, at, frame.to_px, ref.current, ctx, to.data(), w, h);
    };
    apply_svg_filter(*ref.filter, frame, rgba, w, h, true);
}

std::shared_ptr<Image> draw_svg_mask(const SvgMaskUse& use, FontEngine* fonts, Rect& at) {
    const Node* mk = use.mask;
    if (!mk || !mk->is_element() || (mk->tag != "mask" && mk->tag != "clippath") || use.limit.empty()) return nullptr;
    SvgContext ctx;
    ctx.svg_root = mk;
    for (const Node* p = mk->parent; p; p = p->parent) if (p->is_element() && p->tag == "svg") ctx.svg_root = p;
    ctx.fonts = fonts;
    ctx.vars = use.vars;
    // Percentages are of the viewport around the <mask>
    const Node* top = ctx.svg_root;
    float x = 0, y = 0;
    if (!top->has_attr("viewbox") || !parse_viewbox(top->attr("viewbox"), x, y, ctx.vb_w, ctx.vb_h)) {
        ctx.vb_w = 300.0f;
        ctx.vb_h = 150.0f;
        ctx.vb_w = svg_length(top, "width", ctx, ctx.vb_w);
        ctx.vb_h = svg_length(top, "height", ctx, ctx.vb_h);
    }
    float w = use.limit.w, h = use.limit.h;
    fit_svg_picture(w, h);
    const float k = std::min({1.0f, w / use.limit.w, h / use.limit.h});
    ctx.canvas_px = static_cast<int64_t>(w) * static_cast<int64_t>(h);
    ctx.index_tree(mk, true);
    const auto px = [&](float v) { return static_cast<int>(std::clamp(v * k, -1e6f, 1e6f)); };
    PixelRect b{px(std::floor(use.limit.x)), px(std::floor(use.limit.y)), px(std::ceil(use.limit.x + use.limit.w)), px(std::ceil(use.limit.y + use.limit.h))};
    auto out = std::make_shared<Image>();
    if (mk->tag == "clippath") {
        SvgStyle st;
        st.vars = ctx.vars;
        if (!inherit_in_place(mk, st, ctx)) return out;
        st.clip = true;
        Mat2D xf{k, 0.0f, 0.0f, k, 0.0f, 0.0f};
        if (ascii_ieq(trim_view(mk->attr("clippathunits")), "objectBoundingBox")) xf = xf.mul(box_units(use.box));
        if (Bounds s = shape_bounds(mk, xf, ctx, true); !s.empty()) {
            s.cut({static_cast<float>(b.x0), static_cast<float>(b.y0), static_cast<float>(b.x1), static_cast<float>(b.y1)});
            if (s.empty()) return nullptr;
            b = {static_cast<int>(std::floor(s.x0)), static_cast<int>(std::floor(s.y0)), static_cast<int>(std::ceil(s.x1)), static_cast<int>(std::ceil(s.y1))};
        }
        const int bw = b.x1 - b.x0, bh = b.y1 - b.y0;
        const LayerScope scope(ctx, bw, bh);
        if (bw <= 0 || bh <= 0 || !scope.ok) return nullptr;
        out->rgba.assign(static_cast<size_t>(bw) * static_cast<size_t>(bh) * 4u, 0);
        render_svg_rec(mk, Mat2D{1.0f, 0.0f, 0.0f, 1.0f, -static_cast<float>(b.x0), -static_cast<float>(b.y0)}.mul(xf), st, ctx, out->rgba.data(), bw, bh, true, kAllDone & ~kClipDone);
    } else if (!draw_mask(mk, nullptr, use.box, {k, 0.0f, 0.0f, k, 0.0f, 0.0f}, use.mode, use.current, ctx, b, out->rgba)) return nullptr;
    out->width = b.x1 - b.x0;
    out->height = b.y1 - b.y0;
    at = {static_cast<float>(b.x0) / k, static_cast<float>(b.y0) / k, static_cast<float>(out->width) / k, static_cast<float>(out->height) / k};
    return out;
}

SvgReach svg_reach(const Node* svg_node, int target_w, int target_h, const SvgColors& colors, FontEngine* fonts,
                   const std::shared_ptr<const CustomPropMap>& vars) {
    SvgPicture p;
    return p.set_up(svg_node, target_w, target_h, colors, fonts, vars, false, true) ? p.reach : SvgReach{};
}

bool svg_geometry(const Node* n, SvgAsk ask, float at, const SvgView& in, FontEngine* fonts, std::vector<float>& out) {
    SvgPicture p;
    const int tw = static_cast<int>(std::lround(std::min(in.w, 1e6f))), th = static_cast<int>(std::lround(std::min(in.h, 1e6f)));
    if (!p.set_up(in.svg, tw, th, in.colors, fonts, in.vars, false, false)) return false;
    if (ask == SvgAsk::Length || ask == SvgAsk::Point) {
        const PathTrack track(shape_outline(n, 16.0f, p.ctx));
        if (ask == SvgAsk::Length) {
            out = {track.length()};
        } else {
            const PathTrack::Place place = track.at(std::clamp(at, 0.0f, track.length()));
            out = {place.x, place.y};
        }
        return true;
    }

    const SvgPlace place = place_in_svg(n, in.svg, p.exact(in), p.style, p.ctx);
    const Mat2D all = place.all, near = place.near;
    const bool shown = in.shown && place.shown, drawn = shown && place.drawn;
    const auto add = [&](const Mat2D& m) { out.insert(out.end(), {m.a, m.b, m.c, m.d, m.e, m.f}); };
    if (ask == SvgAsk::Matrix) {
        add(near);
        return true;
    }
    if (ask == SvgAsk::ScreenMatrix) {
        add(all);
        return true;
    }

    Rect box;
    const Node* text = n;
    while (text && is_text_part(text)) text = text->parent;
    if (text && (!text->is_element() || text->tag != "text")) text = nullptr;
    if (shown && text && fonts) {
        const float scale = std::max(1e-3f, all.scale_factor());
        bool any = false;
        const auto inside = [&](const Node* e) {
            while (e && e != n && e != text) e = e->parent;
            return e == n;
        };
        for (const SvgTextRun& run : SvgTextLayout(p.ctx, scale).characters(text, svg_style_of(text, p.ctx))) {
            if (!inside(run.of)) continue;
            const FontMetrics fm = run.metrics(p.ctx);
            const float up = fm.ascent / run.px, down = fm.descent / run.px;
            const Mat2D turn = run.turn();
            const float affine[6] = {turn.a, turn.b, turn.c, turn.d, turn.e, turn.f};
            const Rect extent = Planar(affine).bounds({run.x, run.y - up, run.w, up + down});
            if (ask == SvgAsk::Text) {
                float units = 0.0f; // of UTF-16
                for (const char c : run.text) units += (static_cast<uint8_t>(c) & 0xC0u) == 0x80u ? 0.0f : static_cast<uint8_t>(c) >= 0xF0u ? 2.0f : 1.0f;
                const auto end = turn.apply(run.x + run.w, run.y);
                out.insert(out.end(), {units, run.w, run.x, run.y, end.first, end.second, extent.x, extent.y, extent.w, extent.h, std::atan2(run.sin, run.cos) * 180.0f / kSvgPi});
            }
            if (!any) box = extent;
            else {
                const float x = std::min(box.x, extent.x), y = std::min(box.y, extent.y);
                box = {x, y, std::max(box.x + box.w, extent.x + extent.w) - x, std::max(box.y + box.h, extent.y + extent.h) - y};
            }
            any = true;
        }
    } else if (shown && !text) {
        box = object_bbox(n, all, p.ctx, true);
    }
    if (ask == SvgAsk::Text) return true;
    if (ask == SvgAsk::ScreenBox) {
        if (!shown || !drawn) return false;
        add(all);
    }
    out.insert(out.end(), {box.x, box.y, box.w, box.h});
    return true;
}

namespace {

// What paints, in this order, and where. Groups are their elements
struct PaintedPart { const Node* node; Rect area; };
void list_painted(const Node* n, const Mat2D& xf, SvgStyle st, SvgContext& ctx, std::vector<PaintedPart>& out) {
    if (!n->is_element() || stack_low()) return;
    if (n->tag != "g" && n->tag != "a" && n->tag != "switch" && n->tag != "svg") {
        const Bounds b = painted_bounds(n, xf, st, ctx, false, false);
        if (!b.empty() || n->tag == "foreignobject") out.push_back({n, b.empty() ? Rect{} : Rect{b.x0, b.y0, b.x1 - b.x0, b.y1 - b.y0}});
        return;
    }
    SvgEffects fx;
    apply_svg_style(n, st, ctx, fx);
    if (fx.display_none) return;
    Mat2D m = xf.mul(own_transform(n, ctx));
    SvgViewport viewport(ctx);
    if (n->tag == "svg" && n != ctx.svg_root) m = m.mul(Mat2D{1, 0, 0, 1, svg_length(n, "x", ctx), svg_length(n, "y", ctx)}).mul(viewport.enter(n, nullptr));
    for (const auto& ch : n->children) list_painted(ch.get(), m, st, ctx, out);
}

} // namespace

std::vector<SvgForeign> svg_foreign_objects(const SvgView& in, FontEngine* fonts) {
    std::vector<SvgForeign> out;
    walk_nodes(in.svg, true, [&](const Node* n) {
        if (!n->is_element() || n->tag != "foreignobject") return true;
        out.push_back({n, {}, {}, false});
        return false;
    }, false);
    if (out.empty()) return out;
    SvgPicture p;
    if (!p.set_up(in.svg, static_cast<int>(std::lround(std::min(in.w, 1e6f))), static_cast<int>(std::lround(std::min(in.h, 1e6f))), in.colors, fonts, in.vars, false, false)) return {};
    std::erase_if(out, [&](SvgForeign& f) {
        const SvgPlace place = place_in_svg(f.node, in.svg, p.exact(in), p.style, p.ctx);
        f.at = {svg_length(f.node, "x", p.ctx), svg_length(f.node, "y", p.ctx), svg_length(f.node, "width", p.ctx), svg_length(f.node, "height", p.ctx)};
        f.cut = place.cut;
        const Mat2D& m = place.all;
        for (size_t i = 0; const float v : {m.a, m.b, m.c, m.d, m.e, m.f}) f.to[i++] = v;
        return !place.shown || !place.drawn || !(f.at.w > 0.0f) || !(f.at.h > 0.0f);
    });
    // Shapes that come later are painted over them
    std::vector<PaintedPart> parts;
    if (!out.empty()) list_painted(in.svg, p.exact(in), p.style, p.ctx, parts);
    for (SvgForeign& f : out) {
        auto at = std::find_if(parts.begin(), parts.end(), [&](const PaintedPart& q) { return q.node == f.node; });
        if (f.cut || at == parts.end()) continue;
        const Rect area = Planar(f.to).bounds(f.at);
        f.cut = std::any_of(at + 1, parts.end(), [&](const PaintedPart& q) { return q.node->tag != "foreignobject" && !rect_intersect(area, q.area).empty(); });
    }
    return out;
}

namespace {

Rect area_bounds(const std::vector<Subpath>& edge) {
    Bounds b;
    for (const Subpath& sp : edge) for (const auto& [x, y] : sp.pts) b.add(Bounds{x, y, x, y});
    return b.empty() ? Rect{} : Rect{b.x0, b.y0, b.x1 - b.x0, b.y1 - b.y0};
}

// Collects where the elements of a picture take the pointer, as render_svg_rec() would paint them
class HitCollector {
public:
    HitCollector(SvgContext& ctx, std::vector<SvgHits::Clip>& clips) : _ctx(ctx), _clips(clips) {}

    // All below a <use> is that <use> for the page: `as`
    void add(const Node* n, const Mat2D& xf, SvgStyle st, size_t clip, const Node* as, bool is_ref_root, std::vector<SvgHits::Part>& to) {
        if (!n->is_element() || stack_low() || (!_ctx.active.empty() && !_ctx.may_repeat(n))) return;
        if (!is_ref_root) for (const char* tag : {"defs", "symbol", "clippath", "mask", "pattern", "marker", "filter", "lineargradient", "radialgradient"}) if (n->tag == tag) return;
        const SvgStyle outer = st;
        SvgEffects fx;
        apply_svg_style(n, st, _ctx, fx);
        if (fx.display_none) return;
        Mat2D m = xf.mul(own_transform(n, _ctx));
        if (n != _ctx.svg_root) clip = clipped(n, m, outer, st, fx, clip, is_ref_root); // the box of the root is clipped by the layout
        if (clip == kNothing) return;

        SvgViewport viewport(_ctx);
        if (n->tag == "use") return add_use(n, m, st, clip, as ? as : n, to);
        if (n->tag == "svg" && n != _ctx.svg_root && !is_ref_root) {
            m = m.mul(Mat2D{1, 0, 0, 1, svg_length(n, "x", _ctx), svg_length(n, "y", _ctx)});
            const Mat2D at = m;
            m = m.mul(viewport.enter(n, nullptr));
            if (!fx.open) clip = cut(n, rect_poly(viewport.port, at), false, clip);
        }
        SvgHits::Part part{as ? as : n, {}, clip};
        if (n->tag == "text") {
            if (!_ctx.fonts) return;
            for (const SvgTextRun& run : SvgTextLayout(_ctx, m.scale_factor()).runs(n, st)) {
                if (!takes(run.st, true) && !takes(run.st, false)) continue;
                const FontMetrics fm = run.metrics(_ctx);
                SvgHits::Part piece{as ? as : run.of ? run.of : n, {}, clip};
                take(piece, rect_poly({run.x, run.y - fm.ascent / run.px, run.w, (fm.ascent + fm.descent) / run.px}, m.mul(run.turn())), false);
                to.push_back(std::move(piece));
            }
            return;
        }
        if (n->tag == "image" || n->tag == "foreignobject") {
            SvgStyle painted = st;
            painted.has_fill = true;
            if (takes(painted, true)) take(part, rect_poly({svg_length(n, "x", _ctx), svg_length(n, "y", _ctx), svg_length(n, "width", _ctx), svg_length(n, "height", _ctx)}, m), false);
            part.foreign = n->tag == "foreignobject" && !as;
            if (part.foreign || !part.areas.empty()) to.push_back(std::move(part));
            return;
        }
        if (st.pointer == PointerEvents::BoundingBox && !st.clip && n != _ctx.svg_root) {
            if (const Rect box = object_bbox(n, m, _ctx); !box.empty()) take(part, rect_poly(box, m), false);
        } else {
            add_shape(n, m, st, part);
        }
        if (!part.areas.empty()) to.push_back(std::move(part));
        for (const auto& ch : n->children) if (!st.clip || clips(*ch)) add(ch.get(), m, st, clip, as, false, to);
    }

private:
    static constexpr size_t kNothing = static_cast<size_t>(-1);

    static bool takes(const SvgStyle& st, bool fill) {
        const bool painted = fill ? st.has_fill : st.has_stroke;
        if (st.clip) return fill && st.visible;
        switch (st.pointer) {
        case PointerEvents::VisiblePainted: return st.visible && painted;
        case PointerEvents::VisibleFill:    return st.visible && fill;
        case PointerEvents::VisibleStroke:  return st.visible && !fill;
        case PointerEvents::Visible:        return st.visible;
        case PointerEvents::Painted:        return painted;
        case PointerEvents::Fill:           return fill;
        case PointerEvents::Stroke:         return !fill;
        case PointerEvents::All:
        case PointerEvents::BoundingBox:    return true;
        case PointerEvents::None:           return false;
        }
        return false;
    }

    static void take(SvgHits::Part& part, std::vector<Subpath> edge, bool even_odd) {
        const Rect bounds = area_bounds(edge);
        if (!edge.empty()) part.areas.push_back({std::move(edge), bounds, even_odd});
    }

    void add_shape(const Node* n, const Mat2D& m, SvgStyle& st, SvgHits::Part& part) {
        const bool fill = takes(st, true) && n->tag != "line", stroke = takes(st, false) && st.stroke_w > 0.0f;
        if (!fill && !stroke) return;
        std::vector<Subpath> polys = shape_outline(n, m.scale_factor(), _ctx);
        if (polys.empty()) return;
        if (stroke) {
            constexpr int kFar = 1 << 20;
            StrokeStyle line = st.line;
            line.width = st.stroke_w;
            if (float all = 0.0f; !line.dash.empty() && parse_float(n->attr("pathlength"), all) && all > 0.0f) {
                const float k = PathTrack(polys).length() / all;
                for (float& d : line.dash) d *= k;
                line.dash_offset *= k;
            }
            take(part, stroke_outline(polys, line, m, {-kFar, -kFar, kFar, kFar}), false);
        }
        if (!fill) return;
        for (Subpath& sp : polys) for (auto& pt : sp.pts) pt = m.apply(pt.first, pt.second);
        take(part, std::move(polys), st.evenodd);
    }

    void add_use(const Node* n, Mat2D m, const SvgStyle& st, size_t clip, const Node* as, std::vector<SvgHits::Part>& to) {
        const Node* ref = _ctx.find_by_id(extract_ref_id(n->has_attr("href") ? n->attr("href") : n->attr("xlink:href")));
        const ActiveRef followed(_ctx, ref, n);
        if (!ref || !followed.ok || (st.clip && (!clips(*ref) || ref->tag == "use"))) return;
        m = m.mul(Mat2D{1, 0, 0, 1, svg_length(n, "x", _ctx), svg_length(n, "y", _ctx)});
        if (ref->tag == "svg") m = m.mul(Mat2D{1, 0, 0, 1, svg_length(ref, "x", _ctx), svg_length(ref, "y", _ctx)});
        SvgViewport viewport(_ctx);
        if (ref->tag == "symbol" || ref->tag == "svg") {
            const Mat2D at = m;
            m = m.mul(viewport.enter(ref, n));
            SvgEffects of;
            SvgStyle own = st;
            apply_svg_style(ref, own, _ctx, of);
            if (!of.open) clip = cut(n, rect_poly(viewport.port, at), false, clip);
        }
        add(ref, m, st, clip, as, true, to);
    }

    size_t cut(const Node* n, std::vector<Subpath> edge, bool even_odd, size_t outer) {
        SvgHits::Part part{n, {}, 0};
        take(part, std::move(edge), even_odd);
        if (part.areas.empty()) return kNothing;
        SvgHits::Clip c{outer, {}};
        c.parts.push_back(std::move(part));
        _clips.push_back(std::move(c));
        return _clips.size() - 1;
    }

    size_t clipped(const Node* n, const Mat2D& m, const SvgStyle& outer, const SvgStyle& st, const SvgEffects& fx, size_t clip, bool is_ref_root) {
        if (fx.clip_shape) return cut(n, clip_shape_edge(n, *fx.clip_shape, m, outer, st, _ctx, is_ref_root), fx.clip_shape->even_odd, clip);
        const Node* cp = fx.clip_path.empty() ? nullptr : _ctx.find_by_id(fx.clip_path);
        SvgStyle inner;
        if (!cp || cp->tag != "clippath" || !inherit_in_place(cp, inner, _ctx)) return clip;
        inner.clip = true;
        const ActiveRef ref(_ctx, cp, n);
        if (!ref.ok) return kNothing;
        const bool of_box = ascii_ieq(trim_view(cp->attr("clippathunits")), "objectBoundingBox");
        SvgHits::Clip c{clip, {}};
        add(cp, of_box ? m.mul(box_units(object_bbox(n, m, _ctx))) : m, inner, 0, nullptr, true, c.parts);
        if (c.parts.empty()) return kNothing;
        _clips.push_back(std::move(c));
        return _clips.size() - 1;
    }

    SvgContext& _ctx;
    std::vector<SvgHits::Clip>& _clips;
};

} // namespace

SvgHits::SvgHits(const SvgView& in, FontEngine* fonts) : _clips(1) {
    SvgPicture p;
    if (!p.set_up(in.svg, static_cast<int>(std::lround(std::min(in.w, 1e6f))), static_cast<int>(std::lround(std::min(in.h, 1e6f))), in.colors, fonts, in.vars, false, false)) return;
    p.style.visible = in.visible;
    if (in.no_pointer) p.style.pointer = PointerEvents::None;
    HitCollector(p.ctx, _clips).add(in.svg, p.exact(in), p.style, 0, nullptr, false, _parts);
}

bool SvgHits::inside(const Part& p, float x, float y) const {
    if (std::none_of(p.areas.begin(), p.areas.end(), [&](const Area& a) { return a.bounds.contains(x, y) && point_in_path(a.edge, a.even_odd, x, y); })) return false;
    return !clipped(p, x, y);
}

bool SvgHits::clipped(const Part& p, float x, float y) const {
    for (size_t c = p.clip; c; c = _clips[c].outer)
        if (std::none_of(_clips[c].parts.begin(), _clips[c].parts.end(), [&](const Part& q) { return inside(q, x, y); })) return true;
    return false;
}

const Node* SvgHits::at(float x, float y, std::vector<const Node*>* all, const std::function<const Node*(const Node*)>& foreign) const {
    for (size_t i = _parts.size(); i-- > 0;) {
        const Node* n = _parts[i].node;
        if (!n) continue;
        if (_parts[i].foreign && foreign && !clipped(_parts[i], x, y))
            if (const Node* hit = foreign(n)) return hit;
        if (!inside(_parts[i], x, y)) continue;
        if (!all) return n;
        if (std::find(all->begin(), all->end(), n) == all->end()) all->push_back(n);
    }
    return nullptr;
}

bool decode_svg(std::string_view svg_xml, int target_w, int target_h, Color current_color,
                Image& out, FontEngine* fonts) {
    Document doc;
    parse_xml(doc, doc.root.get(), svg_xml);
    auto svgs = doc.get_elements_by_tag("svg");
    if (svgs.empty()) return false;
    return rasterize_svg_node(svgs[0], target_w, target_h, {.current = current_color}, out, fonts, nullptr, true);
}

std::shared_ptr<Image> svg_at_size(const std::shared_ptr<Image>& img, float w, float h) {
    if (!img || !img->svg_doc || !(w > 0.0f) || !(h > 0.0f)) return img;
    fit_svg_picture(w, h);
    const int tw = static_cast<int>(w), th = static_cast<int>(h);
    const SvgDocument& doc = *img->svg_doc;
    FontEngine* const fonts = doc.fonts.load(std::memory_order_relaxed);
    const bool text = doc.has_text && fonts;
    if (tw == img->width && th == img->height && !text) return img;
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(doc.mu);
#endif
    for (const auto& s : doc.sizes) if (s.image->width == tw && s.image->height == th && (s.with_text || !text)) return s.image;
    auto out = std::make_shared<Image>();
    if (!decode_svg(doc.xml, tw, th, Color::rgb(17, 24, 39), *out, fonts) || !out->valid()) return img;
    out->origin_clean = img->origin_clean;
    // Sizes that nothing shows any more go first
    size_t bytes = out->rgba.size();
    for (const auto& s : doc.sizes) bytes += s.image->rgba.size();
    if (doc.sizes.size() >= 8 || bytes > svg_picture_bytes())
        doc.sizes.erase(std::remove_if(doc.sizes.begin(), doc.sizes.end(), [](const auto& s) { return s.image.use_count() == 1; }), doc.sizes.end());
    doc.sizes.push_back({out, text});
    return out;
}

} // namespace brwsr
