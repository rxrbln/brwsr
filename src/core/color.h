// CSS Color 4 RGBA8 representation and parser
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/str.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string_view>

namespace brwsr {

struct Color {
    uint8_t r = 0, g = 0, b = 0, a = 0;

    constexpr bool operator==(const Color& o) const { return r == o.r && g == o.g && b == o.b && a == o.a; }
    constexpr bool transparent() const { return a == 0; }
    constexpr uint32_t to_rgba32() const {
        return (static_cast<uint32_t>(r) << 24) |
               (static_cast<uint32_t>(g) << 16) |
               (static_cast<uint32_t>(b) << 8)  |
               static_cast<uint32_t>(a);
    }

    static constexpr Color rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) {
        return {r, g, b, a};
    }
    static constexpr Color rgb(uint8_t r, uint8_t g, uint8_t b) { return {r, g, b, 255}; }
    static constexpr Color black() { return {0, 0, 0, 255}; }
    static constexpr Color white() { return {255, 255, 255, 255}; }
    static constexpr Color clear() { return {0, 0, 0, 0}; }
};

inline uint8_t clamp_u8(float v) {
    if (v <= 0.0f) return 0;
    if (v >= 255.0f) return 255;
    return static_cast<uint8_t>(v + 0.5f);
}

inline Color hsl_to_rgba(float h, float s, float l, float a) {
    h = std::fmod(h, 360.0f);
    if (h < 0.0f) h += 360.0f;
    s = std::clamp(s, 0.0f, 1.0f);
    l = std::clamp(l, 0.0f, 1.0f);
    float c = (1.0f - std::fabs(2.0f * l - 1.0f)) * s;
    float x = c * (1.0f - std::fabs(std::fmod(h / 60.0f, 2.0f) - 1.0f));
    float m = l - c * 0.5f;
    float r = 0, g = 0, b = 0;
    if (h < 60) { r = c; g = x; }
    else if (h < 120) { r = x; g = c; }
    else if (h < 180) { g = c; b = x; }
    else if (h < 240) { g = x; b = c; }
    else if (h < 300) { r = x; b = c; }
    else { r = c; b = x; }
    return {clamp_u8((r + m) * 255.0f), clamp_u8((g + m) * 255.0f),
            clamp_u8((b + m) * 255.0f), clamp_u8(std::clamp(a, 0.0f, 1.0f) * 255.0f)};
}

inline bool parse_css_color(std::string_view raw, Color& out) {
    std::string_view s = trim_view(raw);
    if (s.empty()) return false;

    if (s[0] == '#') {
        std::string_view h = s.substr(1);
        if (h.size() == 3 || h.size() == 4) {
            int r = hex_val(h[0]), g = hex_val(h[1]), b = hex_val(h[2]);
            int a = (h.size() == 4) ? hex_val(h[3]) : 15;
            if (r < 0 || g < 0 || b < 0 || a < 0) return false;
            out = {static_cast<uint8_t>(r * 17), static_cast<uint8_t>(g * 17),
                   static_cast<uint8_t>(b * 17), static_cast<uint8_t>(a * 17)};
            return true;
        }
        if (h.size() == 6 || h.size() == 8) {
            int v[8]{};
            for (size_t i = 0; i < h.size(); ++i) {
                v[i] = hex_val(h[i]);
                if (v[i] < 0) return false;
            }
            uint8_t a = (h.size() == 8) ? static_cast<uint8_t>((v[6] << 4) | v[7]) : 255;
            out = {static_cast<uint8_t>((v[0] << 4) | v[1]),
                   static_cast<uint8_t>((v[2] << 4) | v[3]),
                   static_cast<uint8_t>((v[4] << 4) | v[5]), a};
            return true;
        }
        return false;
    }

    auto parse_func_args = [](std::string_view body, float vals[4], bool pct[4], int& count) -> bool {
        count = 0;
        size_t i = 0, n = body.size();
        while (i < n && count < 4) {
            while (i < n && (is_ascii_space(body[i]) || body[i] == ',' || body[i] == '/')) ++i;
            if (i >= n) break;
            size_t start = i;
            while (i < n && !is_ascii_space(body[i]) && body[i] != ',' && body[i] != '/') ++i;
            std::string_view tok = body.substr(start, i - start);
            bool is_pct = false;
            if (!tok.empty() && tok.back() == '%') {
                is_pct = true;
                tok.remove_suffix(1);
            } else if (tok.size() >= 3 && ascii_ieq(tok.substr(tok.size() - 3), "deg")) {
                tok.remove_suffix(3);
            }
            float v = 0.0f;
            if (!parse_float(tok, v)) return false;
            vals[count] = v;
            pct[count] = is_pct;
            ++count;
        }
        return count >= 3;
    };

    if ((ascii_istarts_with(s, "rgb(") || ascii_istarts_with(s, "rgba(")) && s.back() == ')') {
        size_t open = s.find('(');
        float v[4]{};
        bool p[4]{};
        int cnt = 0;
        if (!parse_func_args(s.substr(open + 1, s.size() - open - 2), v, p, cnt)) return false;
        auto chan = [](float val, bool is_p) { return clamp_u8(is_p ? val * 2.55f : val); };
        float alpha = (cnt >= 4) ? (p[3] ? v[3] * 0.01f : v[3]) : 1.0f;
        out = {chan(v[0], p[0]), chan(v[1], p[1]), chan(v[2], p[2]),
               clamp_u8(std::clamp(alpha, 0.0f, 1.0f) * 255.0f)};
        return true;
    }

    if ((ascii_istarts_with(s, "hsl(") || ascii_istarts_with(s, "hsla(")) && s.back() == ')') {
        size_t open = s.find('(');
        float v[4]{};
        bool p[4]{};
        int cnt = 0;
        if (!parse_func_args(s.substr(open + 1, s.size() - open - 2), v, p, cnt)) return false;
        float alpha = (cnt >= 4) ? (p[3] ? v[3] * 0.01f : v[3]) : 1.0f;
        out = hsl_to_rgba(v[0], v[1] * 0.01f, v[2] * 0.01f, alpha);
        return true;
    }

    struct NamedColor { const char* name; uint8_t r, g, b, a; };
    static constexpr NamedColor kNamed[] = {
        {"transparent", 0, 0, 0, 0},
        {"black", 0, 0, 0, 255},
        {"white", 255, 255, 255, 255},
        {"red", 255, 0, 0, 255},
        {"green", 0, 128, 0, 255},
        {"blue", 0, 0, 255, 255},
        {"yellow", 255, 255, 0, 255},
        {"cyan", 0, 255, 255, 255},
        {"aqua", 0, 255, 255, 255},
        {"magenta", 255, 0, 255, 255},
        {"fuchsia", 255, 0, 255, 255},
        {"gray", 128, 128, 128, 255},
        {"grey", 128, 128, 128, 255},
        {"silver", 192, 192, 192, 255},
        {"maroon", 128, 0, 0, 255},
        {"olive", 128, 128, 0, 255},
        {"lime", 0, 255, 0, 255},
        {"teal", 0, 128, 128, 255},
        {"navy", 0, 0, 128, 255},
        {"purple", 128, 0, 128, 255},
        {"orange", 255, 165, 0, 255},
        {"orangered", 255, 69, 0, 255},
        {"coral", 255, 127, 80, 255},
        {"tomato", 255, 99, 71, 255},
        {"gold", 255, 215, 0, 255},
        {"pink", 255, 192, 203, 255},
        {"hotpink", 255, 105, 180, 255},
        {"crimson", 220, 20, 60, 255},
        {"indigo", 75, 0, 130, 255},
        {"violet", 238, 130, 238, 255},
        {"rebeccapurple", 102, 51, 153, 255},
        {"brown", 165, 42, 42, 255},
        {"chocolate", 210, 105, 30, 255},
        {"tan", 210, 180, 140, 255},
        {"beige", 245, 245, 220, 255},
        {"ivory", 255, 255, 240, 255},
        {"linen", 250, 240, 230, 255},
        {"snow", 255, 250, 250, 255},
        {"whitesmoke", 245, 245, 245, 255},
        {"gainsboro", 220, 220, 220, 255},
        {"lightgray", 211, 211, 211, 255},
        {"lightgrey", 211, 211, 211, 255},
        {"darkgray", 169, 169, 169, 255},
        {"darkgrey", 169, 169, 169, 255},
        {"dimgray", 105, 105, 105, 255},
        {"dimgrey", 105, 105, 105, 255},
        {"slategray", 112, 128, 144, 255},
        {"darkslategray", 47, 79, 79, 255},
        {"lightslategray", 119, 136, 153, 255},
        {"steelblue", 70, 130, 180, 255},
        {"royalblue", 65, 105, 225, 255},
        {"dodgerblue", 30, 144, 255, 255},
        {"deepskyblue", 0, 191, 255, 255},
        {"skyblue", 135, 206, 235, 255},
        {"lightblue", 173, 216, 230, 255},
        {"midnightblue", 25, 25, 112, 255},
        {"darkblue", 0, 0, 139, 255},
        {"cornflowerblue", 100, 149, 237, 255},
        {"cadetblue", 95, 158, 160, 255},
        {"turquoise", 64, 224, 208, 255},
        {"aquamarine", 127, 255, 212, 255},
        {"seagreen", 46, 139, 87, 255},
        {"mediumseagreen", 60, 179, 113, 255},
        {"forestgreen", 34, 139, 34, 255},
        {"darkgreen", 0, 100, 0, 255},
        {"lightgreen", 144, 238, 144, 255},
        {"palegreen", 152, 251, 152, 255},
        {"springgreen", 0, 255, 127, 255},
        {"yellowgreen", 154, 205, 50, 255},
        {"khaki", 240, 230, 140, 255},
        {"wheat", 245, 222, 179, 255},
        {"salmon", 250, 128, 114, 255},
        {"darkred", 139, 0, 0, 255},
        {"firebrick", 178, 34, 34, 255},
        {"indianred", 205, 92, 92, 255},
        {"lavender", 230, 230, 250, 255},
        {"plum", 221, 160, 221, 255},
        {"orchid", 218, 112, 214, 255},
        {"slateblue", 106, 90, 205, 255},
        {"aliceblue", 240, 248, 255, 255},
        {"ghostwhite", 248, 248, 255, 255},
        {"mintcream", 245, 255, 250, 255},
        {"azure", 240, 255, 255, 255},
    };
    for (const auto& c : kNamed) {
        if (ascii_ieq(s, c.name)) {
            out = {c.r, c.g, c.b, c.a};
            return true;
        }
    }
    return false;
}

} // namespace brwsr
