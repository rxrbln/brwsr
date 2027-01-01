// Colors: eight bits for each part, and the syntax of CSS Color 4 and 5
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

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

namespace color_detail {

// Color spaces of CSS Color 4; gradients and color-mix() are interpolated in them
enum class Space : uint8_t { Srgb, SrgbLinear, Oklab, Oklch, Lab, Lch, Hsl, Hwb, DisplayP3, A98Rgb, ProphotoRgb, Rec2020, XyzD50, XyzD65 };
enum class HueMethod : uint8_t { Shorter, Longer, Increasing, Decreasing };

const char* space_name(Space space);
bool parse_space(std::string_view s, Space& out);
bool parse_hue_method(std::string_view s, HueMethod& out);

// `w1` parts of one color and `w2` of the other, 1 together, premultiplied by their alpha
Color mix_colors(Space space, HueMethod method, Color c1, Color c2, float w1, float w2);

} // namespace color_detail

// Which colors light-dark() and the names of the system mean, as long as one of these is in place
class DarkScheme {
public:
    explicit DarkScheme(bool dark);
    ~DarkScheme();
    DarkScheme(const DarkScheme&) = delete;
    DarkScheme& operator=(const DarkScheme&) = delete;
private:
    bool _outer;
};
Color canvas_color(bool dark);

// False for what is no color, `currentColor` included
bool parse_css_color(std::string_view text, Color& out);
bool parse_css_color_with_current(std::string_view text, Color current_color, Color& out);

} // namespace brwsr
