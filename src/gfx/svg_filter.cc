// SVG <filter> effects
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/svg_filter.h"

#include "core/color.h"
#include "core/str.h"
#include "css/css.h"
#include "gfx/display_index.h"
#include "gfx/effect.h"
#include "gfx/layer_ops.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace brwsr {

namespace {

// A result of the filter: a step of the graph, in premultiplied colours from 0 to 1
struct Pic {
    int       step = gfx::Effect::kSource;
    bool      linear = false; // linearRGB instead of sRGB
    bool      black = false;  // only alpha, the same in both
    PixelRect at{};           // the subregion of the primitive, also beyond the layer
};

float to_linear(float v) { return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f); }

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

// The generator of the reference code of Filter Effects 9.20, by Ken Perlin
class Turbulence {
public:
    Turbulence(float seed) {
        int64_t v = std::clamp<int64_t>(static_cast<int64_t>(std::clamp(seed, -2147483647.0f, 2147483520.0f)), -kM, kM);
        if (v <= 0) v = -(v % (kM - 1)) + 1;
        v = std::min(v, kM - 1);
        const auto next = [&v] { return v = kA * (v % kQ) - kR * (v / kQ), v = v <= 0 ? v + kM : v; };
        for (size_t c = 0; c < 4; ++c) {
            for (size_t i = 0; i < kSize; ++i) {
                float g[2];
                for (float& e : g) e = static_cast<float>(next() % static_cast<int64_t>(2 * kSize) - static_cast<int64_t>(kSize)) / static_cast<float>(kSize);
                const float len = std::hypot(g[0], g[1]);
                _grad[i][c] = len > 0.0f ? std::array<float, 2>{g[0] / len, g[1] / len} : std::array<float, 2>{};
            }
        }
        for (size_t i = 0; i < kSize; ++i) _order[i] = static_cast<uint8_t>(i);
        for (size_t i = kSize - 1; i > 0; --i) std::swap(_order[i], _order[static_cast<size_t>(next()) % kSize]);
    }

    // Noise wraps after `wrap` cells from `wrap_at`; 0 for never
    struct Stitch { int wrap[2] = {0, 0}, wrap_at[2] = {0, 0}; };

    void add(float x, float y, const Stitch* st, bool absolute, float weight, float* out) const {
        const float v[2] = {x + 4096.0f, y + 4096.0f};
        size_t cell[2][2];
        float r[2], s[2];
        for (size_t k = 0; k < 2; ++k) {
            const float whole = std::floor(v[k]);
            r[k] = v[k] - whole;
            s[k] = r[k] * r[k] * (3.0f - 2.0f * r[k]);
            int at[2] = {static_cast<int>(std::clamp(whole, -2e9f, 2e9f)), 0};
            at[1] = at[0] + 1;
            for (size_t e = 0; e < 2; ++e) {
                if (st && st->wrap[k] > 0 && at[e] >= st->wrap_at[k]) at[e] -= st->wrap[k];
                cell[k][e] = static_cast<size_t>(at[e]) % kSize;
            }
        }
        const auto corner = [&](size_t ex, size_t ey) -> const std::array<std::array<float, 2>, 4>& {
            return _grad[_order[(_order[cell[0][ex]] + cell[1][ey]) % kSize]];
        };
        const auto &g00 = corner(0, 0), &g10 = corner(1, 0), &g01 = corner(0, 1), &g11 = corner(1, 1);
        const float x1 = r[0] - 1.0f, y1 = r[1] - 1.0f;
        for (size_t c = 0; c < 4; ++c) {
            const float a0 = r[0] * g00[c][0] + r[1] * g00[c][1], a1 = x1 * g10[c][0] + r[1] * g10[c][1];
            const float b0 = r[0] * g01[c][0] + y1 * g01[c][1], b1 = x1 * g11[c][0] + y1 * g11[c][1];
            const float a = a0 + s[0] * (a1 - a0), b = b0 + s[0] * (b1 - b0), n = a + s[1] * (b - a);
            out[c] += (absolute ? std::fabs(n) : n) * weight;
        }
    }

private:
    static constexpr int64_t kM = 2147483647, kA = 16807, kQ = 127773, kR = 2836;
    static constexpr size_t kSize = 256;
    std::array<uint8_t, kSize> _order{};
    std::array<std::array<std::array<float, 2>, 4>, kSize> _grad{};
};

// Translates a <filter> into a graph of krnl/lib/gfx. For what that has no effect it draws the step itself.
class FilterRun final : gfx::Steps {
public:
    FilterRun(const Node& filter, const SvgFilterFrame& f, int w, int h) : _filter(filter), _f(f), _w(w), _h(h) {
        const bool user = ascii_ieq(trim_view(filter.attr("filterunits")), "userSpaceOnUse");
        _bbox_units = ascii_ieq(trim_view(filter.attr("primitiveunits")), "objectBoundingBox");
        _region = {length(filter, "x", !user, f.w, f.view_w, -0.1f, f.x), length(filter, "y", !user, f.h, f.view_h, -0.1f, f.y),
                   length(filter, "width", !user, f.w, f.view_w, 1.2f, 0.0f), length(filter, "height", !user, f.h, f.view_h, 1.2f, 0.0f)};
    }

    PixelRect area() const { return bounds(_region); }

    float reach() const {
        float sum = 0.0f;
        bool fills = false;
        const auto most = [&](const Node& n, std::string_view name, float def) {
            float v = 0.0f;
            for (const float e : numbers(n.attr(name))) v = std::max(v, std::fabs(e));
            return (n.has_attr(name) ? v : def) * (_bbox_units ? std::max(_f.w, _f.h) : 1.0f);
        };
        for (const auto& ch : _filter.children) {
            if (!ch->is_element()) continue;
            const Node& n = *ch;
            const bool shadow = n.tag == "fedropshadow";
            if (shadow || n.tag == "fegaussianblur") sum += static_cast<float>(gfx::blur_reach(most(n, "stddeviation", shadow ? 2.0f : 0.0f)));
            if (shadow || n.tag == "feoffset") sum += std::max(most(n, "dx", shadow ? 2.0f : 0.0f), most(n, "dy", shadow ? 2.0f : 0.0f));
            if (n.tag == "femorphology") sum += most(n, "radius", 0.0f);
            if (n.tag == "fedisplacementmap") sum += most(n, "scale", 0.0f) * 0.5f;
            if (n.tag == "feconvolvematrix") sum += most(n, "order", 3.0f);
            if (n.tag == "fespecularlighting" || n.tag == "fediffuselighting") sum += 1.0f;
            if (n.tag == "fetile") sum += std::max(_region.w, _region.h);
            fills = fills || n.tag == "feflood" || n.tag == "feturbulence" || n.tag == "feimage" || n.tag == "fetile" || n.tag == "fediffuselighting" ||
                    n.tag == "fecomponenttransfer" || n.tag == "fecolormatrix" || n.tag == "fecomposite" || n.tag == "feconvolvematrix";
        }
        const float edge = std::max({_f.x - _region.x, _f.y - _region.y, _region.x + _region.w - _f.x - _f.w, _region.y + _region.h - _f.y - _f.h, 0.0f});
        return std::ceil(std::min(fills ? std::max(sum, edge) : sum, 1e6f));
    }

    bool run(uint8_t* rgba, bool premultiplied) {
        std::vector<float> px(static_cast<size_t>(_w) * static_cast<size_t>(_h) * 4u);
        for (size_t i = 0; i < px.size(); i += 4) {
            const float a = static_cast<float>(rgba[i + 3]) / 255.0f;
            for (size_t k = 0; k < 3; ++k) px[i + k] = static_cast<float>(rgba[i + k]) / 255.0f * (premultiplied ? 1.0f : a);
            px[i + 3] = a;
        }
        _source.at = bounds(_region);
        if (const PixelRect clip = to_px(_region); clip.intersect({0, 0, _w, _h}).empty() || clip.x0 > 0 || clip.y0 > 0 || clip.x1 < _w || clip.y1 < _h)
            _source.step = keep(add(gfx::Effect::of(gfx::Offset{}), _source), _region);
        _last = _source;
        bool any = false; // others than primitives do nothing
        for (const auto& ch : _filter.children) if (ch->is_element()) any = primitive(*ch) || any;
        // Without primitives nothing is drawn.
        if (!any) std::fill(px.begin(), px.end(), 0.0f);
        else if (const int out = in_space(_last, false).step; out != gfx::Effect::kSource) {
            _graph.resize(static_cast<size_t>(out) + 1u);
            if (!gfx::apply(gfx::Surface::memory(px.data(), _w, _h, gfx::Format::RgbaF), _graph.data(), _graph.size(), this, kMaxBytes)) return false;
        }
        for (size_t i = 0; i < px.size(); i += 4) {
            const float a = std::clamp(px[i + 3], 0.0f, 1.0f);
            for (size_t k = 0; k < 3; ++k) rgba[i + k] = premultiplied ? to_u8(std::min(px[i + k], a)) : a > 0.0f ? to_u8(px[i + k] / a) : uint8_t{0};
            rgba[i + 3] = to_u8(a);
        }
        return true;
    }

private:
    using Own = std::function<void(const float* in, const float* in2, float* out)>; // `out` is transparent before

    int add(gfx::Effect e, const Pic& in = {}, const Pic& in2 = {}) {
        e.in = in.step, e.in2 = in2.step;
        _graph.push_back(e);
        return static_cast<int>(_graph.size()) - 1;
    }
    int add_own(int takes, Own draw, const Pic& in = {}, const Pic& in2 = {}) {
        const int at = add(gfx::Effect::of_caller(takes), in, in2);
        _own[static_cast<size_t>(at)] = std::move(draw);
        return at;
    }
    // Leaves nothing outside of `region`
    int keep(int step, const Rect& region) {
        const PixelRect r = to_px(region).intersect(to_px(_region));
        gfx::Effect& e = _graph[static_cast<size_t>(step)];
        e.cut = true;
        e.keep = {r.x0, r.y0, r.x1, r.y1};
        return step;
    }
    bool draw(size_t i, const gfx::Surface& in, const gfx::Surface& in2, const gfx::Surface& out) override {
        float* px = static_cast<float*>(out.pixels);
        std::fill_n(px, size(), 0.0f);
        _own.at(i)(static_cast<const float*>(in.pixels), static_cast<const float*>(in2.pixels), px);
        return true;
    }
    size_t size() const { return static_cast<size_t>(_w) * static_cast<size_t>(_h) * 4u; }

    Pic in_space(Pic p, bool linear) {
        if (p.linear != linear && !p.black) {
            auto it = _converted.find(p.step);
            if (it == _converted.end()) {
                const int to = add(gfx::Effect::of(linear ? gfx::Space::Linear : gfx::Space::Srgb), p);
                _converted[to] = p.step;
                it = _converted.emplace(p.step, to).first;
            }
            p.step = it->second;
        }
        p.linear = linear;
        return p;
    }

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
        constexpr float kErr = 1e-3f; // whole pixels, without one more for an error of rounding
        auto px = [](float v) { return static_cast<int>(std::clamp(v, -1e6f, 1e6f)); };
        return {px(std::floor(d.x + kErr)), px(std::floor(d.y + kErr)), px(std::ceil(d.x + d.w - kErr)), px(std::ceil(d.y + d.h - kErr))};
    }
    PixelRect to_px(const Rect& r) const { return bounds(r).intersect({0, 0, _w, _h}); }

    Rect subregion(const Node& n) const {
        Rect r = _region;
        const bool box = _bbox_units;
        if (n.has_attr("x")) r.x = length(n, "x", box, _f.w, _f.view_w, 0.0f, _f.x);
        if (n.has_attr("y")) r.y = length(n, "y", box, _f.h, _f.view_h, 0.0f, _f.y);
        if (n.has_attr("width")) r.w = length(n, "width", box, _f.w, _f.view_w, 0.0f, 0.0f);
        if (n.has_attr("height")) r.h = length(n, "height", box, _f.h, _f.view_h, 0.0f, 0.0f);
        return r;
    }

    Pic input(const Node& n, std::string_view name, bool linear) { return in_space(named(n, name), linear); }

    // In the colour space that it has
    Pic named(const Node& n, std::string_view name) {
        const std::string_view id = trim_view(n.attr(name));
        if (id == "SourceAlpha") {
            if (!_alpha.black) {
                gfx::Matrix m;
                m.m[0] = m.m[6] = m.m[12] = 0.0f;
                _alpha = _source;
                _alpha.step = add(gfx::Effect::of(m), _source);
                _alpha.black = true;
            }
            return _alpha;
        }
        if (id == "SourceGraphic") return _source;
        for (size_t i = _results.size(); i-- > 0;)
            if (!id.empty() && _results[i].first == id) return _results[i].second;
        return _last;
    }

    Color color_of(const Node& n, std::string_view name, Color c) const {
        const std::string v = property(n, name);
        if (!v.empty()) parse_css_color_with_current(v, _f.current_color, c);
        return c;
    }

    // Colour of a flood, in the colour space of the primitive.
    std::array<float, 4> flood(const Node& n, bool linear) const {
        const Color c = color_of(n, "flood-color", Color::black());
        float o = 1.0f;
        parse_float(property(n, "flood-opacity"), o);
        const float a = static_cast<float>(c.a) / 255.0f * std::clamp(o, 0.0f, 1.0f);
        std::array<float, 4> out{static_cast<float>(c.r) / 255.0f, static_cast<float>(c.g) / 255.0f, static_cast<float>(c.b) / 255.0f, a};
        for (size_t k = 0; k < 3; ++k) if (linear) out[k] = to_linear(out[k]);
        return out;
    }

    int blur(const Pic& in, const Node& n, std::string_view def) {
        std::vector<float> s = numbers(n.has_attr("stddeviation") ? n.attr("stddeviation") : def);
        if (s.empty() || s[0] < 0.0f || (s.size() > 1 && s[1] < 0.0f)) return add(gfx::Effect::of(gfx::Offset{}), in);
        if (s.size() == 1) s.push_back(s[0]);
        const Affine& m = _f.to_px;
        return add(gfx::Effect::of(gfx::Blur{s[0] * (_bbox_units ? _f.w : 1.0f) * std::hypot(m.a, m.b), s[1] * (_bbox_units ? _f.h : 1.0f) * std::hypot(m.c, m.d),
                                             gfx::Edge::Zero}), in);
    }

    int offset(const Pic& in, const Node& n, float def) {
        float dx = def, dy = def;
        parse_float(n.attr("dx"), dx);
        parse_float(n.attr("dy"), dy);
        if (_bbox_units) { dx *= _f.w; dy *= _f.h; }
        const Affine& m = _f.to_px;
        auto px = [](float v) { return static_cast<int>(std::lround(std::clamp(v, -1e6f, 1e6f))); };
        return add(gfx::Effect::of(gfx::Offset{px(m.a * dx + m.c * dy), px(m.b * dx + m.d * dy)}), in);
    }

    static gfx::Composite composite(const Node& n) {
        using Op = gfx::Composite::Op;
        constexpr std::pair<std::string_view, Op> ops[] = {{"in", Op::In}, {"out", Op::Out}, {"atop", Op::Atop}, {"xor", Op::Xor}, {"lighter", Op::Lighter}, {"arithmetic", Op::Arithmetic}};
        gfx::Composite c;
        for (const auto& [name, op] : ops) if (ascii_ieq(trim_view(n.attr("operator")), name)) c.op = op;
        constexpr std::string_view names[4] = {"k1", "k2", "k3", "k4"};
        for (size_t i = 0; i < 4; ++i) parse_float(n.attr(names[i]), c.k[i]);
        return c;
    }

    // Row-major 4 x 5 matrix on straight colours.
    static gfx::Matrix color_matrix(const Node& n) {
        const std::string_view type = trim_view(n.attr("type"));
        const std::vector<float> v = numbers(n.attr("values"));
        std::array<float, 20> m{1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0};
        auto rgb = [&](std::array<float, 9> c) {
            for (size_t r = 0; r < 3; ++r) for (size_t k = 0; k < 3; ++k) m[r * 5 + k] = c[r * 3 + k];
        };
        if (ascii_ieq(type, "saturate")) {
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
        } else if (v.size() == 20) {
            std::copy(v.begin(), v.end(), m.begin());
        }
        gfx::Matrix out;
        std::copy(m.begin(), m.end(), out.m);
        return out;
    }

    int component_transfer(const Pic& in, const Node& n) {
        struct Func {
            enum class Kind : uint8_t { Identity, Table, Discrete, Linear, Gamma } kind = Kind::Identity;
            std::vector<float> table;
            float slope = 1, intercept = 0, amplitude = 1, exponent = 1, offset = 0;
            float operator()(float c) const {
                const float cnt = static_cast<float>(table.size());
                switch (kind) {
                case Kind::Table: {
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
        using Kind = typename Func::Kind;
        for (Func& f : fs) { // up to two values are a line
            if (f.kind != Kind::Table || f.table.size() > 2) continue;
            f.kind = f.table.empty() ? Kind::Identity : Kind::Linear;
            if (!f.table.empty()) f.slope = f.table.back() - f.table.front(), f.intercept = f.table.front();
        }
        const auto any = [&fs](Kind kind) { return std::any_of(fs.begin(), fs.end(), [kind](const Func& f) { return f.kind == kind; }); };
        if (!any(Kind::Table) && !any(Kind::Discrete)) {
            gfx::Matrix lines;
            gfx::Transfer curves;
            for (size_t k = 0; k < 4; ++k) {
                const Func& f = fs[k];
                if (f.kind == Kind::Linear) curves.amplitude[k] = lines.m[k * 6] = f.slope, curves.offset[k] = lines.m[k * 5 + 4] = f.intercept;
                else if (f.kind == Kind::Gamma) curves.amplitude[k] = f.amplitude, curves.exponent[k] = f.exponent, curves.offset[k] = f.offset;
            }
            return add(any(Kind::Gamma) ? gfx::Effect::of(curves) : gfx::Effect::of(lines), in);
        }
        return add_own(1, [fs, n = size()](const float* from, const float*, float* px) {
            for (size_t i = 0; i < n; i += 4) {
                const float a = std::clamp(from[i + 3], 0.0f, 1.0f), inv = a > 0.0f ? 1.0f / a : 0.0f;
                const float oa = std::clamp(fs[3](a), 0.0f, 1.0f);
                for (size_t k = 0; k < 3; ++k) px[i + k] = std::clamp(fs[k](std::clamp(from[i + k] * inv, 0.0f, 1.0f)), 0.0f, 1.0f) * oa;
                px[i + 3] = oa;
            }
        }, in);
    }

    // Minimum or maximum over a box, one axis after the other, with a queue of candidates per line.
    void morphology(const float* in, float* px, const Node& n) const {
        std::copy_n(in, size(), px);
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
                    float* p = px + (axis == 0 ? index(0, l) : index(l, 0)) + k;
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

    int blend(const Pic& in, const Pic& below, std::string_view name) {
        constexpr std::pair<std::string_view, BlendMode> modes[] = {
            {"normal", BlendMode::Normal}, {"multiply", BlendMode::Multiply}, {"screen", BlendMode::Screen},
            {"overlay", BlendMode::Overlay}, {"darken", BlendMode::Darken}, {"lighten", BlendMode::Lighten},
            {"color-dodge", BlendMode::ColorDodge}, {"color-burn", BlendMode::ColorBurn}, {"hard-light", BlendMode::HardLight},
            {"soft-light", BlendMode::SoftLight}, {"difference", BlendMode::Difference}, {"exclusion", BlendMode::Exclusion},
            {"hue", BlendMode::Hue}, {"saturation", BlendMode::Saturation}, {"color", BlendMode::Color}, {"luminosity", BlendMode::Luminosity}};
        BlendMode mode = BlendMode::Normal;
        for (const auto& [text, m] : modes) if (ascii_ieq(trim_view(name), text)) mode = m;
        if (mode == BlendMode::Normal) return add(gfx::Effect::of(gfx::Composite{}), in, below);
        return add(gfx::Effect::of(blend_of(mode)), in, below);
    }

    std::pair<float, float> number_pair(const Node& n, std::string_view name, float def) const {
        const std::vector<float> v = numbers(n.attr(name));
        return v.empty() ? std::pair{def, def} : std::pair{v[0], v.size() > 1 ? v[1] : v[0]};
    }

    void turbulence(float* px, const Node& n, const Rect& region) const {
        auto [fx, fy] = number_pair(n, "basefrequency", 0.0f);
        Affine inv;
        if (!(fx >= 0.0f && fy >= 0.0f) || !_f.to_px.invert(inv)) return;
        float octaves = 1.0f, seed = 0.0f;
        parse_float(n.attr("numoctaves"), octaves);
        parse_float(n.attr("seed"), seed);
        const int count = static_cast<int>(std::clamp(octaves, 0.0f, 10.0f)); // later ones change no byte
        const bool fractal = ascii_ieq(trim_view(n.attr("type")), "fractalNoise");
        const bool stitch = ascii_ieq(trim_view(n.attr("stitchtiles")), "stitch") && region.w > 0.0f && region.h > 0.0f;
        Turbulence::Stitch first;
        if (stitch) { // whole cells in the tile
            const auto fit = [](float& f, float size) {
                if (!(f > 0.0f)) return;
                const float low = std::floor(size * f) / size, high = std::ceil(size * f) / size;
                f = low > 0.0f && f / low < high / f ? low : high;
            };
            fit(fx, region.w);
            fit(fy, region.h);
            const auto whole = [](float v) { return static_cast<int>(std::clamp(v, -1e6f, 1e6f)); };
            first.wrap[0] = whole(region.w * fx + 0.5f);
            first.wrap[1] = whole(region.h * fy + 0.5f);
            first.wrap_at[0] = whole(region.x * fx + 4096.0f + static_cast<float>(first.wrap[0]));
            first.wrap_at[1] = whole(region.y * fy + 4096.0f + static_cast<float>(first.wrap[1]));
        }
        const Turbulence noise(seed);
        const PixelRect r = to_px(region).intersect(to_px(_region));
        for (int y = r.y0; y < r.y1; ++y) {
            for (int x = r.x0; x < r.x1; ++x) {
                const auto at = inv.apply(static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f);
                float* o = px + index(x, y);
                float u = (at.first + 0.5f) * fx, v = (at.second + 0.5f) * fy, weight = 1.0f;
                Turbulence::Stitch st = first;
                for (int k = 0; k < count; ++k, u *= 2.0f, v *= 2.0f, weight *= 0.5f) {
                    noise.add(u, v, stitch ? &st : nullptr, !fractal, weight, o);
                    for (size_t e = 0; stitch && e < 2; ++e) {
                        st.wrap[e] *= 2;
                        st.wrap_at[e] = 2 * st.wrap_at[e] - 4096;
                    }
                }
                if (fractal) for (size_t c = 0; c < 4; ++c) o[c] = (o[c] + 1.0f) * 0.5f;
                o[3] = std::clamp(o[3], 0.0f, 1.0f);
                for (size_t c = 0; c < 3; ++c) o[c] = std::clamp(o[c], 0.0f, 1.0f) * o[3];
            }
        }
    }

    void tile(const float* in, const PixelRect& at, float* px, const Rect& region) const {
        const int tw = at.x1 - at.x0, th = at.y1 - at.y0;
        if (tw <= 0 || th <= 0) return;
        const PixelRect r = to_px(region);
        const auto from = [](int v, int start, int size) { return start + ((v - start) % size + size) % size; };
        for (int y = r.y0; y < r.y1; ++y) {
            const int sy = from(y, at.y0, th);
            if (sy < 0 || sy >= _h) continue;
            for (int x = r.x0; x < r.x1; ++x) {
                const int sx = from(x, at.x0, tw);
                if (sx >= 0 && sx < _w) std::copy_n(in + index(sx, sy), 4, px + index(x, y));
            }
        }
    }

    void convolve(const float* in, const PixelRect& at, float* px, const Node& n, const Rect& region) const {
        const auto [order_x, order_y] = number_pair(n, "order", 3.0f);
        const std::vector<float> kernel = numbers(n.attr("kernelmatrix"));
        constexpr float kMaxOrder = 1 << 15;
        if (!(order_x >= 1.0f && order_y >= 1.0f && order_x < kMaxOrder && order_y < kMaxOrder)) return;
        const int ox = static_cast<int>(order_x), oy = static_cast<int>(order_y);
        if (kernel.size() != static_cast<size_t>(ox) * static_cast<size_t>(oy)) return;
        float divisor = 0.0f, bias = 0.0f, tx = static_cast<float>(ox / 2), ty = static_cast<float>(oy / 2);
        for (const float k : kernel) divisor += k;
        if (float v = 0.0f; parse_float(n.attr("divisor"), v) && v != 0.0f) divisor = v;
        if (divisor == 0.0f) divisor = 1.0f;
        parse_float(n.attr("bias"), bias);
        parse_float(n.attr("targetx"), tx);
        parse_float(n.attr("targety"), ty);
        if (!(tx >= 0.0f && ty >= 0.0f && tx < order_x && ty < order_y)) return;
        const std::string_view edge = trim_view(n.attr("edgemode"));
        const bool none = ascii_ieq(edge, "none"), wrap = ascii_ieq(edge, "wrap"), keep_alpha = ascii_ieq(trim_view(n.attr("preservealpha")), "true");
        struct Part { int dx, dy; float k; };
        std::vector<Part> parts;
        for (int i = 0; i < oy; ++i)
            for (int j = 0; j < ox; ++j)
                if (const float k = kernel[static_cast<size_t>(oy - i - 1) * static_cast<size_t>(ox) + static_cast<size_t>(ox - j - 1)]; k != 0.0f)
                    parts.push_back({j - static_cast<int>(tx), i - static_cast<int>(ty), k / divisor});
        const PixelRect src = at.intersect({0, 0, _w, _h}), r = to_px(region);
        if (src.empty()) return;
        const auto place = [&](int v, int from, int to) {
            if (v >= from && v < to) return v;
            return none ? -1 : wrap ? from + ((v - from) % (to - from) + (to - from)) % (to - from) : std::clamp(v, from, to - 1);
        };
        for (int y = r.y0; y < r.y1; ++y) {
            for (int x = r.x0; x < r.x1; ++x) {
                float sum[4] = {};
                for (const Part& p : parts) {
                    const int sx = place(x + p.dx, src.x0, src.x1), sy = place(y + p.dy, src.y0, src.y1);
                    if (sx < 0 || sy < 0) continue;
                    const float* c = in + index(sx, sy);
                    const float k = keep_alpha ? c[3] > 0.0f ? p.k / c[3] : 0.0f : p.k;
                    for (size_t e = 0; e < 4; ++e) sum[e] += c[e] * k;
                }
                float* o = px + index(x, y);
                o[3] = keep_alpha ? in[index(x, y) + 3] : std::clamp(sum[3] + bias, 0.0f, 1.0f);
                for (size_t e = 0; e < 3; ++e)
                    o[e] = keep_alpha ? std::clamp(sum[e] + bias, 0.0f, 1.0f) * o[3] : std::clamp(sum[e] + bias, 0.0f, o[3]);
            }
        }
    }

    void displace(const float* in, const float* map, float* px, const Node& n, const Rect& region) const {
        float scale = 0.0f;
        parse_float(n.attr("scale"), scale);
        const auto channel = [&](std::string_view name) {
            const std::string_view v = trim_view(n.attr(name));
            return v == "R" ? size_t{0} : v == "G" ? size_t{1} : v == "B" ? size_t{2} : size_t{3};
        };
        const size_t cx = channel("xchannelselector"), cy = channel("ychannelselector");
        const float kx = scale * (_bbox_units ? _f.w : 1.0f), ky = scale * (_bbox_units ? _f.h : 1.0f);
        const Affine& m = _f.to_px;
        const PixelRect r = to_px(region);
        for (int y = r.y0; y < r.y1; ++y) {
            for (int x = r.x0; x < r.x1; ++x) {
                const float* c = map + index(x, y);
                const auto value = [&](size_t k) { return k == 3 ? c[3] : c[3] > 0.0f ? std::min(c[k] / c[3], 1.0f) : 0.0f; };
                const float dx = kx * (value(cx) - 0.5f), dy = ky * (value(cy) - 0.5f);
                const float sx = std::floor(static_cast<float>(x) + 0.5f + m.a * dx + m.c * dy), sy = std::floor(static_cast<float>(y) + 0.5f + m.b * dx + m.d * dy);
                if (sx >= 0.0f && sy >= 0.0f && sx < static_cast<float>(_w) && sy < static_cast<float>(_h))
                    std::copy_n(in + index(static_cast<int>(sx), static_cast<int>(sy)), 4, px + index(x, y));
            }
        }
    }

    // Light on a surface whose height is the alpha of `in`
    void light(const float* in, const PixelRect& at, float* px, const Node& n, const Rect& region, bool linear, bool specular) const {
        using Vec = std::array<float, 3>;
        const Node* lamp = nullptr;
        for (const auto& ch : n.children)
            if (ch->is_element() && (ch->tag == "fedistantlight" || ch->tag == "fepointlight" || ch->tag == "fespotlight")) { lamp = ch.get(); break; }
        if (!lamp) return;
        const auto number = [](const Node& of, std::string_view name, float v) { parse_float(of.attr(name), v); return v; };
        const auto dot = [](const Vec& a, const Vec& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
        const auto unit = [&](Vec v) {
            const float len = std::sqrt(dot(v, v));
            if (len > 0.0f) for (float& e : v) e /= len;
            return v;
        };
        const Affine& m = _f.to_px;
        const float depth = std::sqrt(std::fabs(m.a * m.d - m.b * m.c));
        const auto point = [&](std::string_view x, std::string_view y, std::string_view z) -> Vec {
            float v[3] = {number(*lamp, x, 0.0f), number(*lamp, y, 0.0f), number(*lamp, z, 0.0f)};
            if (_bbox_units) v[0] = _f.x + v[0] * _f.w, v[1] = _f.y + v[1] * _f.h, v[2] *= std::sqrt((_f.w * _f.w + _f.h * _f.h) * 0.5f);
            const auto p = m.apply(v[0], v[1]);
            return {p.first, p.second, v[2] * depth};
        };
        constexpr float kDeg = 3.14159265f / 180.0f;
        const float height = number(n, "surfacescale", 1.0f) * depth;
        const float strength = std::max(0.0f, number(n, specular ? "specularconstant" : "diffuseconstant", 1.0f));
        const float shine = std::clamp(number(n, "specularexponent", 1.0f), 1.0f, 128.0f);
        const bool distant = lamp->tag == "fedistantlight", spot = lamp->tag == "fespotlight";
        const float az = number(*lamp, "azimuth", 0.0f) * kDeg, el = number(*lamp, "elevation", 0.0f) * kDeg;
        const Vec sun{std::cos(az) * std::cos(el), std::sin(az) * std::cos(el), std::sin(el)};
        const Vec from = distant ? Vec{} : point("x", "y", "z"), to = spot ? point("pointsatx", "pointsaty", "pointsatz") : Vec{};
        const Vec axis = unit({to[0] - from[0], to[1] - from[1], to[2] - from[2]});
        const float focus = std::clamp(number(*lamp, "specularexponent", 1.0f), 1.0f, 128.0f);
        const float cone = std::cos(std::min(std::fabs(number(*lamp, "limitingconeangle", 90.0f)), 90.0f) * kDeg);
        const Color lc = color_of(n, "lighting-color", Color::white());
        Vec color{static_cast<float>(lc.r) / 255.0f, static_cast<float>(lc.g) / 255.0f, static_cast<float>(lc.b) / 255.0f};
        if (linear) for (float& e : color) e = to_linear(e);

        const PixelRect src = at.intersect({0, 0, _w, _h}), r = to_px(region).intersect(src);
        for (int y = r.y0; y < r.y1; ++y) {
            for (int x = r.x0; x < r.x1; ++x) {
                const auto alpha = [&](int ax, int ay) { return in[index(ax, ay) + 3]; };
                // A Sobel filter; at the edges of the picture of the pixels that are there
                const int x0 = std::max(x - 1, src.x0), x1 = std::min(x + 1, src.x1 - 1), y0 = std::max(y - 1, src.y0), y1 = std::min(y + 1, src.y1 - 1);
                float gx = 0.0f, gy = 0.0f, wx = 0.0f, wy = 0.0f;
                for (int ay = y0; ay <= y1; ++ay) {
                    const float w = ay == y ? 2.0f : 1.0f;
                    gx += w * (alpha(x1, ay) - alpha(x0, ay));
                    wx += w * static_cast<float>(x1 - x0);
                }
                for (int ax = x0; ax <= x1; ++ax) {
                    const float w = ax == x ? 2.0f : 1.0f;
                    gy += w * (alpha(ax, y1) - alpha(ax, y0));
                    wy += w * static_cast<float>(y1 - y0);
                }
                const Vec normal = unit({wx > 0.0f ? -2.0f * height * gx / wx : 0.0f, wy > 0.0f ? -2.0f * height * gy / wy : 0.0f, 1.0f});
                const Vec ray = distant ? sun : unit({from[0] - static_cast<float>(x) - 0.5f, from[1] - static_cast<float>(y) - 0.5f, from[2] - height * alpha(x, y)});
                float amount = strength;
                if (spot) {
                    const float along = -dot(ray, axis);
                    constexpr float kSoft = 0.016f; // the edge of the cone
                    amount *= along < cone ? 0.0f : std::pow(along, focus) * std::min(1.0f, (along - cone) / kSoft);
                }
                if (specular) amount *= std::pow(std::max(0.0f, dot(normal, unit({ray[0], ray[1], ray[2] + 1.0f}))), shine);
                else amount *= std::max(0.0f, dot(normal, ray));
                float* o = px + index(x, y);
                for (size_t k = 0; k < 3; ++k) o[k] = std::clamp(amount * color[k], 0.0f, 1.0f);
                o[3] = specular ? std::max({o[0], o[1], o[2]}) : 1.0f;
            }
        }
    }

    // False if it is none
    bool primitive(const Node& n) {
        const std::string_view tag = n.tag;
        std::string space = property(n, "color-interpolation-filters");
        if (space.empty()) space = property(_filter, "color-interpolation-filters");
        const bool linear = !ascii_ieq(space, "sRGB");
        const Rect region = subregion(n);
        Pic out{0, linear, false, bounds(region).intersect(bounds(_region))};
        if (tag == "fegaussianblur") {
            const Pic in = input(n, "in", linear);
            out.step = blur(in, n, "0"), out.black = in.black;
        } else if (tag == "feoffset") {
            const Pic in = input(n, "in", linear);
            out.step = offset(in, n, 0.0f), out.black = in.black;
        } else if (tag == "feflood") {
            const std::array<float, 4> c = flood(n, linear);
            out.step = add(gfx::Effect::of(gfx::Flood{{c[0] * c[3], c[1] * c[3], c[2] * c[3], c[3]}}));
        } else if (tag == "fedropshadow") {
            const Pic in = input(n, "in", linear);
            Pic shade = in;
            shade.step = offset(in, n, 2.0f);
            shade.step = blur(shade, n, "2");
            const std::array<float, 4> c = flood(n, linear);
            shade.step = add(gfx::Effect::of(gfx::Matrix{{0, 0, 0, 0, c[0], 0, 0, 0, 0, c[1], 0, 0, 0, 0, c[2], 0, 0, 0, c[3], 0}}), shade);
            out.step = add(gfx::Effect::of(gfx::Composite{}), in, shade);
        } else if (tag == "femerge") {
            Pic below = out;
            below.step = add(gfx::Effect::of(gfx::Flood{}));
            for (const auto& ch : n.children)
                if (ch->is_element() && ch->tag == "femergenode") below.step = add(gfx::Effect::of(gfx::Composite{}), input(*ch, "in", linear), below);
            out.step = below.step;
        } else if (tag == "feblend") {
            const Pic in = input(n, "in", linear), below = input(n, "in2", linear);
            out.step = blend(in, below, n.attr("mode"));
        } else if (tag == "fecomposite") {
            const Pic in = input(n, "in", linear), below = input(n, "in2", linear);
            out.step = add(gfx::Effect::of(composite(n)), in, below);
        } else if (tag == "fecolormatrix") {
            out.step = add(gfx::Effect::of(color_matrix(n)), input(n, "in", linear));
        } else if (tag == "fecomponenttransfer") {
            out.step = component_transfer(input(n, "in", linear), n);
        } else if (tag == "femorphology") {
            const Pic in = input(n, "in", linear);
            out.step = add_own(1, [this, &n](const float* a, const float*, float* px) { morphology(a, px, n); }, in), out.black = in.black;
        } else if (tag == "feturbulence") {
            out.step = add_own(0, [this, &n, region](const float*, const float*, float* px) { turbulence(px, n, region); });
        } else if (tag == "feimage" && _f.picture) {
            Pic drawn = out;
            drawn.linear = false;
            drawn.step = add_own(0, [this, &n, region](const float*, const float*, float* px) {
                std::vector<uint8_t> rgba(size());
                _f.picture(n, region, rgba);
                for (size_t i = 0; i < rgba.size(); ++i)
                    px[i] = static_cast<float>(rgba[i]) / 255.0f * ((i & 3u) == 3u ? 1.0f : static_cast<float>(rgba[i | 3u]) / 255.0f);
            });
            keep(drawn.step, region);
            out = in_space(drawn, linear);
        } else if (tag == "fetile") {
            const Pic in = input(n, "in", linear);
            out.step = add_own(1, [this, at = in.at, region](const float* a, const float*, float* px) { tile(a, at, px, region); }, in), out.black = in.black;
        } else if (tag == "feconvolvematrix") {
            const Pic in = input(n, "in", linear);
            out.step = add_own(1, [this, &n, at = in.at, region](const float* a, const float*, float* px) { convolve(a, at, px, n, region); }, in);
        } else if (tag == "fedisplacementmap") { // `in` keeps its colour space
            const Pic in = named(n, "in"), map = input(n, "in2", linear);
            out.linear = in.linear, out.black = in.black;
            out.step = add_own(2, [this, &n, region](const float* a, const float* b, float* px) { displace(a, b, px, n, region); }, in, map);
        } else if (tag == "fediffuselighting" || tag == "fespecularlighting") {
            const Pic in = input(n, "in", linear);
            out.step = add_own(1, [this, &n, at = in.at, region, linear, specular = tag == "fespecularlighting"](const float* a, const float*, float* px) {
                light(a, at, px, n, region, linear, specular);
            }, in);
        } else {
            return false;
        }
        keep(out.step, region);
        _last = out;
        if (n.has_attr("result")) _results.emplace_back(std::string(trim_view(n.attr("result"))), _last);
        return true;
    }

    static constexpr size_t kMaxBytes = size_t{320} << 20; // of results that are needed at once, 20 layers of 1024 x 1024
    const Node& _filter;
    const SvgFilterFrame& _f;
    int _w, _h;
    bool _bbox_units = false;
    Rect _region;
    Pic _source, _last, _alpha;
    std::vector<std::pair<std::string, Pic>> _results;
    std::vector<gfx::Effect> _graph;
    std::map<size_t, Own> _own;     // steps that the library has no effect for
    std::map<int, int> _converted;  // the same picture in the other colour space
};

} // namespace

PixelRect svg_filter_area(const Node& filter, const SvgFilterFrame& frame) {
    return FilterRun(filter, frame, 0, 0).area();
}

float svg_filter_reach(const Node& filter, const SvgFilterFrame& frame) { return FilterRun(filter, frame, 0, 0).reach(); }

bool apply_svg_filter(const Node& filter, const SvgFilterFrame& frame, uint8_t* rgba, int w, int h, bool premultiplied) {
    if (!rgba || w <= 0 || h <= 0) return false;
    return FilterRun(filter, frame, w, h).run(rgba, premultiplied);
}

} // namespace brwsr
