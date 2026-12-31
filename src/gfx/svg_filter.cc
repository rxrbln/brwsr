// SVG <filter> effects
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/svg_filter.h"

#include "core/color.h"
#include "core/str.h"
#include "css/css.h"
#include "gfx/blur.h"
#include "gfx/display_index.h"
#include "gfx/layer_ops.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace brwsr {

namespace {

// Premultiplied colours from 0 to 1.
struct Pixels {
    std::vector<float> px;
    bool linear = false; // linearRGB instead of sRGB
};
using PixelsRef = std::shared_ptr<const Pixels>;

float to_linear(float v) { return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f); }
float to_srgb(float v) { return v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f; }

// Calls f(rgb, alpha) with the straight colour of every visible pixel and multiplies it again.
template <class F> void map_straight(std::vector<float>& px, F f) {
    for (size_t i = 0; i < px.size(); i += 4) {
        const float a = px[i + 3];
        if (a <= 0.0f) continue;
        float c[3] = {px[i] / a, px[i + 1] / a, px[i + 2] / a};
        f(c);
        for (size_t k = 0; k < 3; ++k) px[i + k] = std::clamp(c[k], 0.0f, 1.0f) * a;
    }
}

PixelsRef in_space(const PixelsRef& p, bool linear) {
    if (p->linear == linear) return p;
    auto out = std::make_shared<Pixels>(*p);
    out->linear = linear;
    map_straight(out->px, [linear](float* c) {
        for (int k = 0; k < 3; ++k)
            if (c[k] > 0.0f && c[k] < 1.0f) c[k] = linear ? to_linear(c[k]) : to_srgb(c[k]);
    });
    return out;
}

std::vector<float> numbers(std::string_view s) {
    std::vector<float> out;
    size_t p = 0;
    while (p < s.size()) {
        while (p < s.size() && (is_ascii_space(s[p]) || s[p] == ',')) ++p;
        const size_t b = p;
        while (p < s.size() && !is_ascii_space(s[p]) && s[p] != ',') ++p;
        float v = 0.0f;
        if (p > b && parse_float(s.substr(b, p - b), v)) out.push_back(v);
    }
    return out;
}

// Presentation attribute or inline style of a primitive.
std::string property(const Node& n, std::string_view name) {
    std::string v(n.attr(name));
    if (n.has_attr("style"))
        for (const Declaration& d : parse_inline_style(n.attr("style")))
            if (ascii_ieq(d.property, name)) v = d.value;
    return std::string(trim_view(v));
}

class FilterRun {
public:
    FilterRun(const Node& filter, const SvgFilterFrame& f, int w, int h) : _filter(filter), _f(f), _w(w), _h(h) {
        const bool user = ascii_ieq(trim_view(filter.attr("filterunits")), "userSpaceOnUse");
        _bbox_units = ascii_ieq(trim_view(filter.attr("primitiveunits")), "objectBoundingBox");
        _region = {length(filter, "x", !user, f.w, f.view_w, -0.1f, f.x), length(filter, "y", !user, f.h, f.view_h, -0.1f, f.y),
                   length(filter, "width", !user, f.w, f.view_w, 1.2f, 0.0f), length(filter, "height", !user, f.h, f.view_h, 1.2f, 0.0f)};
    }

    PixelRect area() const { return bounds(_region); }

    bool run(uint8_t* rgba) {
        auto src = std::make_shared<Pixels>();
        src->px.resize(static_cast<size_t>(_w) * static_cast<size_t>(_h) * 4u);
        const PixelRect clip = to_px(_region);
        for (int y = clip.y0; y < clip.y1; ++y) {
            for (int x = clip.x0; x < clip.x1; ++x) {
                const size_t i = index(x, y);
                const float a = static_cast<float>(rgba[i + 3]) / 255.0f;
                for (size_t k = 0; k < 3; ++k) src->px[i + k] = static_cast<float>(rgba[i + k]) / 255.0f * a;
                src->px[i + 3] = a;
            }
        }
        _source = _last = src;
        bool any = false;
        for (const auto& ch : _filter.children) {
            if (!ch->is_element()) continue;
            if (!primitive(*ch)) return false;
            any = true;
        }
        // Without primitives nothing is drawn.
        const PixelsRef out = any ? in_space(_last, false) : std::make_shared<Pixels>(Pixels{std::vector<float>(src->px.size()), false});
        for (size_t i = 0; i < out->px.size(); i += 4) {
            const float a = std::clamp(out->px[i + 3], 0.0f, 1.0f);
            for (size_t k = 0; k < 3; ++k) rgba[i + k] = a > 0.0f ? to_u8(out->px[i + k] / a) : uint8_t{0};
            rgba[i + 3] = to_u8(a);
        }
        return true;
    }

private:
    static uint8_t to_u8(float v) { return static_cast<uint8_t>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); }
    size_t index(int x, int y) const { return (static_cast<size_t>(y) * static_cast<size_t>(_w) + static_cast<size_t>(x)) * 4u; }

    // `of_box`: a fraction of `box`; otherwise user units, or a percentage of `view`.
    float length(const Node& n, std::string_view name, bool of_box, float box, float view, float def, float origin) const {
        float v = def;
        std::string_view s = trim_view(n.attr(name));
        const bool pct = !s.empty() && s.back() == '%';
        if (pct) s.remove_suffix(1);
        const bool given = parse_float(s, v);
        if (!given) return def * box + origin;
        if (pct) v *= 0.01f;
        if (of_box) return v * box + origin;
        return pct ? v * view : v;
    }

    PixelRect bounds(const Rect& r) const {
        const Affine& m = _f.to_px;
        const float t[6] = {m.a, m.b, m.c, m.d, m.e, m.f};
        const Rect d = rect_transform(t, r);
        auto px = [](float v) { return static_cast<int>(std::lround(std::clamp(v, -1e6f, 1e6f))); };
        return {px(d.x), px(d.y), px(d.x + d.w), px(d.y + d.h)};
    }
    PixelRect to_px(const Rect& r) const { return bounds(r).intersect({0, 0, _w, _h}); }

    PixelRect subregion(const Node& n) const {
        Rect r = _region;
        const bool box = _bbox_units;
        if (n.has_attr("x")) r.x = length(n, "x", box, _f.w, _f.view_w, 0.0f, _f.x);
        if (n.has_attr("y")) r.y = length(n, "y", box, _f.h, _f.view_h, 0.0f, _f.y);
        if (n.has_attr("width")) r.w = length(n, "width", box, _f.w, _f.view_w, 0.0f, 0.0f);
        if (n.has_attr("height")) r.h = length(n, "height", box, _f.h, _f.view_h, 0.0f, 0.0f);
        return to_px(r).intersect(to_px(_region));
    }

    PixelsRef input(const Node& n, std::string_view name, bool linear) const {
        const std::string_view id = trim_view(n.attr(name));
        if (id == "SourceAlpha") {
            auto a = std::make_shared<Pixels>();
            a->linear = linear;
            a->px.resize(_source->px.size());
            for (size_t i = 3; i < a->px.size(); i += 4) a->px[i] = _source->px[i];
            return a;
        }
        if (id == "SourceGraphic") return in_space(_source, linear);
        for (size_t i = _results.size(); i-- > 0;)
            if (!id.empty() && _results[i].first == id) return in_space(_results[i].second, linear);
        return in_space(_last, linear);
    }

    // Colour of a flood, premultiplied and in the colour space of the primitive.
    std::array<float, 4> flood(const Node& n, bool linear) const {
        Color c = Color::black();
        const std::string v = property(n, "flood-color");
        if (!v.empty()) parse_css_color_with_current(v, _f.current_color, c);
        float o = 1.0f;
        parse_float(property(n, "flood-opacity"), o);
        const float a = static_cast<float>(c.a) / 255.0f * std::clamp(o, 0.0f, 1.0f);
        std::array<float, 4> out{static_cast<float>(c.r) / 255.0f, static_cast<float>(c.g) / 255.0f, static_cast<float>(c.b) / 255.0f, a};
        for (size_t k = 0; k < 3; ++k) out[k] = (linear ? to_linear(out[k]) : out[k]) * a;
        return out;
    }

    void blur(std::vector<float>& px, const Node& n, std::string_view def) const {
        std::vector<float> s = numbers(n.has_attr("stddeviation") ? n.attr("stddeviation") : def);
        if (s.empty() || s[0] < 0.0f || (s.size() > 1 && s[1] < 0.0f)) return;
        if (s.size() == 1) s.push_back(s[0]);
        const Affine& m = _f.to_px;
        gaussian_blur(px.data(), _w, _h, 4, s[0] * (_bbox_units ? _f.w : 1.0f) * std::hypot(m.a, m.b),
                      s[1] * (_bbox_units ? _f.h : 1.0f) * std::hypot(m.c, m.d));
    }

    std::vector<float> offset(const std::vector<float>& in, const Node& n, float def) const {
        float dx = def, dy = def;
        parse_float(n.attr("dx"), dx);
        parse_float(n.attr("dy"), dy);
        if (_bbox_units) { dx *= _f.w; dy *= _f.h; }
        const Affine& m = _f.to_px;
        auto px = [](float v) { return static_cast<int>(std::lround(std::clamp(v, -1e6f, 1e6f))); };
        const int ox = px(m.a * dx + m.c * dy), oy = px(m.b * dx + m.d * dy);
        std::vector<float> out(in.size());
        const int x0 = std::max(0, ox), x1 = std::min(_w, _w + ox);
        if (x0 >= x1) return out;
        for (int y = std::max(0, oy); y < std::min(_h, _h + oy); ++y) {
            const auto from = in.begin() + static_cast<ptrdiff_t>(index(x0 - ox, y - oy));
            std::copy(from, from + static_cast<ptrdiff_t>(x1 - x0) * 4, out.begin() + static_cast<ptrdiff_t>(index(x0, y)));
        }
        return out;
    }

    static void over(std::vector<float>& below, const std::vector<float>& top) {
        for (size_t i = 0; i < below.size(); i += 4) {
            const float inv = 1.0f - top[i + 3];
            for (size_t k = 0; k < 4; ++k) below[i + k] = top[i + k] + below[i + k] * inv;
        }
    }

    static void composite(std::vector<float>& a, const std::vector<float>& b, const Node& n) {
        const std::string_view op = trim_view(n.attr("operator"));
        const bool arithmetic = ascii_ieq(op, "arithmetic"), lighter = ascii_ieq(op, "lighter");
        const bool in = ascii_ieq(op, "in"), out = ascii_ieq(op, "out"), atop = ascii_ieq(op, "atop"), exclusive = ascii_ieq(op, "xor");
        float k1 = 0, k2 = 0, k3 = 0, k4 = 0;
        parse_float(n.attr("k1"), k1);
        parse_float(n.attr("k2"), k2);
        parse_float(n.attr("k3"), k3);
        parse_float(n.attr("k4"), k4);
        for (size_t i = 0; i < a.size(); i += 4) {
            const float aa = a[i + 3], ba = b[i + 3];
            float fa = 1.0f, fb = 1.0f - aa; // over
            if (in) { fa = ba; fb = 0.0f; }
            else if (out) { fa = 1.0f - ba; fb = 0.0f; }
            else if (atop) { fa = ba; }
            else if (exclusive) { fa = 1.0f - ba; }
            else if (lighter) { fb = 1.0f; }
            for (size_t k = 4; k-- > 0;) {
                const float s = a[i + k], d = b[i + k];
                const float v = arithmetic ? k1 * s * d + k2 * s + k3 * d + k4 : s * fa + d * fb;
                a[i + k] = std::clamp(v, 0.0f, k == 3 ? 1.0f : a[i + 3]); // colours stay premultiplied
            }
        }
    }

    // Row-major 4 x 5 matrix on straight colours.
    static bool color_matrix(std::vector<float>& px, const Node& n) {
        const std::string_view type = trim_view(n.attr("type"));
        const std::vector<float> v = numbers(n.attr("values"));
        std::array<float, 20> m{1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0};
        auto rgb = [&](std::array<float, 9> c) {
            for (size_t r = 0; r < 3; ++r) for (size_t k = 0; k < 3; ++k) m[r * 5 + k] = c[r * 3 + k];
        };
        if (type.empty() || ascii_ieq(type, "matrix")) {
            if (v.size() == 20) std::copy(v.begin(), v.end(), m.begin());
        } else if (ascii_ieq(type, "saturate")) {
            const float s = v.empty() ? 1.0f : v[0];
            rgb({0.213f + 0.787f * s, 0.715f - 0.715f * s, 0.072f - 0.072f * s, 0.213f - 0.213f * s, 0.715f + 0.285f * s,
                 0.072f - 0.072f * s, 0.213f - 0.213f * s, 0.715f - 0.715f * s, 0.072f + 0.928f * s});
        } else if (ascii_ieq(type, "hueRotate")) {
            const float a = (v.empty() ? 0.0f : v[0]) * 3.14159265f / 180.0f, c = std::cos(a), s = std::sin(a);
            rgb({0.213f + c * 0.787f - s * 0.213f, 0.715f - c * 0.715f - s * 0.715f, 0.072f - c * 0.072f + s * 0.928f,
                 0.213f - c * 0.213f + s * 0.143f, 0.715f + c * 0.285f + s * 0.140f, 0.072f - c * 0.072f - s * 0.283f,
                 0.213f - c * 0.213f - s * 0.787f, 0.715f - c * 0.715f + s * 0.715f, 0.072f + c * 0.928f + s * 0.072f});
        } else if (ascii_ieq(type, "luminanceToAlpha")) {
            m = {};
            m[15] = 0.2126f; m[16] = 0.7152f; m[17] = 0.0722f;
        } else {
            return false;
        }
        for (size_t i = 0; i < px.size(); i += 4) {
            const float a = px[i + 3], inv = a > 0.0f ? 1.0f / a : 0.0f;
            const float c[4] = {px[i] * inv, px[i + 1] * inv, px[i + 2] * inv, a};
            float o[4];
            for (size_t r = 0; r < 4; ++r)
                o[r] = std::clamp(m[r * 5] * c[0] + m[r * 5 + 1] * c[1] + m[r * 5 + 2] * c[2] + m[r * 5 + 3] * c[3] + m[r * 5 + 4], 0.0f, 1.0f);
            for (size_t k = 0; k < 3; ++k) px[i + k] = o[k] * o[3];
            px[i + 3] = o[3];
        }
        return true;
    }

    static void component_transfer(std::vector<float>& px, const Node& n) {
        struct Func {
            enum class Kind : uint8_t { Identity, Table, Discrete, Linear, Gamma } kind = Kind::Identity;
            std::vector<float> table;
            float slope = 1, intercept = 0, amplitude = 1, exponent = 1, offset = 0;
            float operator()(float c) const {
                const float cnt = static_cast<float>(table.size());
                switch (kind) {
                case Kind::Table: {
                    if (table.size() < 2) return table.empty() ? c : table[0];
                    const float at = c * (cnt - 1.0f);
                    const size_t k = std::min(static_cast<size_t>(at), table.size() - 2);
                    return table[k] + (at - static_cast<float>(k)) * (table[k + 1] - table[k]);
                }
                case Kind::Discrete:
                    return table.empty() ? c : table[std::min(static_cast<size_t>(c * cnt), table.size() - 1)];
                case Kind::Linear: return slope * c + intercept;
                case Kind::Gamma: return amplitude * std::pow(c, exponent) + offset;
                case Kind::Identity: break;
                }
                return c;
            }
        };
        std::array<Func, 4> fs;
        for (const auto& ch : n.children) {
            if (!ch->is_element()) continue;
            constexpr std::string_view names[4] = {"fefuncr", "fefuncg", "fefuncb", "fefunca"};
            const auto at = std::find(std::begin(names), std::end(names), std::string_view(ch->tag));
            if (at == std::end(names)) continue;
            Func f;
            const std::string_view type = trim_view(ch->attr("type"));
            if (ascii_ieq(type, "table")) f.kind = Func::Kind::Table;
            else if (ascii_ieq(type, "discrete")) f.kind = Func::Kind::Discrete;
            else if (ascii_ieq(type, "linear")) f.kind = Func::Kind::Linear;
            else if (ascii_ieq(type, "gamma")) f.kind = Func::Kind::Gamma;
            f.table = numbers(ch->attr("tablevalues"));
            parse_float(ch->attr("slope"), f.slope);
            parse_float(ch->attr("intercept"), f.intercept);
            parse_float(ch->attr("amplitude"), f.amplitude);
            parse_float(ch->attr("exponent"), f.exponent);
            parse_float(ch->attr("offset"), f.offset);
            fs[static_cast<size_t>(at - std::begin(names))] = std::move(f);
        }
        for (size_t i = 0; i < px.size(); i += 4) {
            const float a = std::clamp(px[i + 3], 0.0f, 1.0f), inv = a > 0.0f ? 1.0f / a : 0.0f;
            const float oa = std::clamp(fs[3](a), 0.0f, 1.0f);
            for (size_t k = 0; k < 3; ++k) px[i + k] = std::clamp(fs[k](std::clamp(px[i + k] * inv, 0.0f, 1.0f)), 0.0f, 1.0f) * oa;
            px[i + 3] = oa;
        }
    }

    // Minimum or maximum over a box, one axis after the other, with a queue of candidates per line.
    void morphology(std::vector<float>& px, const Node& n) const {
        std::vector<float> r = numbers(n.attr("radius"));
        if (r.empty()) return;
        if (r.size() == 1) r.push_back(r[0]);
        const Affine& m = _f.to_px;
        const float rx = r[0] * (_bbox_units ? _f.w : 1.0f) * std::hypot(m.a, m.b), ry = r[1] * (_bbox_units ? _f.h : 1.0f) * std::hypot(m.c, m.d);
        if (rx < 0.0f || ry < 0.0f || (rx <= 0.0f && ry <= 0.0f)) return;
        const bool dilate = ascii_ieq(trim_view(n.attr("operator")), "dilate");
        std::vector<float> line;
        std::vector<int> queue;
        for (int axis = 0; axis < 2; ++axis) {
            const int cnt = axis == 0 ? _w : _h, lines = axis == 0 ? _h : _w;
            const int rad = static_cast<int>(std::lround(std::min(axis == 0 ? rx : ry, static_cast<float>(cnt))));
            if (rad <= 0) continue;
            const size_t step = axis == 0 ? 4u : static_cast<size_t>(_w) * 4u;
            line.resize(static_cast<size_t>(cnt));
            for (int l = 0; l < lines; ++l) {
                for (size_t k = 0; k < 4; ++k) {
                    float* p = px.data() + (axis == 0 ? index(0, l) : index(l, 0)) + k;
                    for (int i = 0; i < cnt; ++i) line[static_cast<size_t>(i)] = p[static_cast<size_t>(i) * step];
                    // Pixels outside the layer are transparent, which matters for erode only.
                    auto at = [&](int i) { return i < 0 || i >= cnt ? 0.0f : line[static_cast<size_t>(i)]; };
                    queue.clear();
                    size_t head = 0;
                    for (int i = -rad; i < cnt + rad; ++i) {
                        while (queue.size() > head && (dilate ? at(queue.back()) <= at(i) : at(queue.back()) >= at(i))) queue.pop_back();
                        queue.push_back(i);
                        const int c = i - rad;
                        if (c < 0) continue;
                        while (queue[head] < c - rad) ++head;
                        p[static_cast<size_t>(c) * step] = at(queue[head]);
                    }
                }
            }
        }
    }

    static void blend(std::vector<float>& top, const std::vector<float>& below, std::string_view name) {
        constexpr std::pair<std::string_view, BlendMode> modes[] = {
            {"normal", BlendMode::Normal}, {"multiply", BlendMode::Multiply}, {"screen", BlendMode::Screen},
            {"overlay", BlendMode::Overlay}, {"darken", BlendMode::Darken}, {"lighten", BlendMode::Lighten},
            {"color-dodge", BlendMode::ColorDodge}, {"color-burn", BlendMode::ColorBurn}, {"hard-light", BlendMode::HardLight},
            {"soft-light", BlendMode::SoftLight}, {"difference", BlendMode::Difference}, {"exclusion", BlendMode::Exclusion},
            {"hue", BlendMode::Hue}, {"saturation", BlendMode::Saturation}, {"color", BlendMode::Color}, {"luminosity", BlendMode::Luminosity}};
        BlendMode mode = BlendMode::Normal;
        for (const auto& [text, m] : modes) if (ascii_ieq(trim_view(name), text)) mode = m;
        std::vector<uint8_t> s(top.size()), d(top.size());
        std::transform(top.begin(), top.end(), s.begin(), to_u8);
        std::transform(below.begin(), below.end(), d.begin(), to_u8);
        const std::vector<uint8_t> cov(top.size() / 4u, 255);
        blend_row(d.data(), s.data(), cov.data(), static_cast<int>(cov.size()), mode);
        std::transform(d.begin(), d.end(), top.begin(), [](uint8_t v) { return static_cast<float>(v) / 255.0f; });
    }

    bool primitive(const Node& n) {
        const std::string_view tag = n.tag;
        if (tag == "title" || tag == "desc" || tag == "metadata" || tag == "script" || tag == "style") return true;
        std::string space = property(n, "color-interpolation-filters");
        if (space.empty()) space = property(_filter, "color-interpolation-filters");
        const bool linear = !ascii_ieq(space, "sRGB");
        auto out = std::make_shared<Pixels>();
        out->linear = linear;
        std::vector<float>& px = out->px;
        if (tag == "fegaussianblur") {
            px = input(n, "in", linear)->px;
            blur(px, n, "0");
        } else if (tag == "feoffset") {
            px = offset(input(n, "in", linear)->px, n, 0.0f);
        } else if (tag == "feflood") {
            const std::array<float, 4> c = flood(n, linear);
            px.resize(_source->px.size());
            for (size_t i = 0; i < px.size(); ++i) px[i] = c[i & 3u];
        } else if (tag == "fedropshadow") {
            const PixelsRef in = input(n, "in", linear);
            px = offset(in->px, n, 2.0f);
            blur(px, n, "2");
            const std::array<float, 4> c = flood(n, linear);
            for (size_t i = 0; i < px.size(); i += 4) {
                const float a = px[i + 3];
                for (size_t k = 0; k < 4; ++k) px[i + k] = c[k] * a;
            }
            over(px, in->px);
        } else if (tag == "femerge") {
            px.resize(_source->px.size());
            for (const auto& ch : n.children)
                if (ch->is_element() && ch->tag == "femergenode") over(px, input(*ch, "in", linear)->px);
        } else if (tag == "feblend") {
            px = input(n, "in", linear)->px;
            blend(px, input(n, "in2", linear)->px, n.attr("mode"));
        } else if (tag == "fecomposite") {
            px = input(n, "in", linear)->px;
            composite(px, input(n, "in2", linear)->px, n);
        } else if (tag == "fecolormatrix") {
            px = input(n, "in", linear)->px;
            if (!color_matrix(px, n)) return false;
        } else if (tag == "fecomponenttransfer") {
            px = input(n, "in", linear)->px;
            component_transfer(px, n);
        } else if (tag == "femorphology") {
            px = input(n, "in", linear)->px;
            morphology(px, n);
        } else {
            return false;
        }
        const PixelRect keep = subregion(n);
        for (int y = 0; y < _h; ++y) {
            const bool inside = y >= keep.y0 && y < keep.y1 && keep.x1 > keep.x0;
            const auto row = px.begin() + static_cast<ptrdiff_t>(index(0, y));
            std::fill(row, row + static_cast<ptrdiff_t>(inside ? keep.x0 : _w) * 4, 0.0f);
            if (inside) std::fill(row + static_cast<ptrdiff_t>(keep.x1) * 4, row + static_cast<ptrdiff_t>(_w) * 4, 0.0f);
        }
        _last = out;
        if (n.has_attr("result")) {
            if ((_results.size() + 1) * px.size() > kMaxHeld) return false;
            _results.emplace_back(std::string(trim_view(n.attr("result"))), _last);
        }
        return true;
    }

    static constexpr size_t kMaxHeld = 64u << 20; // floats in named results, 16 layers of 1024 x 1024
    const Node& _filter;
    const SvgFilterFrame& _f;
    int _w, _h;
    bool _bbox_units = false;
    Rect _region;
    PixelsRef _source, _last;
    std::vector<std::pair<std::string, PixelsRef>> _results;
};

} // namespace

PixelRect svg_filter_area(const Node& filter, const SvgFilterFrame& frame) {
    return FilterRun(filter, frame, 0, 0).area();
}

bool apply_svg_filter(const Node& filter, const SvgFilterFrame& frame, uint8_t* rgba, int w, int h) {
    if (!rgba || w <= 0 || h <= 0) return false;
    return FilterRun(filter, frame, w, h).run(rgba);
}

} // namespace brwsr
