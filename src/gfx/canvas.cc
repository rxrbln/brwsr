// Native pixel-backed HTML5 Canvas 2D rendering context implementation
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/canvas.h"
#include "css/declaration_text.h"
#include "core/str.h"
#include "gfx/blur.h"
#include "gfx/glyph_outline.h"
#include "gfx/image_sampler.h"
#include "gfx/layer_ops.h"
#include "gfx/pixel_ops.h"

#include "common/image_png.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <iterator>

namespace brwsr {

namespace {

constexpr float kCanvasPi = 3.14159265358979323846f;
constexpr float kCurveTolSq = 0.01f; // squared distance in px between a curve and its lines
constexpr float kTracePx = 128.0f; // size of the bitmaps that become outlines

bool all_finite(std::initializer_list<float> v) {
    return std::all_of(v.begin(), v.end(), [](float f) { return std::isfinite(f); });
}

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

} // namespace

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
    if (!_img || _img->published) _img = std::make_shared<Image>();
    {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(_img->pixels_mu);
#endif
        _img->width = w;
        _img->height = h;
        _img->origin_clean = true;
        _img->rgba.assign(static_cast<size_t>(w) * h * 4, 0);
        _img->anim_version.fetch_add(1u, std::memory_order_release);
        _img->content_version.fetch_add(1u, std::memory_order_release);
    }
    _state = State{};
    _stack.clear();
    _unsaved = 0;
    _path.clear();
    _saved_paths.clear();
    _path_xf.clear();
}

void Canvas2D::mark_mutated() {
    if (_img) {
        _img->anim_version.fetch_add(1u, std::memory_order_release);
        _img->content_version.fetch_add(1u, std::memory_order_release);
    }
}

// The frame on screen stays complete while a script draws the next one.
void Canvas2D::make_writable() {
    if (_img && _img->published) _img = std::make_shared<Image>(*_img);
}

void Canvas2D::save() {
    constexpr size_t kMaxSaved = 1u << 16; // calls beyond are only counted, so restore() stays paired
    if (_stack.size() < kMaxSaved) _stack.push_back(_state);
    else ++_unsaved;
}

void Canvas2D::restore() {
    if (_unsaved > 0) {
        --_unsaved;
    } else if (!_stack.empty()) {
        _state = _stack.back();
        _stack.pop_back();
    }
}

void Canvas2D::translate(float tx, float ty) {
    if (!all_finite({tx, ty})) return;
    _state.xf = _state.xf.mul({1, 0, 0, 1, tx, ty});
}

void Canvas2D::scale(float sx, float sy) {
    if (!all_finite({sx, sy})) return;
    _state.xf = _state.xf.mul({sx, 0, 0, sy, 0, 0});
}

void Canvas2D::rotate(float radians) {
    if (!all_finite({radians})) return;
    float c = std::cos(radians), s = std::sin(radians);
    _state.xf = _state.xf.mul({c, s, -s, c, 0, 0});
}

void Canvas2D::transform(float a, float b, float c, float d, float e, float f) {
    if (all_finite({a, b, c, d, e, f})) _state.xf = _state.xf.mul({a, b, c, d, e, f});
}

void Canvas2D::set_transform(float a, float b, float c, float d, float e, float f) {
    if (all_finite({a, b, c, d, e, f})) _state.xf = {a, b, c, d, e, f};
}

void Canvas2D::reset_transform() {
    _state.xf = Affine{};
}

void Canvas2D::set_global_alpha(float a) {
    if (std::isfinite(a)) _state.global_alpha = std::clamp(a, 0.0f, 1.0f);
}

void Canvas2D::set_line_width(float w) {
    if (std::isfinite(w) && w > 0.0f) _state.line.width = w;
}

void Canvas2D::set_miter_limit(float v) {
    if (std::isfinite(v) && v > 0.0f) _state.line.miter_limit = v;
}

void Canvas2D::set_line_dash_offset(float v) {
    if (std::isfinite(v)) _state.line.dash_offset = v;
}

void Canvas2D::set_shadow_blur(float v) {
    if (std::isfinite(v) && v >= 0.0f) _state.shadow_blur = v;
}

void Canvas2D::set_shadow_offset(float x, float y) {
    if (std::isfinite(x)) _state.shadow_x = x;
    if (std::isfinite(y)) _state.shadow_y = y;
}

bool Canvas2D::set_composite(std::string_view name) {
    static constexpr std::string_view kNames[] = {
        "source-over", "source-in", "source-out", "source-atop",
        "destination-over", "destination-in", "destination-out", "destination-atop",
        "lighter", "copy", "xor",
        "multiply", "screen", "overlay", "darken", "lighten", "color-dodge", "color-burn", "hard-light",
        "soft-light", "difference", "exclusion", "hue", "saturation", "color", "luminosity",
    };
    for (size_t i = 0; i < std::size(kNames); ++i) {
        if (name != kNames[i]) continue;
        _state.composite = static_cast<CanvasComposite>(i);
        return true;
    }
    return false;
}

bool Canvas2D::set_font(std::string_view css_font, uint64_t scope, const ComputedStyle* of, float root_px, FontText* text) {
    css_font = trim_view(css_font);
    if (css_font.empty() || contains_var(css_font) || !is_valid_declaration("font", css_font, false)) return false;
    ComputedStyle canvas, st;
    canvas.font_size = 10.0f;
    if (!parse_font_shorthand(css_font, st, of ? of : &canvas, root_px, _vw, _vh)) return false;
    _state.font_size = std::min(st.font_size, 1e5f);
    _state.font_weight = st.font_weight;
    _state.font_italic = st.font_italic;
    _state.font_family = st.font_family;
    _state.stretch = st.font_axes.get().stretch;
    _state.caps = st.font_caps;
    if (st.font_families && scope) {
        auto own = std::make_shared<FontFamilyList>(*st.font_families);
        own->scope = scope;
        st.font_families = std::move(own);
    }
    _state.named = std::move(st.font_families);
    if (text) {
        text->stretch = font_stretch_word(_state.stretch);
        text->caps = kFontCapsNames[static_cast<size_t>(st.font_caps)];
        std::string& out = text->font;
        if (st.font_italic) out += "italic ";
        if (st.font_caps == FontCaps::Small) out += "small-caps ";
        if (st.font_weight == 700) out += "bold ";
        else if (st.font_weight != 400) out += std::to_string(st.font_weight) + " ";
        out += computed_length_text(Length::px(st.font_size), 0.0f, 0.0f, 0.0f, 0.0f) + " " + (_state.named && !_state.named->text.empty() ? _state.named->text : std::string(st.font_family == FontFamily::Serif ? "serif" : st.font_family == FontFamily::Mono ? "monospace" : "sans-serif"));
    }
    // Lengths in em follow the font
    std::string length;
    set_spacing(_state.letter_css, std::string(_state.letter_css), length);
    set_spacing(_state.word_css, std::string(_state.word_css), length);
    set_filter(std::string(_state.filter_css));
    return true;
}

bool Canvas2D::set_spacing(std::string& to, std::string_view css, std::string& text) {
    float px = 0.0f;
    if (!css.empty() && !parse_css_dimension(css, _state.font_size, _vw, _vh, px, text)) return false;
    to = css;
    (&to == &_state.letter_css ? _state.spacing.letter : _state.spacing.word) = px;
    update_font();
    return true;
}

// Spaced letters make no ligatures, as in CSS
void Canvas2D::update_font() {
    const bool ligatures = _state.spacing.letter == 0.0f;
    _state.font_families = _state.named;
    if (ligatures && _state.kerning && _state.stretch == 100.0f && _state.caps == FontCaps::Normal) return;
    auto own = _state.named ? std::make_shared<FontFamilyList>(*_state.named) : std::make_shared<FontFamilyList>();
    own->ligatures = ligatures;
    own->kerning = _state.kerning;
    own->caps = _state.caps;
    own->feature_hash = font_feature_hash(own->features, own->caps);
    if (_state.stretch != 100.0f) {
        FontAxes axes = own->axes.get();
        axes.stretch = _state.stretch;
        own->axes.set(std::move(axes));
    }
    _state.font_families = std::move(own);
}

bool Canvas2D::set_font_stretch(std::string_view word) {
    if (word.empty() || word.back() == '%' || !parse_font_stretch(word, _state.stretch)) return false;
    update_font();
    return true;
}

bool Canvas2D::set_font_caps(std::string_view word) {
    const auto name = std::find(std::begin(kFontCapsNames), std::end(kFontCapsNames), word);
    if (name == std::end(kFontCapsNames)) return false;
    _state.caps = static_cast<FontCaps>(name - std::begin(kFontCapsNames));
    update_font();
    return true;
}

bool Canvas2D::set_filter(std::string_view css) {
    FilterList list;
    if (!css.empty() && (!parse_css_filter(css, _state.font_size, _vw, _vh, list) || has_svg_filter(list))) return false;
    _state.filter_css = css;
    _state.filter = list.empty() ? nullptr : std::make_shared<const FilterList>(std::move(list));
    return true;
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

// Premultiplied `s` over the straight pixel `d`.
inline void over_straight_px(uint8_t* d, const uint8_t* s, uint32_t cov) {
    if (cov == 0 || s[3] == 0) return;
    if (d[3] == 255) { over_premul_px(d, s, cov); return; }
    const uint32_t sa = div255_round(s[3] * cov);
    const uint32_t back = static_cast<uint32_t>(d[3]) * (255u - sa); // / 255
    const uint32_t oa = sa * 255u + back;                           // / 255
    if (oa == 0) return;
    for (int k = 0; k < 3; ++k)
        d[k] = static_cast<uint8_t>(std::min<uint32_t>(255u, (s[k] * cov * 255u + d[k] * back + oa / 2u) / oa));
    d[3] = static_cast<uint8_t>((oa + 127u) / 255u);
}

bool covers_whole_clip(CanvasComposite op) {
    return op == CanvasComposite::SourceIn || op == CanvasComposite::SourceOut || op == CanvasComposite::Copy ||
           op == CanvasComposite::DestinationIn || op == CanvasComposite::DestinationAtop;
}

// Porter-Duff operators on a row of straight pixels. `mask` limits the change to the clip, or is null.
void porter_duff_row(uint8_t* d, const uint8_t* s, const uint8_t* cov, const uint8_t* mask, int n, CanvasComposite op) {
    constexpr float k255 = 1.0f / 255.0f;
    for (int i = 0; i < n; ++i, d += 4, s += 4) {
        const float c = cov[i] * k255, m = mask ? mask[i] * k255 : 1.0f;
        if (m <= 0.0f) continue;
        const float sa = s[3] * k255 * c, da = d[3] * k255;
        float fs = 0.0f, fd = 0.0f;
        switch (op) {
        case CanvasComposite::SourceIn:        fs = da; break;
        case CanvasComposite::SourceOut:       fs = 1.0f - da; break;
        case CanvasComposite::SourceAtop:      fs = da; fd = 1.0f - sa; break;
        case CanvasComposite::DestinationOver: fs = 1.0f - da; fd = 1.0f; break;
        case CanvasComposite::DestinationIn:   fd = sa; break;
        case CanvasComposite::DestinationOut:  fd = 1.0f - sa; break;
        case CanvasComposite::DestinationAtop: fs = 1.0f - da; fd = sa; break;
        case CanvasComposite::Xor:             fs = 1.0f - da; fd = 1.0f - sa; break;
        default:                               fs = 1.0f; break; // copy
        }
        fd = 1.0f + (fd - 1.0f) * m;
        const float a = sa * fs * m + da * fd;
        if (a < 0.5f * k255) { std::memset(d, 0, 4); continue; }
        for (int k = 0; k < 3; ++k) d[k] = clamp_u8((s[k] * c * fs * m + d[k] * da * fd) / a);
        d[3] = clamp_u8(a * 255.0f);
    }
}

// Coverage of an axis-aligned rectangle with fractional edges.
void rect_rows(float x0, float y0, float x1, float y1, const PixelRect& clip, const CoverageRow& row) {
    auto px = [](float v) { return static_cast<int>(std::clamp(v, -1e8f, 1e8f)); };
    const PixelRect r = clip.intersect({px(std::floor(x0)), px(std::floor(y0)), px(std::ceil(x1)), px(std::ceil(y1))});
    if (r.empty()) return;
    auto share = [](int p, float a, float b) {
        return std::clamp(std::min(static_cast<float>(p) + 1.0f, b) - std::max(static_cast<float>(p), a), 0.0f, 1.0f);
    };
    std::vector<uint8_t> full(static_cast<size_t>(r.x1 - r.x0)), part(full.size());
    for (int x = r.x0; x < r.x1; ++x) full[static_cast<size_t>(x - r.x0)] = clamp_u8(share(x, x0, x1) * 255.0f);
    for (int y = r.y0; y < r.y1; ++y) {
        const float v = share(y, y0, y1);
        if (v >= 1.0f) { row(y, r.x0, r.x1, full.data()); continue; }
        for (size_t i = 0; i < part.size(); ++i) part[i] = clamp_u8(static_cast<float>(full[i]) * v);
        row(y, r.x0, r.x1, part.data());
    }
}

bool axis_aligned(const Affine& m) { return std::fabs(m.b) < 1e-6f && std::fabs(m.c) < 1e-6f; }

// Edges of the box of a rectangle under an axis-aligned transform: x0, y0, x1, y1.
std::array<float, 4> map_rect(const Affine& m, float x, float y, float w, float h) {
    const auto p = m.apply(x, y), q = m.apply(x + w, y + h);
    return {std::min(p.first, q.first), std::min(p.second, q.second), std::max(p.first, q.first), std::max(p.second, q.second)};
}

Subpath rect_path(float x, float y, float w, float h) {
    Subpath sp;
    sp.closed = true;
    sp.pts = {{x, y}, {x + w, y}, {x + w, y + h}, {x, y + h}};
    return sp;
}

void transform_paths(std::vector<Subpath>& polys, const Affine& m) {
    for (auto& sp : polys)
        for (auto& p : sp.pts) p = m.apply(p.first, p.second);
}

} // namespace

// Colours of a style as rows of premultiplied pixels.
struct Canvas2D::PaintSource {
    enum class Kind : uint8_t { Nothing, Solid, Gradient, Image, Pixels };
    Kind kind = Kind::Solid;
    Color color;
    const CanvasShader* shader = nullptr;
    GradientRamp ramp;
    Image snap;
    ImageSampler sampler;
    Affine inv; // from canvas pixels to the gradient or image

    const uint8_t* pixels = nullptr; // premultiplied, of the place `at` of the canvas
    PixelRect at;

    PaintSource(const uint8_t* px, const PixelRect& where) : kind(Kind::Pixels), pixels(px), at(where) {}
    explicit PaintSource(Color c) : color(c) { if (c.a == 0) kind = Kind::Nothing; }

    PaintSource(const Style& st, const Affine& xf, bool smoothing) : PaintSource(st.color) {
        if (!st.shader) return;
        shader = st.shader.get();
        kind = Kind::Nothing;
        const CanvasShader& sh = *shader;
        if (sh.type == CanvasShader::Type::Pattern) {
            if (!sh.image || !xf.mul(sh.pattern_xf).invert(inv)) return;
            {
#ifndef BRWSR_KRNL
                std::lock_guard<std::mutex> slk(sh.image->pixels_mu);
#endif
                if (!sh.image->restore_unlocked()) return;
                snap.width = sh.image->width;
                snap.height = sh.image->height;
                snap.rgba = sh.image->active_rgba();
            }
            set_image(snap, smoothing);
            sampler.set_edges(sh.repeat_x ? ImageSampler::Edge::Repeat : ImageSampler::Edge::Transparent,
                              sh.repeat_y ? ImageSampler::Edge::Repeat : ImageSampler::Edge::Transparent);
            return;
        }
        if (sh.stops.empty() || !xf.invert(inv)) return;
        float len = 512.0f; // conic
        if (sh.type == CanvasShader::Type::Linear) len = std::hypot(sh.x1 - sh.x0, sh.y1 - sh.y0);
        else if (sh.type == CanvasShader::Type::Radial) len = std::hypot(sh.x1 - sh.x0, sh.y1 - sh.y0) + std::fabs(sh.r1 - sh.r0);
        if (!(len > 0.0f)) return;
        ramp = GradientRamp(sh.stops, GradientRamp::Spread::Pad, len * xf.max_scale());
        kind = Kind::Gradient;
    }

    void set_image(const Image& img, bool smoothing) {
        sampler = ImageSampler(img, smoothing ? inv.max_scale() : 1.0);
        sampler.set_nearest(!smoothing);
        kind = sampler.valid() ? Kind::Image : Kind::Nothing;
    }

    void row(int y, int x0, int n, uint8_t* out) const {
        const double px = x0 + 0.5, py = y + 0.5;
        const double u = inv.a * px + inv.c * py + inv.e, v = inv.b * px + inv.d * py + inv.f;
        if (kind == Kind::Image) {
            sampler.row(u, v, inv.a, inv.b, n, out);
        } else if (kind == Kind::Pixels) {
            std::memcpy(out, pixels + (static_cast<size_t>(y - at.y0) * static_cast<size_t>(at.x1 - at.x0) + static_cast<size_t>(x0 - at.x0)) * 4u, static_cast<size_t>(n) * 4u);
        } else if (kind == Kind::Gradient) {
            for (int i = 0; i < n; ++i, out += 4) {
                float t = 0.0f;
                if (position(u + i * static_cast<double>(inv.a), v + i * static_cast<double>(inv.b), t)) std::memcpy(out, ramp.at(t), 4);
                else std::memset(out, 0, 4);
            }
        } else {
            const uint8_t straight[4] = {color.r, color.g, color.b, color.a};
            uint8_t c[4];
            premultiply_px(straight, c);
            for (int i = 0; i < n; ++i) std::memcpy(out + static_cast<size_t>(i) * 4u, c, 4);
        }
    }

private:
    bool position(double x, double y, float& t) const {
        const CanvasShader& g = *shader;
        const double dx = static_cast<double>(g.x1) - g.x0, dy = static_cast<double>(g.y1) - g.y0;
        x -= g.x0;
        y -= g.y0;
        if (g.type == CanvasShader::Type::Linear) {
            t = static_cast<float>((x * dx + y * dy) / (dx * dx + dy * dy));
            return true;
        }
        if (g.type == CanvasShader::Type::Conic) {
            const double turn = (std::atan2(y, x) - g.r0) / (2.0 * static_cast<double>(kCanvasPi));
            t = static_cast<float>(turn - std::floor(turn));
            return true;
        }
        // Largest circle between the two that passes through the point and has a radius of at least 0.
        const double dr = static_cast<double>(g.r1) - g.r0;
        const double a = dx * dx + dy * dy - dr * dr, b = x * dx + y * dy + g.r0 * dr, c = x * x + y * y - static_cast<double>(g.r0) * g.r0;
        double roots[2];
        int n = 0;
        if (std::fabs(a) < 1e-9) {
            if (std::fabs(b) < 1e-12) return false;
            roots[n++] = c / (2.0 * b);
        } else {
            const double disc = b * b - a * c;
            if (disc < 0.0) return false;
            const double s = std::sqrt(disc);
            roots[n++] = std::max((b + s) / a, (b - s) / a);
            roots[n++] = std::min((b + s) / a, (b - s) / a);
        }
        for (int i = 0; i < n; ++i) {
            if (g.r0 + roots[i] * dr < 0.0) continue;
            t = static_cast<float>(roots[i]);
            return true;
        }
        return false;
    }
};

PixelRect Canvas2D::clip_box() const {
    const PixelRect all{0, 0, _img->width, _img->height};
    return _state.clip ? all.intersect(_state.clip->box) : all;
}

void Canvas2D::composite(const Shape& shape, const PixelRect& area, const PaintSource& src, uint32_t alpha, CanvasComposite op) {
    if (area.empty()) return;
    const ClipMask* clip = _state.clip.get();
    const size_t width = static_cast<size_t>(area.x1 - area.x0);
    const bool solid = src.kind == PaintSource::Kind::Solid;
    const uint8_t word_px[4] = {src.color.r, src.color.g, src.color.b, 255};
    const bool erase = op == CanvasComposite::DestinationOut;
    std::vector<uint8_t> line(solid && op == CanvasComposite::SourceOver ? 0u : width * 4u), cov2(width), back;
    auto dst = [&](int x, int y) {
        return _img->rgba.data() + (static_cast<size_t>(y) * static_cast<size_t>(_img->width) + static_cast<size_t>(x)) * 4u;
    };
    auto mask_at = [&](int x, int y) -> const uint8_t* {
        const uint8_t* m = clip ? clip->row(y) : nullptr;
        return m ? m + (x - clip->box.x0) : nullptr;
    };

    if (covers_whole_clip(op)) {
        // Pixels outside the shape change too, as if it was transparent there.
        int next = area.y0;
        auto full_row = [&](int y, int x0, int x1, const uint8_t* cov) {
            std::fill(cov2.begin(), cov2.end(), uint8_t{0});
            if (x1 > x0) {
                src.row(y, x0, x1 - x0, line.data() + static_cast<size_t>(x0 - area.x0) * 4u);
                for (int x = x0; x < x1; ++x) cov2[static_cast<size_t>(x - area.x0)] = div255_round(cov[x - x0] * alpha);
            }
            porter_duff_row(dst(area.x0, y), line.data(), cov2.data(), mask_at(area.x0, y), static_cast<int>(width), op);
        };
        shape(area, [&](int y, int x0, int x1, const uint8_t* cov) {
            for (; next < y; ++next) full_row(next, 0, 0, nullptr);
            full_row(y, x0, x1, cov);
            next = y + 1;
        });
        for (; next < area.y1; ++next) full_row(next, 0, 0, nullptr);
        return;
    }

    shape(area, [&](int y, int x0, int x1, const uint8_t* cov) {
        const int n = x1 - x0;
        if (const uint8_t* m = mask_at(x0, y)) {
            for (int i = 0; i < n; ++i) cov2[static_cast<size_t>(i)] = div255_round(static_cast<uint32_t>(cov[i]) * m[i]);
            cov = cov2.data();
        }
        uint8_t* d = dst(x0, y);
        if (solid && (op == CanvasComposite::SourceOver || erase)) {
            const bool full = src.color.a == 255 && alpha == 255;
            const uint8_t* fill = erase ? nullptr : word_px;
            for (int i = 0; i < n;) {
                if (full && cov[i] == 255) {
                    int e = i + 1;
                    while (e < n && cov[e] == 255) ++e;
                    if (!fill) std::memset(d + static_cast<size_t>(i) * 4u, 0, static_cast<size_t>(e - i) * 4u);
                    else for (int k = i; k < e; ++k) std::memcpy(d + static_cast<size_t>(k) * 4u, fill, 4);
                    i = e;
                    continue;
                }
                uint8_t* p = d + static_cast<size_t>(i) * 4u;
                if (fill) blend_px_ptr(p, src.color, cov[i], alpha);
                else if (cov[i]) p[3] = div255_round(p[3] * (255u - div255_round(div255_round(src.color.a * alpha) * cov[i])));
                ++i;
            }
            return;
        }
        src.row(y, x0, n, line.data());
        if (op == CanvasComposite::SourceOver) {
            for (int i = 0; i < n; ++i)
                over_straight_px(d + static_cast<size_t>(i) * 4u, line.data() + static_cast<size_t>(i) * 4u, div255_round(cov[i] * alpha));
            return;
        }
        for (int i = 0; i < n; ++i) cov2[static_cast<size_t>(i)] = div255_round(cov[i] * alpha);
        if (op < CanvasComposite::Multiply && op != CanvasComposite::Lighter) {
            porter_duff_row(d, line.data(), cov2.data(), nullptr, n, op);
            return;
        }
        const BlendMode mode = op == CanvasComposite::Lighter ? BlendMode::PlusLighter
            : static_cast<BlendMode>(static_cast<int>(BlendMode::Multiply) + static_cast<int>(op) - static_cast<int>(CanvasComposite::Multiply));
        back.resize(static_cast<size_t>(n) * 4u);
        for (int i = 0; i < n; ++i) premultiply_px(d + static_cast<size_t>(i) * 4u, back.data() + static_cast<size_t>(i) * 4u);
        blend_row(back.data(), line.data(), cov2.data(), n, mode);
        for (int i = 0; i < n; ++i) {
            if (!cov2[static_cast<size_t>(i)]) continue;
            const uint8_t* b = back.data() + static_cast<size_t>(i) * 4u;
            uint8_t* p = d + static_cast<size_t>(i) * 4u;
            for (int k = 0; k < 3; ++k) p[k] = b[3] ? static_cast<uint8_t>(std::min(255u, (b[k] * 255u + b[3] / 2u) / b[3])) : uint8_t{0};
            p[3] = b[3];
        }
    });
}

// The filter works on the shape alone, before its shadow, alpha and place on the canvas
void Canvas2D::paint(const Shape& shape, const PixelRect& bounds, const PaintSource& src) {
    if (!_img || !_state.filter || src.kind == PaintSource::Kind::Nothing) { paint_plain(shape, bounds, src); return; }
    constexpr int64_t kMaxPixels = int64_t{1} << 26;
    const int far = std::max(_img->width, _img->height);
    const auto whole = [](float v) { return static_cast<int>(std::ceil(std::clamp(v, -1e8f, 1e8f))); };
    int m = 0; // how far the filter moves or spreads colour
    for (const FilterOp& f : *_state.filter) {
        if (f.kind == FilterOp::Kind::Blur || f.kind == FilterOp::Kind::DropShadow) m += std::min(gfx::blur_reach(f.amount), far);
        if (f.kind == FilterOp::Kind::DropShadow) m += whole(std::max(std::fabs(f.dx), std::fabs(f.dy)));
        m = std::min(m, int{1} << 28);
    }
    PixelRect seen = clip_box();
    const auto area_of = [&](const PixelRect& view) {
        const auto grown = [&](const PixelRect& r) { return PixelRect{r.x0 - m, r.y0 - m, r.x1 + m, r.y1 + m}; };
        return grown(view).intersect(grown(bounds));
    };
    const auto too_big = [&](const PixelRect& r) { return !r.empty() && (static_cast<int64_t>(r.x1) - r.x0) * (static_cast<int64_t>(r.y1) - r.y0) > kMaxPixels; };
    if (_state.shadow_color.a) { // the shadow shows parts of the picture from beside the canvas
        const int r = std::min(gfx::blur_reach(_state.shadow_blur * 0.5f), far), dx = whole(_state.shadow_x), dy = whole(_state.shadow_y);
        const PixelRect both{std::min(seen.x0, seen.x0 - dx - r), std::min(seen.y0, seen.y0 - dy - r), std::max(seen.x1, seen.x1 - dx + r), std::max(seen.y1, seen.y1 - dy + r)};
        if (!too_big(area_of(both))) seen = both;
    }
    PixelRect area = area_of(seen);
    for (; m > 0 && too_big(area); area = area_of(seen)) m /= 2;
    if (area.empty()) area = {0, 0, 0, 0};
    const size_t w = static_cast<size_t>(area.x1 - area.x0), h = static_cast<size_t>(area.y1 - area.y0);
    std::vector<uint8_t> px(w * h * 4u), line(w * 4u);
    if (!px.empty()) {
        shape(area, [&](int y, int x0, int x1, const uint8_t* cov) {
            src.row(y, x0, x1 - x0, line.data());
            uint8_t* to = px.data() + (static_cast<size_t>(y - area.y0) * w + static_cast<size_t>(x0 - area.x0)) * 4u;
            for (size_t i = 0; i < static_cast<size_t>(x1 - x0) * 4u; ++i) to[i] = div255_round(static_cast<uint32_t>(line[i]) * cov[i / 4u]);
        });
        apply_filters(px.data(), static_cast<int>(w), static_cast<int>(h), *_state.filter, 1.0f);
    }
    paint_plain([&](const PixelRect& part, const CoverageRow& row) {
        const PixelRect r = part.intersect(area);
        if (r.empty()) return;
        const std::vector<uint8_t> full(static_cast<size_t>(r.x1 - r.x0), uint8_t{255});
        for (int y = r.y0; y < r.y1; ++y) row(y, r.x0, r.x1, full.data());
    }, area, PaintSource(px.data(), area));
}

void Canvas2D::paint_plain(const Shape& shape, const PixelRect& bounds, const PaintSource& src) {
    if (!_img || src.kind == PaintSource::Kind::Nothing) return;
    make_writable();
    {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(_img->pixels_mu);
#endif
        if (!_img->valid_unlocked()) return;
        const PixelRect box = clip_box();
        const uint32_t alpha = clamp_u8(_state.global_alpha * 255.0f);
        const CanvasComposite op = _state.composite;
        if (box.empty()) return;

        if (_state.shadow_color.a && (_state.shadow_blur > 0.0f || _state.shadow_x != 0.0f || _state.shadow_y != 0.0f)) {
            const float sigma = _state.shadow_blur * 0.5f;
            auto whole = [](float v) { return static_cast<int>(std::round(std::clamp(v, -1e8f, 1e8f))); };
            const int dx = whole(_state.shadow_x), dy = whole(_state.shadow_y);
            // Parts of the shape around the visible area reach into it, but not from arbitrarily far away.
            constexpr int64_t kMaxShadowPixels = int64_t{1} << 26;
            int m = std::min(gfx::blur_reach(sigma), std::max(_img->width, _img->height));
            while (m > 0 && (static_cast<int64_t>(box.x1) - box.x0 + m * 2) * (static_cast<int64_t>(box.y1) - box.y0 + m * 2) > kMaxShadowPixels) m /= 2;
            const PixelRect need{box.x0 - dx - m, box.y0 - dy - m, box.x1 - dx + m, box.y1 - dy + m};
            const PixelRect r = need.intersect({bounds.x0 - m, bounds.y0 - m, bounds.x1 + m, bounds.y1 + m});
            if (!r.empty()) {
                const int rw = r.x1 - r.x0, rh = r.y1 - r.y0;
                std::vector<uint8_t> a(static_cast<size_t>(rw) * static_cast<size_t>(rh)), line(static_cast<size_t>(rw) * 4u);
                shape(r, [&](int y, int x0, int x1, const uint8_t* cov) {
                    uint8_t* o = a.data() + static_cast<size_t>(y - r.y0) * static_cast<size_t>(rw) + (x0 - r.x0);
                    src.row(y, x0, x1 - x0, line.data());
                    for (int i = 0; i < x1 - x0; ++i) o[i] = div255_round(static_cast<uint32_t>(cov[i]) * line[static_cast<size_t>(i) * 4u + 3u]);
                });
                gfx::blur(gfx::Surface::memory(a.data(), rw, rh, gfx::Format::A8), {sigma, sigma, gfx::Edge::Zero});
                const Shape blurred = [&](const PixelRect& area, const CoverageRow& row) {
                    for (int y = area.y0; y < area.y1; ++y)
                        row(y, area.x0, area.x1, a.data() + static_cast<size_t>(y - dy - r.y0) * static_cast<size_t>(rw) + (area.x0 - dx - r.x0));
                };
                const PixelRect at = box.intersect({r.x0 + dx, r.y0 + dy, r.x1 + dx, r.y1 + dy});
                if (!covers_whole_clip(op)) composite(blurred, at, PaintSource(_state.shadow_color), alpha, op);
                else if (op != CanvasComposite::Copy)
                    composite([&](const PixelRect& area, const CoverageRow& row) { if (!at.empty()) blurred(area.intersect(at), row); },
                              box, PaintSource(_state.shadow_color), alpha, op);
            }
        }
        composite(shape, covers_whole_clip(op) ? box : box.intersect(bounds), src, alpha, op);
    }
    mark_mutated();
}

void Canvas2D::fill_polys(const std::vector<Subpath>& polys, const Style& style, bool evenodd) {
    paint([&](const PixelRect& area, const CoverageRow& row) { fill_path(polys, evenodd, area, row); },
          path_bounds(polys), PaintSource(style, _state.xf, _state.smoothing));
}

std::vector<Subpath> Canvas2D::outline(const std::vector<Subpath>& polys) const {
    return stroke_outline(polys, _state.line, _state.xf, {-1, -1, _img->width + 1, _img->height + 1});
}

void Canvas2D::clear_rect(float x, float y, float w, float h) {
    if (!_img || !all_finite({x, y, w, h}) || w == 0.0f || h == 0.0f) return;
    make_writable();
    {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(_img->pixels_mu);
#endif
        if (!_img->valid_unlocked()) return;
        const PaintSource opaque(Color::black());
        if (axis_aligned(_state.xf)) {
            const auto r = map_rect(_state.xf, x, y, w, h);
            composite([&](const PixelRect& area, const CoverageRow& row) { rect_rows(r[0], r[1], r[2], r[3], area, row); },
                      clip_box(), opaque, 255u, CanvasComposite::DestinationOut);
        } else {
            std::vector<Subpath> polys{rect_path(x, y, w, h)};
            transform_paths(polys, _state.xf);
            composite([&](const PixelRect& area, const CoverageRow& row) { fill_path(polys, false, area, row); },
                      clip_box(), opaque, 255u, CanvasComposite::DestinationOut);
        }
    }
    mark_mutated();
}

void Canvas2D::fill_rect(float x, float y, float w, float h) {
    if (!all_finite({x, y, w, h}) || w == 0.0f || h == 0.0f) return;
    std::vector<Subpath> polys{rect_path(x, y, w, h)};
    transform_paths(polys, _state.xf);
    if (!axis_aligned(_state.xf)) { fill_polys(polys, _state.fill, false); return; }
    const auto r = map_rect(_state.xf, x, y, w, h);
    paint([&](const PixelRect& area, const CoverageRow& row) { rect_rows(r[0], r[1], r[2], r[3], area, row); },
          path_bounds(polys), PaintSource(_state.fill, _state.xf, _state.smoothing));
}

void Canvas2D::stroke_rect(float x, float y, float w, float h) {
    if (!_img || !all_finite({x, y, w, h}) || (w == 0.0f && h == 0.0f)) return;
    fill_polys(outline({rect_path(x, y, w, h)}), _state.stroke, false);
}

void Canvas2D::begin_path() { _path.clear(); }

void Canvas2D::push_path() {
    _saved_paths.push_back({std::move(_path), std::move(_path_xf)});
    _path.clear();
    _path_xf.clear();
}

void Canvas2D::pop_path() {
    if (_saved_paths.empty()) return;
    _path = std::move(_saved_paths.back().path);
    _path_xf = std::move(_saved_paths.back().xf); // also if the script stopped inside a transformed group
    _saved_paths.pop_back();
}

void Canvas2D::close_path() {
    if (_path.empty() || _path.back().closed || _path.back().pts.size() < 2) return;
    _path.back().closed = true;
    Subpath sp; // drawing continues from the start of the closed one
    sp.pts.push_back(_path.back().pts.front());
    _path.push_back(std::move(sp));
}

void Canvas2D::move_to(float x, float y) {
    if (!all_finite({x, y})) return;
    if (!_path.empty() && _path.back().pts.size() < 2) _path.pop_back();
    Subpath sp;
    sp.pts.push_back(path_transform().apply(x, y));
    _path.push_back(std::move(sp));
}

void Canvas2D::line_to(float x, float y) {
    if (!all_finite({x, y})) return;
    if (_path.empty()) { move_to(x, y); return; }
    _path.back().pts.push_back(path_transform().apply(x, y));
}

std::pair<float, float> Canvas2D::last_point() const { return _path.back().pts.back(); }

void Canvas2D::curve_start(float x, float y) {
    if (_path.empty()) move_to(x, y);
}

void Canvas2D::quadratic_curve_to(float cpx, float cpy, float x, float y) {
    if (!all_finite({cpx, cpy, x, y})) return;
    curve_start(cpx, cpy);
    const Affine m = path_transform();
    const auto p0 = last_point(), p1 = m.apply(cpx, cpy), p2 = m.apply(x, y);
    flatten_quad(p0.first, p0.second, p1.first, p1.second, p2.first, p2.second, kCurveTolSq, _path.back().pts);
}

void Canvas2D::bezier_curve_to(float cp1x, float cp1y, float cp2x, float cp2y, float x, float y) {
    if (!all_finite({cp1x, cp1y, cp2x, cp2y, x, y})) return;
    curve_start(cp1x, cp1y);
    const Affine m = path_transform();
    const auto p0 = last_point(), p1 = m.apply(cp1x, cp1y), p2 = m.apply(cp2x, cp2y), p3 = m.apply(x, y);
    flatten_cubic(p0.first, p0.second, p1.first, p1.second, p2.first, p2.second, p3.first, p3.second, kCurveTolSq, _path.back().pts);
}

void Canvas2D::ellipse(float cx, float cy, float rx, float ry, float rot, float start_ang, float end_ang, bool ccw) {
    if (!all_finite({cx, cy, rx, ry, rot, start_ang, end_ang}) || rx < 0.0f || ry < 0.0f) return;
    float sweep = end_ang - start_ang;
    if (!ccw && sweep < 0) sweep += 2.0f * kCanvasPi * std::ceil(-sweep / (2.0f * kCanvasPi));
    if (ccw && sweep > 0) sweep -= 2.0f * kCanvasPi * std::ceil(sweep / (2.0f * kCanvasPi));
    if (std::fabs(sweep) > 2.0f * kCanvasPi) sweep = ccw ? -2.0f * kCanvasPi : 2.0f * kCanvasPi;
    const int segs = rx == 0.0f && ry == 0.0f ? 1 : arc_segments(std::max(rx, ry) * path_transform().max_scale(), sweep);
    const float cr = std::cos(rot), sr = std::sin(rot);
    for (int i = 0; i <= segs; ++i) {
        const float a = start_ang + sweep * (static_cast<float>(i) / static_cast<float>(segs));
        const float lx = std::cos(a) * rx, ly = std::sin(a) * ry;
        line_to(cx + lx * cr - ly * sr, cy + lx * sr + ly * cr);
    }
}

void Canvas2D::arc(float cx, float cy, float r, float start_ang, float end_ang, bool ccw) {
    ellipse(cx, cy, r, r, 0.0f, start_ang, end_ang, ccw);
}

void Canvas2D::arc_to(float x1, float y1, float x2, float y2, float r) {
    if (!all_finite({x1, y1, x2, y2, r}) || r < 0.0f) return;
    curve_start(x1, y1);
    Affine inv;
    if (!path_transform().invert(inv)) { line_to(x1, y1); return; }
    const auto p0 = inv.apply(last_point().first, last_point().second);
    const float ax = p0.first - x1, ay = p0.second - y1, bx = x2 - x1, by = y2 - y1;
    const float la = std::hypot(ax, ay), lb = std::hypot(bx, by);
    const float cross = ax * by - ay * bx;
    // Without a corner there is nothing to round.
    if (r == 0.0f || la < 1e-6f || lb < 1e-6f || std::fabs(cross) < 1e-6f * la * lb) { line_to(x1, y1); return; }
    const float cos_a = (ax * bx + ay * by) / (la * lb);
    const float half = 0.5f * std::acos(std::clamp(cos_a, -1.0f, 1.0f));
    const float dist = r / std::tan(half);
    const float t0x = x1 + ax / la * dist, t0y = y1 + ay / la * dist;
    const float t1x = x1 + bx / lb * dist, t1y = y1 + by / lb * dist;
    const float mx = ax / la + bx / lb, my = ay / la + by / lb, ml = std::hypot(mx, my);
    const float cx = x1 + mx / ml * r / std::sin(half), cy = y1 + my / ml * r / std::sin(half);
    arc(cx, cy, r, std::atan2(t0y - cy, t0x - cx), std::atan2(t1y - cy, t1x - cx), cross > 0.0f);
}

void Canvas2D::rect(float x, float y, float w, float h) {
    if (!all_finite({x, y, w, h})) return;
    move_to(x, y);
    line_to(x + w, y);
    line_to(x + w, y + h);
    line_to(x, y + h);
    close_path();
}

void Canvas2D::svg_path(std::string_view d) {
    const Affine m = path_transform();
    std::vector<Subpath> polys;
    parse_path_d(d, m.max_scale(), polys);
    transform_paths(polys, m);
    for (Subpath& sp : polys) {
        const bool closed = sp.closed;
        sp.closed = false;
        _path.push_back(std::move(sp));
        if (closed) close_path();
    }
}

void Canvas2D::fill(bool evenodd) { fill_polys(_path, _state.fill, evenodd); }

void Canvas2D::stroke() {
    Affine inv;
    if (!_img || !_state.xf.invert(inv)) return;
    auto user = _path; // the pen is round before the transform
    transform_paths(user, inv);
    fill_polys(outline(user), _state.stroke, false);
}

void Canvas2D::clip(bool evenodd) {
    if (!_img) return;
    auto next = std::make_shared<ClipMask>();
    next->box = clip_box().intersect(path_bounds(_path));
    if (next->box.empty()) next->box = {};
    const PixelRect& b = next->box;
    const size_t w = static_cast<size_t>(b.x1 - b.x0);
    std::vector<uint8_t> cov(w * static_cast<size_t>(b.y1 - b.y0));
    const ClipMask* old = _state.clip.get();
    fill_path(_path, evenodd, b, [&](int y, int x0, int x1, const uint8_t* c) {
        uint8_t* o = cov.data() + static_cast<size_t>(y - b.y0) * w + (x0 - b.x0);
        const uint8_t* m = old ? old->row(y) : nullptr;
        for (int i = 0; i < x1 - x0; ++i)
            o[i] = m ? div255_round(static_cast<uint32_t>(c[i]) * m[x0 - old->box.x0 + i]) : c[i];
    });
    if (std::any_of(cov.begin(), cov.end(), [](uint8_t c) { return c != 255; })) next->cov = std::move(cov);
    _state.clip = std::move(next);
}

bool Canvas2D::is_point_in_path(float x, float y, bool evenodd) const {
    return all_finite({x, y}) && point_in_path(_path, evenodd, x, y);
}

bool Canvas2D::is_point_in_stroke(float x, float y) const {
    Affine inv;
    if (!_img || !all_finite({x, y}) || !_state.xf.invert(inv)) return false;
    auto user = _path;
    transform_paths(user, inv);
    return point_in_path(outline(user), false, x, y);
}

constexpr float kHangingBaseline = 0.8f; // of the ascent, as other browsers take it

// Glyph positions at the size the font engine rasterises; `unit` converts them to the font size asked for.
struct Canvas2D::TextRun {
    std::vector<ShapedGlyph> glyphs;
    float unit = 1.0f;
    float width = 0.0f;
    float shift_x = 0.0f, shift_y = 0.0f; // from the alignment point to the start of the baseline
    FontMetrics fm;
};

Canvas2D::TextRun Canvas2D::layout(std::string_view text, FontEngine& fonts) const {
    TextRun run;
    const float size = std::clamp(_state.font_size, kMinGlyphPx, kMaxGlyphPx);
    run.unit = _state.font_size / size;
    run.glyphs = fonts.shape_text(text, _state.font_family, size, _state.font_weight, _state.font_italic, _state.font_families.get(), _state.flow);
    for (const ShapedGlyph& g : run.glyphs) run.width = std::max(run.width, (g.x + g.advance) * run.unit);
    run.width += space_glyphs(run.glyphs, text, _state.spacing, 1.0f / run.unit) * run.unit;
    run.fm = fonts.metrics(_state.font_family, size, _state.font_weight, _state.font_italic, _state.font_families.get());
    run.fm.ascent *= run.unit;
    run.fm.descent *= run.unit;
    run.fm.em_ascent *= run.unit;
    run.fm.em_descent *= run.unit;
    if (_state.text_align == "center") run.shift_x = -run.width * 0.5f;
    else if (_state.text_align == "right" || _state.text_align == (_state.start_right ? "start" : "end")) run.shift_x = -run.width;
    const std::string& base = _state.text_baseline;
    if (base == "top") run.shift_y = run.fm.em_ascent;
    else if (base == "hanging") run.shift_y = run.fm.ascent * kHangingBaseline;
    else if (base == "middle") run.shift_y = (run.fm.em_ascent - run.fm.em_descent) * 0.5f;
    else if (base == "bottom") run.shift_y = -run.fm.em_descent;
    else if (base == "ideographic") run.shift_y = -run.fm.descent;
    return run;
}

CanvasTextMetrics Canvas2D::measure_text(std::string_view text, FontEngine& fonts) const {
    const TextRun run = layout(text, fonts);
    CanvasTextMetrics m;
    m.width = run.width;
    m.font_ascent = run.fm.ascent - run.shift_y;
    m.font_descent = run.fm.descent + run.shift_y;
    m.em_ascent = run.fm.em_ascent - run.shift_y;
    m.em_descent = run.fm.em_descent + run.shift_y;
    m.alphabetic = -run.shift_y;
    m.hanging = run.fm.ascent * kHangingBaseline - run.shift_y;
    m.ideographic = -run.fm.descent - run.shift_y;
    bool any = false;
    float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
    const float size = std::clamp(_state.font_size, kMinGlyphPx, kMaxGlyphPx);
    for (const ShapedGlyph& sg : run.glyphs) {
        const auto g = fonts.glyph_shared(sg.codepoint, _state.font_family, size, _state.font_weight, _state.font_italic, _state.font_families.get());
        if (!g || g->width <= 0 || g->height <= 0) continue;
        const float gx = sg.x + sg.dx + static_cast<float>(g->bearing_x), gy = -sg.dy - static_cast<float>(g->bearing_y);
        x0 = any ? std::min(x0, gx) : gx;
        y0 = any ? std::min(y0, gy) : gy;
        x1 = any ? std::max(x1, gx + static_cast<float>(g->width)) : gx + static_cast<float>(g->width);
        y1 = any ? std::max(y1, gy + static_cast<float>(g->height)) : gy + static_cast<float>(g->height);
        any = true;
    }
    if (!any) return m;
    m.left = -(x0 * run.unit + run.shift_x);
    m.right = x1 * run.unit + run.shift_x;
    m.ascent = -(y0 * run.unit + run.shift_y);
    m.descent = y1 * run.unit + run.shift_y;
    return m;
}

std::vector<Subpath> Canvas2D::text_paths(const TextRun& run, float x, float y, float squeeze, FontEngine& fonts) {
    constexpr size_t kMaxCached = 4096;
    if (_glyph_paths.size() > kMaxCached) _glyph_paths.clear();
    const uint64_t font = fonts.font_cache_key(_state.font_family, _state.font_weight, _state.font_italic, _state.font_families.get());
    const float k = _state.font_size / kTracePx;
    std::vector<Subpath> out;
    for (const ShapedGlyph& g : run.glyphs) {
        auto& slot = _glyph_paths[font ^ (static_cast<uint64_t>(g.codepoint) * 0x9E3779B97F4A7C15ULL)];
        if (!slot) {
            // The largest bitmap gives the most exact outline, which then scales to any size.
            const auto bmp = fonts.glyph_shared(g.codepoint, _state.font_family, kTracePx, _state.font_weight, _state.font_italic, _state.font_families.get());
            slot = std::make_shared<const std::vector<Subpath>>(bmp && !bmp->color ? trace_glyph(*bmp) : std::vector<Subpath>{});
        }
        for (const Subpath& sp : *slot) {
            Subpath o = sp;
            for (auto& p : o.pts) p = {x + ((g.x + g.dx) * run.unit + p.first * k) * squeeze, y - g.dy * run.unit + p.second * k};
            out.push_back(std::move(o));
        }
    }
    return out;
}

void Canvas2D::draw_emoji(const TextRun& run, float x, float y, float squeeze, FontEngine& fonts) {
    const float px = std::clamp(_state.font_size * _state.xf.max_scale(), kMinGlyphPx, kMaxGlyphPx);
    const float k = _state.font_size / px;
    for (const ShapedGlyph& sg : run.glyphs) {
        if (sg.codepoint < 0x231Au) continue;
        const auto g = fonts.glyph_shared(sg.codepoint, _state.font_family, px, _state.font_weight, _state.font_italic, _state.font_families.get());
        if (!g || !g->color) continue;
        const float w = static_cast<float>(g->width), h = static_cast<float>(g->height);
        draw_image(*g->color, 0.0f, 0.0f, w, h, x + (sg.x * run.unit + static_cast<float>(g->bearing_x) * k) * squeeze,
                   y - static_cast<float>(g->bearing_y) * k, w * k * squeeze, h * k);
    }
}

void Canvas2D::draw_text(std::string_view text, float x, float y, FontEngine& fonts, float max_width, bool stroked) {
    if (!_img || !_img->valid() || text.empty() || !all_finite({x, y})) return;
    TextRun run = layout(text, fonts);
    const float squeeze = max_width > 0.0f && run.width > max_width ? max_width / run.width : 1.0f;
    x += run.shift_x * squeeze;
    y += run.shift_y;

    const Affine& m = _state.xf;
    const float px = _state.font_size * m.a;
    if (!stroked) draw_emoji(run, x, y, squeeze, fonts);
    const bool upright = !stroked && squeeze == 1.0f && axis_aligned(m) && m.a > 0.0f && std::fabs(m.a - m.d) < 1e-4f * m.a &&
                         px >= kMinGlyphPx && px <= kMaxGlyphPx;
    if (!upright) {
        auto polys = text_paths(run, x, y, squeeze, fonts);
        if (stroked) {
            polys = outline(polys);
        } else {
            transform_paths(polys, m);
        }
        fill_polys(polys, stroked ? _state.stroke : _state.fill, false);
        return;
    }

    // Unrotated text uses the bitmaps of the font engine at whole pixels.
    struct Placed { std::shared_ptr<const GlyphBitmap> g; int x, y; };
    std::vector<Placed> glyphs;
    PixelRect bounds{1 << 28, 1 << 28, -(1 << 28), -(1 << 28)};
    auto whole = [](float v) { return static_cast<int>(std::round(std::clamp(v, -1e8f, 1e8f))); };
    const auto pen = m.apply(x, y);
    for (const ShapedGlyph& sg : run.glyphs) {
        Placed p{fonts.glyph_shared(sg.codepoint, _state.font_family, px, _state.font_weight, _state.font_italic, _state.font_families.get()), 0, 0};
        if (!p.g || p.g->width <= 0 || p.g->height <= 0 || p.g->color) continue;
        p.x = whole(pen.first + (sg.x + sg.dx) * run.unit * m.a) + p.g->bearing_x;
        p.y = whole(pen.second - sg.dy * run.unit * m.a) - p.g->bearing_y;
        bounds = {std::min(bounds.x0, p.x), std::min(bounds.y0, p.y),
                  std::max(bounds.x1, p.x + p.g->width), std::max(bounds.y1, p.y + p.g->height)};
        glyphs.push_back(std::move(p));
    }
    if (glyphs.empty()) return;
    paint([&](const PixelRect& area, const CoverageRow& row) {
        const PixelRect r = area.intersect(bounds);
        if (r.empty()) return;
        const size_t w = static_cast<size_t>(r.x1 - r.x0);
        std::vector<uint8_t> cov(w * static_cast<size_t>(r.y1 - r.y0));
        for (const Placed& p : glyphs) {
            const PixelRect g = r.intersect({p.x, p.y, p.x + p.g->width, p.y + p.g->height});
            for (int gy = g.y0; gy < g.y1; ++gy) {
                const uint8_t* s = p.g->alpha.data() + static_cast<size_t>(gy - p.y) * static_cast<size_t>(p.g->width);
                uint8_t* o = cov.data() + static_cast<size_t>(gy - r.y0) * w;
                for (int gx = g.x0; gx < g.x1; ++gx) {
                    uint8_t& c = o[gx - r.x0];
                    const uint32_t a = s[gx - p.x];
                    c = static_cast<uint8_t>(c + a - div255_round(c * a));
                }
            }
        }
        for (int gy = r.y0; gy < r.y1; ++gy) row(gy, r.x0, r.x1, cov.data() + static_cast<size_t>(gy - r.y0) * w);
    }, bounds, PaintSource(_state.fill, _state.xf, _state.smoothing));
}

void Canvas2D::fill_text(std::string_view text, float x, float y, FontEngine& fonts, float max_width) {
    draw_text(text, x, y, fonts, max_width, false);
}

void Canvas2D::stroke_text(std::string_view text, float x, float y, FontEngine& fonts, float max_width) {
    draw_text(text, x, y, fonts, max_width, true);
}

void Canvas2D::draw_image(const Image& src, float sx, float sy, float sw, float sh,
                          float dx, float dy, float dw, float dh) {
    if (!_img || !all_finite({sx, sy, sw, sh, dx, dy, dw, dh})) return;
    // Negative sizes name the opposite corner and do not mirror the image.
    if (sw < 0.0f) { sx += sw; sw = -sw; }
    if (sh < 0.0f) { sy += sh; sh = -sh; }
    if (dw < 0.0f) { dx += dw; dw = -dw; }
    if (dh < 0.0f) { dy += dh; dh = -dh; }
    if (!(sw > 0.0f && sh > 0.0f && dw > 0.0f && dh > 0.0f)) return;
    Image src_snap;
    {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> slk(src.pixels_mu);
#endif
        if (!src.restore_unlocked()) return;
        src_snap.width = src.width;
        src_snap.height = src.height;
        src_snap.rgba = src.active_rgba();
    }
    // Only the part of the source inside the image is drawn.
    const float kx = dw / sw, ky = dh / sh;
    const float cx0 = std::max(sx, 0.0f), cy0 = std::max(sy, 0.0f);
    const float cx1 = std::min(sx + sw, static_cast<float>(src_snap.width)), cy1 = std::min(sy + sh, static_cast<float>(src_snap.height));
    if (!(cx1 > cx0 && cy1 > cy0)) return;
    const float x = dx + (cx0 - sx) * kx, y = dy + (cy0 - sy) * ky, w = (cx1 - cx0) * kx, h = (cy1 - cy0) * ky;

    PaintSource paint_src(Color::black());
    if (!_state.xf.mul({kx, 0, 0, ky, dx - sx * kx, dy - sy * ky}).invert(paint_src.inv)) return;
    paint_src.set_image(src_snap, _state.smoothing);
    paint_src.sampler.set_bounds(cx0, cy0, cx1, cy1);

    std::vector<Subpath> polys{rect_path(x, y, w, h)};
    transform_paths(polys, _state.xf);
    const auto r = map_rect(_state.xf, x, y, w, h);
    const bool aligned = axis_aligned(_state.xf);
    paint([&](const PixelRect& area, const CoverageRow& row) {
        if (aligned) rect_rows(r[0], r[1], r[2], r[3], area, row);
        else fill_path(polys, false, area, row);
    }, path_bounds(polys), paint_src);
}

void Canvas2D::get_image_data(int x, int y, int w, int h, std::vector<uint8_t>& out_rgba) const {
    if (w <= 0 || h <= 0 || static_cast<int64_t>(w) * h > kMaxPixels) { out_rgba.clear(); return; }
    out_rgba.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0);
    if (!_img) return;
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_img->pixels_mu);
#endif
    if (!_img->valid_unlocked()) return;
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
    if (!_img || !rgba || w <= 0 || h <= 0) return;
    make_writable();
    {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(_img->pixels_mu);
#endif
        if (!_img->valid_unlocked()) return;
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
    }
    mark_mutated();
}

std::string Canvas2D::to_data_url_png() const {
    if (!_img) return "data:image/png;base64,";
    std::vector<uint8_t> png;
    {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(_img->pixels_mu);
#endif
        if (!_img->valid_unlocked()) return "data:image/png;base64,";
        if (!usr::encode_png_rgba(_img->width, _img->height, _img->rgba.data(), png))
            return "data:image/png;base64,";
    }
    return "data:image/png;base64," + base64_encode(png.data(), png.size());
}

} // namespace brwsr
