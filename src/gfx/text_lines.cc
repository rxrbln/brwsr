// Underlines, overlines and lines through text: where they are, their patterns, and the gaps around descenders
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/text_lines.h"

#include "core/text.h"

#include <algorithm>
#include <cmath>

namespace brwsr {

namespace {

using Gaps = std::vector<std::pair<float, float>>;

// The space between `dash` long pieces that is nearest to `gap` and lets the line end with a piece
float fitted_gap(float length, float dash, float gap) {
    const float n = std::floor((length + gap) / (dash + gap));
    const float fewer = n > 1.0f ? (length - n * dash) / (n - 1.0f) : gap, more = n >= 1.0f ? (length - (n + 1.0f) * dash) / n : 0.0f;
    return more <= 0.0f || std::fabs(fewer - gap) < std::fabs(more - gap) ? fewer : more;
}

class Lines {
public:
    Lines(const DrawCmd& cmd, const TextPlace& at, FontEngine& fonts) : _cmd(cmd), _at(at), _fonts(fonts) {
        const float css = cmd.lines.thickness == TextLines::kAuto ? cmd.font_size * 0.1f : cmd.lines.thickness;
        _raw = std::max(1.0f, css) * at.scale;
        _solid = std::max(1.0f, std::round(cmd.lines.used_thickness(cmd.font_size) * at.scale));
        auto glyphs = fonts.shape_text(cmd.text, cmd.font_family, at.font_px, cmd.font_weight, cmd.font_italic, cmd.font_families.get(), cmd.flow);
        space_glyphs(glyphs, cmd.text, cmd.spacing(), at.scale);
        for (const ShapedGlyph& g : glyphs) {
            _glyphs.push_back({g.codepoint, at.x + g.x + g.dx, g.dy});
            _end = std::max(at.x, at.x + g.x + g.advance);
        }
    }

    // `y` is the upper edge; a second line and a wave are `side` of it: 1 below, -1 above
    void draw(TextLineStyle style, Color color, float y, int side, bool skips, std::vector<LinePiece>& out) const {
        if (color.transparent() || _end <= _at.x) return;
        skips = skips && _cmd.lines.skip_ink;
        switch (style) {
        case TextLineStyle::Solid:
        case TextLineStyle::Double: {
            const float first = place(y), second = first + static_cast<float>(side < 0 ? -1 : 1) * (_solid + _at.scale);
            const bool two = style == TextLineStyle::Double;
            const Gaps gaps = skips ? ink(two ? std::min(first, second) : first, (two ? std::max(first, second) : first) + _solid) : Gaps{};
            plain(first, color, gaps, out);
            if (two) plain(second, color, gaps, out);
            break;
        }
        case TextLineStyle::Dotted:
        case TextLineStyle::Dashed: pattern(style == TextLineStyle::Dotted, color, y, skips, out); break;
        case TextLineStyle::Wavy: wave(color, y + static_cast<float>(side) * (_raw + _at.scale) + 0.5f * _at.scale, skips, out); break;
        }
    }
    float solid() const { return _solid; }
    float raw() const { return _raw; }

private:
    struct Glyph { uint32_t cp; float x, dy; };

    float place(float y) const { return _at.whole ? std::floor(y + 0.5f) : y; }

    // The parts of the line that are free, because glyphs cross the pixel rows from y0 to y1
    Gaps ink(float y0, float y1) const {
        Gaps gaps;
        const float k = _at.font_px / std::clamp(_at.font_px, kMinGlyphPx, kMaxGlyphPx), wider = std::min(_raw, 13.0f * _at.scale);
        for (const Glyph& at : _glyphs) {
            if (is_ideographic(at.cp)) continue;
            const GlyphBitmap& g = _fonts.glyph(at.cp, _cmd.font_family, _at.font_px, _cmd.font_weight, _cmd.font_italic, _cmd.font_families.get());
            if (g.alpha.empty()) continue;
            const float top = place(_at.baseline - at.dy) - static_cast<float>(g.bearing_y) * k;
            const int r0 = std::clamp(static_cast<int>(std::floor((y0 - top) / k + 0.5f)), 0, g.height), r1 = std::clamp(static_cast<int>(std::ceil((y1 - top) / k - 0.5f)), r0, g.height);
            int from = -1, to = -1;
            uint8_t most = 0, left = 0, right = 0;
            for (int x = 0; x < g.width; ++x) {
                uint8_t a = 0;
                for (int r = r0; r < r1; ++r) a = std::max(a, g.alpha[static_cast<size_t>(r) * static_cast<size_t>(g.width) + static_cast<size_t>(x)]);
                if (a < 16) continue;
                if (from < 0) { from = x; left = a; }
                to = x;
                right = a;
                most = std::max(most, a);
            }
            if (most < 128) continue;
            // Pixels at the edges are covered in part
            const float x0 = place(at.x) + (static_cast<float>(g.bearing_x + from) + 1.0f - static_cast<float>(left) / 255.0f) * k;
            const float x1 = place(at.x) + (static_cast<float>(g.bearing_x + to) + static_cast<float>(right) / 255.0f) * k;
            gaps.emplace_back(std::floor(x0 - wider + 0.5f), std::floor(x1 + wider + 0.5f));
        }
        std::sort(gaps.begin(), gaps.end());
        return gaps;
    }

    // What the gaps leave of a part of the line
    template <class Use>
    static void outside(const Gaps& gaps, float x0, float x1, Use use) {
        for (const auto& [from, to] : gaps) {
            if (from >= x1) break;
            if (from > x0) use(x0, from);
            x0 = std::max(x0, to);
        }
        if (x0 < x1) use(x0, x1);
    }

    void plain(float y, Color color, const Gaps& gaps, std::vector<LinePiece>& out) const {
        const float x0 = place(_at.x), x1 = place(_end);
        outside(gaps, x0, x1, [&](float a, float b) { out.push_back({{a, y, b - a, _solid}, color}); });
    }

    void pattern(bool dots, Color color, float y, bool skips, std::vector<LinePiece>& out) const {
        const float width = std::max(1.0f, std::round(_raw / _at.scale)) * _at.scale, left = std::floor(_at.x / _at.scale) * _at.scale;
        const float right = std::floor(_end / _at.scale) * _at.scale, length = right - left; // whole pixels of the page
        const bool thin = width < 3.0f * _at.scale, round = dots && width > 3.0f * _at.scale;
        float mid = std::floor(y / _at.scale + std::max(_raw / _at.scale * 0.5f, 0.5f)) * _at.scale;
        if (static_cast<int>(std::lround(width / _at.scale)) & 1) mid += 0.5f * _at.scale;
        const float dash = dots ? width : width * (thin ? 3.0f : 2.0f), gap = fitted_gap(length, dash, dots || !thin ? width : width * 2.0f);
        const Gaps gaps = skips ? ink(mid - _raw * 0.5f, mid + _raw * 0.5f) : Gaps{};
        for (float x = left; x < right - 0.01f; x += std::max(dash + gap, 1.0f)) {
            const float to = std::min(x + dash, right);
            outside(gaps, x, to, [&](float a, float b) {
                if (round && a == x && b == to) out.push_back({{a, mid - _raw * 0.5f, b - a, _raw}, color, _raw * 0.5f});
                else soft({a, mid - _raw * 0.5f, b - a, _raw}, color, out);
            });
        }
    }

    // Periods of one cubic curve with its handles above and below the middle, drawn by columns of pixels
    void wave(Color color, float mid, bool skips, std::vector<LinePiece>& out) const {
        const float css = _raw / _at.scale, period = (1.0f + 2.0f * std::round(2.0f * css + 0.5f)) * _at.scale, handle = (0.5f + std::round(3.0f * css + 0.5f)) * _at.scale;
        const float reach = handle * 0.2887f + _raw * 0.5f;
        const Gaps gaps = skips ? ink(mid - reach, mid + reach) : Gaps{};
        outside(gaps, _at.x, _end, [&](float a, float b) {
            for (float x = a; x < b; x = std::floor(x) + 1.0f) {
                const float to = std::min(std::floor(x) + 1.0f, b), want = std::fmod((x + to) * 0.5f - _at.x, period) / period;
                float lo = 0.0f, hi = 1.0f, t = want;
                for (int i = 0; i < 16; ++i) {
                    (1.5f * t * (1.0f - t) + t * t * t < want ? lo : hi) = t;
                    t = (lo + hi) * 0.5f;
                }
                const float up = 3.0f * t * (1.0f - t) * (1.0f - 2.0f * t) * handle;
                const float slope = 3.0f * (1.0f - 6.0f * t + 6.0f * t * t) * handle / ((1.5f - 3.0f * t + 3.0f * t * t) * period);
                const float thick = _raw * std::sqrt(1.0f + slope * slope);
                soft({x, mid + up - thick * 0.5f, to - x, thick}, color, out);
            }
        });
    }

    // A rectangle whose edges cover pixels in part
    void soft(const Rect& r, Color color, std::vector<LinePiece>& out) const {
        const auto cuts = [](float from, float to, float (&at)[4]) {
            at[0] = std::floor(from);
            at[3] = std::ceil(to);
            at[1] = std::min(std::ceil(from), at[3]);
            at[2] = std::max(std::floor(to), at[1]);
        };
        float xs[4], ys[4];
        cuts(r.x, r.x + r.w, xs);
        cuts(r.y, r.y + r.h, ys);
        const auto part = [](float a, float b, float from, float to) { return b > a ? std::max(0.0f, std::min(b, to) - std::max(a, from)) / (b - a) : 0.0f; };
        for (int j = 0; j < 3; ++j)
            for (int i = 0; i < 3; ++i) {
                Color c = color;
                c.a = clamp_u8(static_cast<float>(c.a) * part(xs[i], xs[i + 1], r.x, r.x + r.w) * part(ys[j], ys[j + 1], r.y, r.y + r.h));
                if (c.a) out.push_back({{xs[i], ys[j], xs[i + 1] - xs[i], ys[j + 1] - ys[j]}, c});
            }
    }

    const DrawCmd& _cmd;
    const TextPlace _at;
    FontEngine& _fonts;
    std::vector<Glyph> _glyphs;
    float _raw = 1.0f, _solid = 1.0f, _end = 0.0f;
};

} // namespace

TextLinePieces text_line_pieces(const DrawCmd& cmd, const TextPlace& at, FontEngine& fonts) {
    TextLinePieces out;
    const TextLines& l = cmd.lines;
    if (!l.any()) return out;
    const Lines lines(cmd, at, fonts);
    const auto exact = [](TextLineStyle s) { return s != TextLineStyle::Solid && s != TextLineStyle::Double; };
    if (l.under) lines.draw(l.under_style, l.under_color, at.baseline + l.under_y(cmd.font_size) * at.scale, 1, true, out.below);
    if (l.over) lines.draw(l.over_style, l.over_color, at.baseline - at.ascent - (exact(l.over_style) ? lines.raw() : lines.solid()), -1, true, out.below);
    if (l.through) lines.draw(l.through_style, l.through_color, at.baseline + TextLines::through_y(at.ascent, l.used_thickness(cmd.font_size) * at.scale), 0, false, out.above);
    return out;
}

} // namespace brwsr
