// Colors: eight bits for each part, and the syntax of CSS Color 4 and 5
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <string_view>
#include <utility>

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

// A color with the numbers of its space: RGB from 0 to 1, angles in degrees, the others as they are written
struct Tone {
    Space space = Space::Srgb;
    std::array<double, 3> v{};
    double alpha = 1.0;
    uint8_t none = 0;    // a bit for each part that is missing, the fourth for alpha
    bool legacy = false; // rgb(), hsl(), hwb() and names, which have eight bits for each part
    bool operator==(const Tone&) const = default;
};

} // namespace color_detail

// A computed color: what is drawn, and the numbers of those that are no legacy colors (CSS Color 4, 15)
class CssColor : public Color {
public:
    constexpr CssColor() = default;
    constexpr CssColor(const Color& c) : Color(c) {}
    explicit CssColor(const color_detail::Tone& t);
    CssColor(const CssColor& o) : Color(o), _exact(o._exact) { if (_exact) _exact->users.fetch_add(1, std::memory_order_relaxed); }
    CssColor(CssColor&& o) noexcept : Color(o), _exact(std::exchange(o._exact, nullptr)) {}
    CssColor& operator=(CssColor o) noexcept {
        static_cast<Color&>(*this) = o;
        std::swap(_exact, o._exact);
        return *this;
    }
    ~CssColor() { if (_exact && _exact->users.fetch_sub(1, std::memory_order_acq_rel) == 1) delete _exact; }

    const color_detail::Tone* exact() const { return _exact ? &_exact->tone : nullptr; }
    color_detail::Tone tone() const;
    bool operator==(const Color& o) const { return Color::operator==(o); }
    bool operator==(const CssColor& o) const {
        return Color::operator==(o) && (_exact == o._exact || (_exact && o._exact && _exact->tone == o._exact->tone));
    }

private:
    struct Shared {
        color_detail::Tone tone;
        std::atomic<uint32_t> users{1};
    };
    Shared* _exact = nullptr;
};

namespace color_detail {

// `w1` parts of one color and `w2` of the other, 1 together, premultiplied by their alpha
Color mix_colors(Space space, HueMethod method, const CssColor& c1, const CssColor& c2, float w1, float w2);

} // namespace color_detail

// A step between two colors, in Oklab if one of them is no legacy color (CSS Color 4, 12.1), and their sum
CssColor mix_css_colors(const CssColor& a, const CssColor& b, float t);
CssColor add_css_colors(const CssColor& a, const CssColor& b);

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
bool parse_css_color(std::string_view text, CssColor& out);
bool parse_css_color_with_current(std::string_view text, const CssColor& current_color, Color& out);
bool parse_css_color_with_current(std::string_view text, const CssColor& current_color, CssColor& out);

} // namespace brwsr
