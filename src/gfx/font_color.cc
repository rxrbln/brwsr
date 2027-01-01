// Glyphs in several colours: the tables COLR (versions 0 and 1) and CPAL of OpenType
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "core/stack.h"
#include "gfx/font.h"
#include "gfx/font_file.h"
#include "gfx/gradient_ramp.h"
#include "gfx/image.h"
#include "gfx/layer_ops.h"
#include "gfx/path_raster.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <utility>

namespace brwsr {

namespace {

constexpr float kDegree = 3.14159265358979323846f / 180.0f;
constexpr uint32_t kTextColor = 0xFFFFu;

// Porter-Duff factors in the order of CompositeMode: of the source and of the backdrop, by the alpha of the other one
enum class Factor : uint8_t { Zero, One, Alpha, Rest };
constexpr std::pair<Factor, Factor> kPorterDuff[] = {
    {Factor::Zero, Factor::Zero}, {Factor::One, Factor::Zero}, {Factor::Zero, Factor::One}, {Factor::One, Factor::Rest},
    {Factor::Rest, Factor::One}, {Factor::Alpha, Factor::Zero}, {Factor::Zero, Factor::Alpha}, {Factor::Rest, Factor::Zero},
    {Factor::Zero, Factor::Rest}, {Factor::Alpha, Factor::Rest}, {Factor::Rest, Factor::Alpha}, {Factor::Rest, Factor::Rest},
    {Factor::One, Factor::One},
};
constexpr BlendMode kBlend[] = {
    BlendMode::Screen, BlendMode::Overlay, BlendMode::Darken, BlendMode::Lighten, BlendMode::ColorDodge, BlendMode::ColorBurn, BlendMode::HardLight,
    BlendMode::SoftLight, BlendMode::Difference, BlendMode::Exclusion, BlendMode::Multiply, BlendMode::Hue, BlendMode::Saturation, BlendMode::Color, BlendMode::Luminosity,
};

class ColorPainter {
public:
    ColorPainter(const FontFile& file, float em_px, Color text) : _file(file), _colr(file.colr()), _cpal(file.cpal()), _s(file.scale(em_px)), _em(em_px), _text(text) {}

    bool draw(uint32_t gid, GlyphBitmap& out) {
        const size_t paint = base_paint(gid);
        uint32_t first = 0, count = 0;
        if (!paint && !base_layers(gid, first, count)) return false;
        const int far = static_cast<int>(_em * 8.0f) + 16; // as for other glyphs
        PixelRect limit{-far, -far, far, far};
        const bool clipped = paint && clip_box(gid, limit);
        _box = {};
        if (paint) measure(paint, {}, clipped ? &limit : nullptr);
        else for (uint32_t i = 0; i < count; ++i) include(path_bounds(shape(layer(first + i).first, {})));
        _box = _box.intersect(limit);
        out.advance = _file.advance(gid, _em);
        if (_box.empty()) return true;
        Layer picture = empty_layer();
        if (paint) {
            _steps = kMostSteps;
            draw_paint(paint, {}, picture);
        } else {
            for (uint32_t i = 0; i < count; ++i) {
                const auto [part, entry] = layer(first + i);
                const Color c = palette(entry, 1.0f);
                fill(shape(part, {}), picture, [&](int, int, int n, uint8_t* row) { solid(c, n, row); });
            }
        }
        store(picture, out);
        return true;
    }

private:
    using Layer = std::vector<uint8_t>; // premultiplied RGBA of _box
    static constexpr size_t kMostSteps = 1u << 16; // a damaged font can use a part any number of times

    const FontFile& _file;
    FontBytes _colr, _cpal;
    float _s, _em;
    Color _text;
    PixelRect _box;
    size_t _steps = kMostSteps;

    int width() const { return _box.x1 - _box.x0; }
    Layer empty_layer() const { return Layer(static_cast<size_t>(width()) * static_cast<size_t>(_box.y1 - _box.y0) * 4u); }
    void include(const PixelRect& r) {
        if (r.empty()) return;
        _box = _box.empty() ? r : PixelRect{std::min(_box.x0, r.x0), std::min(_box.y0, r.y0), std::max(_box.x1, r.x1), std::max(_box.y1, r.y1)};
    }

    // Records that start with a glyph and are sorted by it; the offset of the one for `gid`, or 0
    size_t find(size_t at, uint32_t count, size_t size, uint32_t gid) const {
        uint32_t lo = 0, hi = count;
        while (lo < hi) {
            const uint32_t mid = lo + (hi - lo) / 2;
            if (_colr.u16(at + mid * size) < gid) lo = mid + 1;
            else hi = mid;
        }
        const size_t e = at + lo * size;
        return lo < count && e + size <= _colr.n && _colr.u16(e) == gid ? e : 0;
    }

    size_t base_paint(uint32_t gid) const {
        const size_t list = _colr.u16(0) ? _colr.u32(14) : 0;
        const size_t e = list ? find(list + 4, _colr.u32(list), 6, gid) : 0;
        return e ? list + _colr.u32(e + 2) : 0;
    }

    bool base_layers(uint32_t gid, uint32_t& first, uint32_t& count) const {
        const size_t e = _colr.u32(4) ? find(_colr.u32(4), _colr.u16(2), 6, gid) : 0;
        if (!e) return false;
        first = _colr.u16(e + 2);
        count = first < _colr.u16(12) ? std::min(_colr.u16(e + 4), _colr.u16(12) - first) : 0;
        return true;
    }

    std::pair<uint32_t, uint32_t> layer(uint32_t i) const { // glyph, colour
        const size_t e = _colr.u32(8) + size_t{i} * 4;
        return {_colr.u16(e), _colr.u16(e + 2)};
    }

    bool clip_box(uint32_t gid, PixelRect& limit) const {
        const size_t list = _colr.u32(22);
        for (uint32_t i = 0; list && i < _colr.u32(list + 1); ++i) {
            const size_t e = list + 5 + size_t{i} * 7;
            if (e + 7 > _colr.n || gid < _colr.u16(e)) break;
            if (gid > _colr.u16(e + 2)) continue;
            const size_t b = list + offset24(e + 4);
            const uint32_t var = _colr.u8(b) == 2 ? _colr.u32(b + 9) : UINT32_MAX;
            const auto side = [&](uint32_t k) { return static_cast<float>(_colr.s16(b + 1 + k * 2)) + delta(var, k); };
            const PixelRect r{static_cast<int>(std::floor(side(0) * _s)), static_cast<int>(std::floor(-side(3) * _s)),
                              static_cast<int>(std::ceil(side(2) * _s)), static_cast<int>(std::ceil(-side(1) * _s))};
            limit = limit.intersect(r);
            return true;
        }
        return false;
    }

    uint32_t offset24(size_t at) const { return _colr.u8(at) << 16 | _colr.u16(at + 1); }
    float delta(uint32_t base, uint32_t i) const { return base == UINT32_MAX ? 0.0f : _file.colr_delta(base + i); }

    Color palette(uint32_t entry, float alpha) const {
        Color c = _text;
        if (entry != kTextColor) {
            const size_t at = _cpal.u32(8) + (size_t{_cpal.u16(12)} + entry) * 4;
            if (entry >= _cpal.u16(2) || at + 4 > _cpal.n) return Color::clear();
            c = {static_cast<uint8_t>(_cpal.u8(at + 2)), static_cast<uint8_t>(_cpal.u8(at + 1)), static_cast<uint8_t>(_cpal.u8(at)), static_cast<uint8_t>(_cpal.u8(at + 3))};
        }
        c.a = static_cast<uint8_t>(std::lround(static_cast<float>(c.a) * std::clamp(alpha, 0.0f, 1.0f)));
        return c;
    }

    // The outline of a glyph in pixels; `m` is in pixels too, with y downwards
    std::vector<Subpath> shape(uint32_t gid, const Affine& m) const {
        std::vector<Subpath> out;
        _file.contours(gid, _em, out);
        for (Subpath& p : out) for (auto& pt : p.pts) pt = m.apply(pt.first, pt.second);
        return out;
    }

    static void solid(Color c, int n, uint8_t* row) {
        const auto part = [&](uint8_t v) { return static_cast<uint8_t>((v * c.a + 127) / 255); };
        for (int i = 0; i < n; ++i, row += 4) { row[0] = part(c.r); row[1] = part(c.g); row[2] = part(c.b); row[3] = c.a; }
    }

    // `colors(x, y, n, row)` gives the premultiplied pixels of a part of a row
    template <typename F>
    void fill(const std::vector<Subpath>& polys, Layer& to, F&& colors) {
        std::vector<uint8_t> row(static_cast<size_t>(width()) * 4u);
        fill_path(polys, false, _box, [&](int y, int x0, int x1, const uint8_t* cov) {
            colors(x0, y, x1 - x0, row.data());
            blend_row(pixel(to, x0, y), row.data(), cov, x1 - x0, BlendMode::Normal);
        });
    }

    uint8_t* pixel(Layer& l, int x, int y) const { return l.data() + (static_cast<size_t>(y - _box.y0) * static_cast<size_t>(width()) + static_cast<size_t>(x - _box.x0)) * 4u; }

    static bool is_fill(uint32_t format) { return format >= 2 && format <= 9; }

    // Formats 12 to 31: the change of the coordinates, in pixels
    Affine transform_of(size_t at, uint32_t format) const {
        const bool varies = format & 1u;
        const uint32_t kind = format & ~1u;
        const auto fraction = [&](size_t i, uint32_t base, uint32_t k) { return _colr.f2dot14(at + 4 + i * 2) + delta(base, k) / 16384.0f; };
        const auto units = [&](size_t i, uint32_t base, uint32_t k) { return static_cast<float>(_colr.s16(at + 4 + i * 2)) + delta(base, k); };
        // Of font units with y upwards
        const auto pixels = [&](float xx, float yx, float xy, float yy, float dx, float dy) { return Affine{xx, -yx, -xy, yy, dx * _s, -dy * _s}; };
        if (kind == 12) {
            const size_t t = at + offset24(at + 4);
            const uint32_t base = varies ? _colr.u32(t + 24) : UINT32_MAX;
            const auto v = [&](uint32_t i) { return (static_cast<float>(static_cast<int32_t>(_colr.u32(t + i * 4))) + delta(base, i)) / 65536.0f; };
            return pixels(v(0), v(1), v(2), v(3), v(4), v(5));
        }
        // The number of values, and of those before the centre
        const bool one = kind == 20 || kind == 22 || kind == 24 || kind == 26;
        const uint32_t own = one ? 1 : 2;
        const bool centred = kind == 18 || kind == 22 || kind == 26 || kind == 30;
        const uint32_t base = varies ? _colr.u32(at + 4 + (own + (centred ? 2 : 0)) * 2) : UINT32_MAX;
        Affine m;
        if (kind == 14) return pixels(1.0f, 0.0f, 0.0f, 1.0f, units(0, base, 0), units(1, base, 1));
        const float a = fraction(0, base, 0), b = one ? a : fraction(1, base, 1);
        if (kind <= 22) {
            m = pixels(a, 0.0f, 0.0f, b, 0.0f, 0.0f);
        } else if (kind <= 26) {
            const float r = a * 180.0f * kDegree;
            m = pixels(std::cos(r), std::sin(r), -std::sin(r), std::cos(r), 0.0f, 0.0f);
        } else {
            m = pixels(1.0f, std::tan(b * 180.0f * kDegree), -std::tan(a * 180.0f * kDegree), 1.0f, 0.0f, 0.0f);
        }
        if (!centred) return m;
        const float cx = units(own, base, own) * _s, cy = -units(own + 1, base, own + 1) * _s;
        return Affine{1, 0, 0, 1, cx, cy}.mul(m).mul({1, 0, 0, 1, -cx, -cy});
    }

    // Finds out which pixels are painted; what has no shape fills the `clip`
    void measure(size_t at, const Affine& m, const PixelRect* clip) {
        if (at >= _colr.n || stack_low() || _steps == 0) return;
        --_steps;
        const uint32_t format = _colr.u8(at);
        if (format == 1) each_layer(at, [&](size_t p) { measure(p, m, clip); });
        else if (is_fill(format)) { if (clip) include(*clip); }
        else if (format == 10) include(path_bounds(shape(_colr.u16(at + 4), m)));
        else if (format == 11) { if (const size_t p = base_paint(_colr.u16(at + 1))) measure(p, m, clip); }
        else if (format >= 12 && format <= 31) measure(at + offset24(at + 1), m.mul(transform_of(at, format)), clip);
        else if (format == 32) for (const size_t o : {size_t{1}, size_t{5}}) measure(at + offset24(at + o), m, clip);
    }

    template <typename F>
    void each_layer(size_t at, F&& f) const {
        const size_t list = _colr.u32(18);
        const uint32_t first = _colr.u32(at + 2), count = _colr.u8(at + 1);
        for (uint32_t i = 0; list && i < count && first < _colr.u32(list) && i < _colr.u32(list) - first; ++i)
            f(list + _colr.u32(list + 4 + (size_t{first} + i) * 4));
    }

    void draw_paint(size_t at, const Affine& m, Layer& to) {
        if (at >= _colr.n || stack_low() || _steps == 0) return;
        --_steps;
        const uint32_t format = _colr.u8(at);
        if (format == 1) {
            each_layer(at, [&](size_t p) { draw_paint(p, m, to); });
        } else if (is_fill(format)) {
            const float x0 = static_cast<float>(_box.x0), y0 = static_cast<float>(_box.y0), x1 = static_cast<float>(_box.x1), y1 = static_cast<float>(_box.y1);
            fill_with(at, format, {{{{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}}, true}}, m, to);
        } else if (format == 10) {
            const auto polys = shape(_colr.u16(at + 4), m);
            const size_t inner = at + offset24(at + 1);
            if (const uint32_t f = _colr.u8(inner); is_fill(f)) return fill_with(inner, f, polys, m, to);
            Layer part = empty_layer();
            draw_paint(inner, m, part);
            fill(polys, to, [&](int x, int y, int n, uint8_t* row) { std::copy_n(pixel(part, x, y), static_cast<size_t>(n) * 4u, row); });
        } else if (format == 11) {
            if (const size_t p = base_paint(_colr.u16(at + 1))) draw_paint(p, m, to);
        } else if (format >= 12 && format <= 31) {
            draw_paint(at + offset24(at + 1), m.mul(transform_of(at, format)), to);
        } else if (format == 32) {
            Layer backdrop = empty_layer(), source = empty_layer();
            draw_paint(at + offset24(at + 5), m, backdrop);
            draw_paint(at + offset24(at + 1), m, source);
            composite(backdrop, source, _colr.u8(at + 4));
            const std::vector<uint8_t> whole(backdrop.size() / 4u, 255);
            blend_row(to.data(), backdrop.data(), whole.data(), static_cast<int>(whole.size()), BlendMode::Normal);
        }
    }

    static void composite(Layer& backdrop, const Layer& source, uint32_t mode) {
        if (mode >= std::size(kPorterDuff)) {
            const size_t i = mode - std::size(kPorterDuff);
            const std::vector<uint8_t> whole(backdrop.size() / 4u, 255);
            blend_row(backdrop.data(), source.data(), whole.data(), static_cast<int>(whole.size()), i < std::size(kBlend) ? kBlend[i] : BlendMode::Normal);
            return;
        }
        const auto factor = [](Factor f, int alpha) { return f == Factor::Zero ? 0 : f == Factor::One ? 255 : f == Factor::Alpha ? alpha : 255 - alpha; };
        for (size_t p = 0; p < backdrop.size(); p += 4) {
            const int fs = factor(kPorterDuff[mode].first, backdrop[p + 3]), fb = factor(kPorterDuff[mode].second, source[p + 3]);
            for (size_t k = 0; k < 4; ++k) backdrop[p + k] = static_cast<uint8_t>(std::min(255, (source[p + k] * fs + backdrop[p + k] * fb + 127) / 255));
        }
    }

    // `at`: a colour line, at most 10 bytes for each stop
    GradientRamp ramp(size_t at, bool varies, float length_px) const {
        std::vector<GradientRamp::Stop> stops;
        for (uint32_t i = 0; i < _colr.u16(at + 1); ++i) {
            const size_t e = at + 3 + size_t{i} * (varies ? 10 : 6);
            if (e + 6 > _colr.n) break;
            const uint32_t base = varies ? _colr.u32(e + 6) : UINT32_MAX;
            stops.push_back({_colr.f2dot14(e) + delta(base, 0) / 16384.0f, palette(_colr.u16(e + 2), _colr.f2dot14(e + 4) + delta(base, 1) / 16384.0f)});
        }
        std::stable_sort(stops.begin(), stops.end(), [](const auto& a, const auto& b) { return a.position < b.position; });
        const uint32_t extend = _colr.u8(at);
        return GradientRamp(stops, extend == 1 ? GradientRamp::Spread::Repeat : extend == 2 ? GradientRamp::Spread::Reflect : GradientRamp::Spread::Pad, length_px);
    }

    void fill_with(size_t at, uint32_t format, const std::vector<Subpath>& polys, const Affine& m, Layer& to) {
        const bool varies = format & 1u;
        if (format <= 3) {
            const float alpha = _colr.f2dot14(at + 3) + delta(varies ? _colr.u32(at + 5) : UINT32_MAX, 0) / 16384.0f;
            const Color c = palette(_colr.u16(at + 1), alpha);
            fill(polys, to, [&](int, int, int n, uint8_t* row) { solid(c, n, row); });
            return;
        }
        Affine back;
        if (!m.invert(back)) return;
        const size_t line = at + offset24(at + 1);
        const uint32_t base = varies ? _colr.u32(at + (format >= 8 ? 12 : 16)) : UINT32_MAX;
        const auto x = [&](uint32_t i) { return (static_cast<float>(_colr.s16(at + 4 + i * 2)) + delta(base, i)) * _s; };
        const auto y = [&](uint32_t i) { return -x(i); };
        const auto radius = [&](uint32_t i) { return std::max(0.0f, (static_cast<float>(_colr.u16(at + 4 + i * 2)) + delta(base, i)) * _s); };
        // place(x, y, t) tells where a point is on the line of colours, or that it has none
        const auto paint = [&](const GradientRamp& colors, auto&& place) {
            if (colors.empty()) return;
            fill(polys, to, [&](int x0, int py, int n, uint8_t* row) {
                for (int i = 0; i < n; ++i) {
                    const auto p = back.apply(static_cast<float>(x0 + i) + 0.5f, static_cast<float>(py) + 0.5f);
                    float t = 0.0f;
                    if (place(p.first, p.second, t)) std::copy_n(colors.at(t), 4, row + static_cast<size_t>(i) * 4u);
                    else std::fill_n(row + static_cast<size_t>(i) * 4u, 4, uint8_t{0});
                }
            });
        };
        const float zoom = m.max_scale();
        if (format <= 5) {
            // The colours run across the line from the first to the third point
            const float ax = x(0), ay = y(1), nx = -(y(5) - ay), ny = x(4) - ax, len = nx * nx + ny * ny;
            if (len <= 0.0f) return;
            const float k = ((x(2) - ax) * nx + (y(3) - ay) * ny) / len, dx = nx * k, dy = ny * k, dd = dx * dx + dy * dy;
            if (dd <= 0.0f) return;
            paint(ramp(line, varies, std::sqrt(dd) * zoom), [&](float px, float py, float& t) { t = ((px - ax) * dx + (py - ay) * dy) / dd; return true; });
        } else if (format <= 7) {
            const float ax = x(0), ay = y(1), r0 = radius(2), cx = x(3) - ax, cy = y(4) - ay, dr = radius(5) - r0, a = cx * cx + cy * cy - dr * dr;
            if (cx == 0.0f && cy == 0.0f && dr == 0.0f) return;
            // The largest t whose circle, with a radius from 0 on, goes through the point
            paint(ramp(line, varies, std::max(std::hypot(cx, cy), std::fabs(dr)) * zoom), [&](float px, float py, float& t) {
                const float dx = px - ax, dy = py - ay, b = dx * cx + dy * cy + r0 * dr, c = dx * dx + dy * dy - r0 * r0;
                if (std::fabs(a) < 1e-6f) {
                    if (b == 0.0f) return false;
                    t = c / (2.0f * b);
                    return r0 + t * dr >= 0.0f;
                }
                const float root = b * b - a * c;
                if (root < 0.0f) return false;
                const float q = std::sqrt(root), t0 = (b + q) / a, t1 = (b - q) / a;
                t = std::max(t0, t1);
                if (r0 + t * dr < 0.0f) t = std::min(t0, t1);
                return r0 + t * dr >= 0.0f;
            });
        } else {
            const auto angle = [&](uint32_t i) { return (_colr.f2dot14(at + 4 + i * 2) + delta(base, i) / 16384.0f + 1.0f) * 180.0f; };
            const float cx = x(0), cy = y(1), from = angle(2), sweep = angle(3) - from;
            if (sweep == 0.0f) return;
            paint(ramp(line, varies, std::hypot(static_cast<float>(width()), static_cast<float>(_box.y1 - _box.y0)) * zoom), [&](float px, float py, float& t) {
                float deg = std::atan2(cy - py, px - cx) / kDegree; // against the clock
                if (deg < 0.0f) deg += 360.0f;
                t = (deg - from) / sweep;
                return true;
            });
        }
    }

    void store(const Layer& picture, GlyphBitmap& out) const {
        auto img = std::make_shared<Image>();
        out.width = img->width = width();
        out.height = img->height = _box.y1 - _box.y0;
        out.bearing_x = _box.x0;
        out.bearing_y = -_box.y0;
        img->rgba = picture;
        out.alpha.resize(picture.size() / 4u);
        for (size_t i = 0; i < out.alpha.size(); ++i) {
            uint8_t* p = img->rgba.data() + i * 4u;
            const int a = out.alpha[i] = p[3];
            for (int k = 0; a && k < 3; ++k) p[k] = static_cast<uint8_t>(std::min(255, (p[k] * 255 + a / 2) / a));
        }
        out.color = std::move(img);
    }
};

} // namespace

bool draw_color_glyph(const FontFile& file, uint32_t gid, float em_px, Color text, GlyphBitmap& out) {
    return file.colr().n && ColorPainter(file, em_px, text).draw(gid, out);
}

} // namespace brwsr
