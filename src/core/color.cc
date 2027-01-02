// The syntax of colors (CSS Color 4 and 5) and the conversion between color spaces
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "core/color.h"

#include "core/css_math.h"
#include "core/str.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>
#include <vector>

namespace brwsr {
namespace color_detail {
namespace {

constexpr double kDegree = 3.14159265358979323846 / 180.0;
using Triple = std::array<double, 3>;

struct Matrix {
    double m[9];

    constexpr Triple operator*(const Triple& t) const {
        return {m[0] * t[0] + m[1] * t[1] + m[2] * t[2], m[3] * t[0] + m[4] * t[1] + m[5] * t[2], m[6] * t[0] + m[7] * t[1] + m[8] * t[2]};
    }
    constexpr Matrix operator*(const Matrix& o) const {
        Matrix r{};
        for (int y = 0; y < 3; ++y)
            for (int x = 0; x < 3; ++x) r.m[y * 3 + x] = m[y * 3] * o.m[x] + m[y * 3 + 1] * o.m[3 + x] + m[y * 3 + 2] * o.m[6 + x];
        return r;
    }
    constexpr Matrix inverse() const {
        const double a = m[4] * m[8] - m[5] * m[7], b = m[5] * m[6] - m[3] * m[8], c = m[3] * m[7] - m[4] * m[6];
        const double d = 1.0 / (m[0] * a + m[1] * b + m[2] * c);
        return {{a * d, (m[2] * m[7] - m[1] * m[8]) * d, (m[1] * m[5] - m[2] * m[4]) * d, b * d, (m[0] * m[8] - m[2] * m[6]) * d,
                 (m[2] * m[3] - m[0] * m[5]) * d, c * d, (m[1] * m[6] - m[0] * m[7]) * d, (m[0] * m[4] - m[1] * m[3]) * d}};
    }
};

// Linear RGB to XYZ, of the white point of the space (CSS Color 4, 18)
constexpr Matrix kSrgb{{506752.0 / 1228815, 87881.0 / 245763, 12673.0 / 70218, 87098.0 / 409605, 175762.0 / 245763, 12673.0 / 175545,
                        7918.0 / 409605, 87881.0 / 737289, 1001167.0 / 1053270}};
constexpr Matrix kDisplayP3{{608311.0 / 1250200, 189793.0 / 714400, 198249.0 / 1000160, 35783.0 / 156275, 247089.0 / 357200, 198249.0 / 2500400,
                             0.0, 32229.0 / 714400, 5220557.0 / 5000800}};
constexpr Matrix kA98{{573536.0 / 994567, 263643.0 / 1420810, 187206.0 / 994567, 591459.0 / 1989134, 6239551.0 / 9945670, 374412.0 / 4972835,
                       53769.0 / 1989134, 351524.0 / 4972835, 4929758.0 / 4972835}};
constexpr Matrix kRec2020{{63426534.0 / 99577255, 20160776.0 / 139408157, 47086771.0 / 278816314, 26158966.0 / 99577255, 472592308.0 / 697040785,
                           8267143.0 / 139408157, 0.0, 19567812.0 / 697040785, 295819943.0 / 278816314}};
constexpr Matrix kProphotoD50{{0.7977666449006423, 0.13518129740053308, 0.0313477341283922, 0.2880748288194013, 0.711835234241873, 0.00008993693872564,
                               0.0, 0.0, 0.8251046025104602}};
constexpr Matrix kD65ToD50{{1.0479297925449969, 0.022946870601609652, -0.05019226628920524, 0.02962780877005599, 0.9904344267538799,
                            -0.017073799063418826, -0.009243040646204504, 0.015055191490298152, 0.7518742814281371}};
constexpr Matrix kSame{{1, 0, 0, 0, 1, 0, 0, 0, 1}};
constexpr Triple kWhiteD50{0.3457 / 0.3585, 1.0, (1.0 - 0.3457 - 0.3585) / 0.3585};
constexpr Matrix kOklabLms{{0.4122214708, 0.5363325363, 0.0514459929, 0.2119034982, 0.6806995451, 0.1073969566, 0.0883024619, 0.2817188376, 0.6299787005}};
constexpr Matrix kLmsOklab{{0.2104542553, 0.7936177850, -0.0040720468, 1.9779984951, -2.4285922050, 0.4505937099, 0.0259040371, 0.7827717662, -0.8086757660}};

// From the linear numbers of a space to linear sRGB, where all ways meet
struct Way { Matrix there, back; };
constexpr Way way_by_xyz(const Matrix& xyz) { return {kSrgb.inverse() * xyz, xyz.inverse() * kSrgb}; }

const Way& way(Space space) {
    static constexpr Way kP3 = way_by_xyz(kDisplayP3), kAdobe = way_by_xyz(kA98), kWide = way_by_xyz(kRec2020), kD65 = way_by_xyz(kSame),
                         kD50 = way_by_xyz(kD65ToD50.inverse()), kProphoto = way_by_xyz(kD65ToD50.inverse() * kProphotoD50),
                         kNone{kSame, kSame};
    switch (space) {
    case Space::DisplayP3: return kP3;
    case Space::A98Rgb: return kAdobe;
    case Space::ProphotoRgb: return kProphoto;
    case Space::Rec2020: return kWide;
    case Space::Lab:
    case Space::XyzD50: return kD50;
    case Space::XyzD65: return kD65;
    default: return kNone;
    }
}

double cube_root(double x) { return std::copysign(std::pow(std::fabs(x), 1.0 / 3.0), x); }

// The curves of the RGB spaces, the same for negative numbers
double to_linear(Space space, double c) {
    const double a = std::fabs(c);
    double v = a;
    switch (space) {
    case Space::Srgb:
    case Space::DisplayP3: v = a <= 0.04045 ? a / 12.92 : std::pow((a + 0.055) / 1.055, 2.4); break;
    case Space::A98Rgb: v = std::pow(a, 563.0 / 256.0); break;
    case Space::ProphotoRgb: v = a <= 16.0 / 512.0 ? a / 16.0 : std::pow(a, 1.8); break;
    case Space::Rec2020: v = a < 0.018053968510807 * 4.5 ? a / 4.5 : std::pow((a + 0.09929682680944) / 1.09929682680944, 1.0 / 0.45); break;
    default: break;
    }
    return std::copysign(v, c);
}

double from_linear(Space space, double c) {
    const double a = std::fabs(c);
    double v = a;
    switch (space) {
    case Space::Srgb:
    case Space::DisplayP3: v = a <= 0.0031308 ? 12.92 * a : 1.055 * std::pow(a, 1.0 / 2.4) - 0.055; break;
    case Space::A98Rgb: v = std::pow(a, 256.0 / 563.0); break;
    case Space::ProphotoRgb: v = a < 1.0 / 512.0 ? 16.0 * a : std::pow(a, 1.0 / 1.8); break;
    case Space::Rec2020: v = a < 0.018053968510807 ? 4.5 * a : 1.09929682680944 * std::pow(a, 0.45) - 0.09929682680944; break;
    default: break;
    }
    return std::copysign(v, c);
}

constexpr double kLabLimit = 216.0 / 24389.0, kLabSlope = 24389.0 / 27.0;

Triple srgb_linear(Space space, Triple v) {
    if (space == Space::Oklab) {
        static constexpr Matrix kLms = kLmsOklab.inverse(), kRgb = kOklabLms.inverse();
        v = kLms * v;
        for (double& x : v) x = x * x * x;
        return kRgb * v;
    }
    if (space == Space::Lab) {
        const double y = (v[0] + 16.0) / 116.0;
        const Triple f{y + v[1] / 500.0, y, y - v[2] / 200.0};
        for (int i = 0; i < 3; ++i) v[i] = kWhiteD50[i] * (f[i] * f[i] * f[i] > kLabLimit ? f[i] * f[i] * f[i] : (116.0 * f[i] - 16.0) / kLabSlope);
    } else {
        for (double& x : v) x = to_linear(space, x);
    }
    return way(space).there * v;
}

Triple from_srgb_linear(Space space, Triple v) {
    if (space == Space::Oklab) {
        v = kOklabLms * v;
        for (double& x : v) x = cube_root(x);
        return kLmsOklab * v;
    }
    v = way(space).back * v;
    if (space == Space::Lab) {
        for (int i = 0; i < 3; ++i) {
            v[i] /= kWhiteD50[i];
            v[i] = v[i] > kLabLimit ? cube_root(v[i]) : (kLabSlope * v[i] + 16.0) / 116.0;
        }
        return {116.0 * v[1] - 16.0, 500.0 * (v[0] - v[1]), 200.0 * (v[1] - v[2])};
    }
    for (double& x : v) x = from_linear(space, x);
    return v;
}

Triple hsl_to_srgb(double h, double s, double l) {
    h = std::fmod(h, 360.0);
    if (h < 0.0) h += 360.0;
    Triple out;
    const double a = s * std::min(l, 1.0 - l);
    for (int i = 0; i < 3; ++i) {
        const double k = std::fmod((i == 0 ? 0.0 : i == 1 ? 8.0 : 4.0) + h / 30.0, 12.0);
        out[i] = l - a * std::clamp(std::min(k - 3.0, 9.0 - k), -1.0, 1.0);
    }
    return out;
}

// The space that a polar one is a view of
constexpr Space plain_space(Space s) {
    return s == Space::Hsl || s == Space::Hwb ? Space::Srgb : s == Space::Lch ? Space::Lab : s == Space::Oklch ? Space::Oklab : s;
}

constexpr int hue_index(Space s) {
    return s == Space::Hsl || s == Space::Hwb ? 0 : s == Space::Lch || s == Space::Oklch ? 2 : -1;
}

Triple to_plain(Space space, const Triple& v) {
    switch (space) {
    case Space::Hsl: return hsl_to_srgb(v[0], v[1] * 0.01, v[2] * 0.01);
    case Space::Hwb: {
        const double w = v[1] * 0.01, b = v[2] * 0.01;
        if (w + b >= 1.0) return {w / (w + b), w / (w + b), w / (w + b)};
        Triple c = hsl_to_srgb(v[0], 1.0, 0.5);
        for (double& x : c) x = x * (1.0 - w - b) + w;
        return c;
    }
    case Space::Lch:
    case Space::Oklch: return {v[0], v[1] * std::cos(v[2] * kDegree), v[1] * std::sin(v[2] * kDegree)};
    default: return v;
    }
}

Triple from_plain(Space space, const Triple& v) {
    if (plain_space(space) == space) return v;
    if (hue_index(space) == 2) {
        const double h = std::atan2(v[2], v[1]) / kDegree;
        return {v[0], std::hypot(v[1], v[2]), h < 0.0 ? h + 360.0 : h};
    }
    const double most = std::max({v[0], v[1], v[2]}), least = std::min({v[0], v[1], v[2]}), d = most - least, l = (most + least) * 0.5;
    double h = 0.0;
    if (d > 1e-9) h = most == v[0] ? std::fmod((v[1] - v[2]) / d, 6.0) : most == v[1] ? (v[2] - v[0]) / d + 2.0 : (v[0] - v[1]) / d + 4.0;
    h *= 60.0;
    if (space == Space::Hwb) return {h < 0.0 ? h + 360.0 : h, least * 100.0, (1.0 - most) * 100.0};
    double s = d > 1e-9 && l != 0.0 && l != 1.0 ? (most - l) / std::min(l, 1.0 - l) : 0.0;
    if (s < 0.0) { s = -s; h += 180.0; } // outside of sRGB
    return {h < 0.0 ? h + 360.0 : h >= 360.0 ? h - 360.0 : h, s * 100.0, l * 100.0};
}

// What the parts of a space are, for those that stay missing in another one (CSS Color 4, 12.2)
constexpr const char* part_kinds(Space s) {
    switch (s) {
    case Space::Lab:
    case Space::Oklab: return "Lab";
    case Space::Lch:
    case Space::Oklch: return "LCH";
    case Space::Hsl: return "HCL";
    case Space::Hwb: return "H--";
    default: return "RGB";
    }
}

Tone convert(const Tone& t, Space to) {
    if (t.space == to) return t;
    Tone out{to, to_plain(t.space, t.v), t.alpha, static_cast<uint8_t>(t.none & 8u)};
    const Space from = plain_space(t.space), target = plain_space(to);
    if (from != target) out.v = from_srgb_linear(target, srgb_linear(from, out.v));
    out.v = from_plain(to, out.v);
    for (int i = 0; i < 3; ++i)
        for (int k = 0; (t.none & (1u << i)) && k < 3; ++k)
            if (part_kinds(t.space)[i] == part_kinds(to)[k] && part_kinds(to)[k] != '-') out.none |= static_cast<uint8_t>(1u << k);
    return out;
}

uint8_t byte(double v) { return v > 0.0 ? static_cast<uint8_t>(std::min(v, 1.0) * 255.0 + 0.5) : 0; }

Color to_color(const Tone& t) {
    const Triple v = convert(t, Space::Srgb).v;
    return {byte(v[0]), byte(v[1]), byte(v[2]), byte(t.alpha)};
}

Tone to_tone(Color c) { return {Space::Srgb, {c.r / 255.0, c.g / 255.0, c.b / 255.0}, c.a / 255.0, 0, true}; }

// From 0 to 360 degrees
double turn(double h) {
    h = std::fmod(h, 360.0);
    return h < 0.0 ? h + 360.0 : h;
}

double mix_hues(double h1, double h2, double w1, double w2, HueMethod method) {
    h1 = turn(h1);
    h2 = turn(h2);
    const double d = h2 - h1;
    switch (method) {
    case HueMethod::Shorter: (d > 180.0 ? h1 : h2) += std::fabs(d) > 180.0 ? 360.0 : 0.0; break;
    case HueMethod::Longer: (d > 0.0 ? h1 : h2) += std::fabs(d) < 180.0 ? 360.0 : 0.0; break;
    case HueMethod::Increasing: if (d < 0.0) h2 += 360.0; break;
    case HueMethod::Decreasing: if (d > 0.0) h1 += 360.0; break;
    }
    return turn(w1 * h1 + w2 * h2);
}

Tone mix(Space space, HueMethod method, const Tone& c1, const Tone& c2, double w1, double w2) {
    Tone p = convert(c1, space), q = convert(c2, space);
    const int hue = hue_index(space);
    // Gray has no angle of its own
    for (Tone* t : {&p, &q}) {
        if (hue < 0) break;
        if (t->none & (space == Space::Hwb ? 6u : 2u)) continue;
        const double strength = space == Space::Hwb ? 100.0 - t->v[1] - t->v[2] : t->v[1];
        if (strength < (space == Space::Oklch ? 1e-4 : space == Space::Lch ? 1.5e-2 : 1e-3)) t->none |= static_cast<uint8_t>(1u << hue);
    }
    for (int i = 0; i < 3; ++i) {
        const unsigned bit = 1u << i;
        if ((p.none & bit) && !(q.none & bit)) p.v[i] = q.v[i];
        if ((q.none & bit) && !(p.none & bit)) q.v[i] = p.v[i];
    }
    if ((p.none & 8u) && !(q.none & 8u)) p.alpha = q.alpha;
    if ((q.none & 8u) && !(p.none & 8u)) q.alpha = p.alpha;
    Tone out{space, {}, w1 * p.alpha + w2 * q.alpha, static_cast<uint8_t>(p.none & q.none)};
    for (int i = 0; i < 3; ++i)
        out.v[i] = i == hue ? mix_hues(p.v[i], q.v[i], w1, w2, method)
                 : out.alpha <= 1e-6 ? w1 * p.v[i] + w2 * q.v[i] : (w1 * p.v[i] * p.alpha + w2 * q.v[i] * q.alpha) / out.alpha;
    return out;
}

// The parts of a function between separators that are not inside of brackets; a space separates at any white space
std::vector<std::string_view> split_args(std::string_view s, char sep) {
    std::vector<std::string_view> out;
    int depth = 0;
    size_t start = 0;
    for (size_t i = 0; i <= s.size(); ++i) {
        if (i < s.size() && s[i] == '(') ++depth;
        else if (i < s.size() && s[i] == ')') --depth;
        if (i < s.size() && (depth > 0 || !(sep == ' ' ? is_ascii_space(s[i]) : s[i] == sep))) continue;
        const std::string_view part = trim_view(s.substr(start, i - start));
        if (sep != ' ' || !part.empty()) out.push_back(part);
        start = i + 1;
    }
    return out;
}

// How the numbers of a function are written
struct Form {
    const char* name;
    Space space;
    const char* keys[3];
    double percent[3]; // 100%
    double number;     // 1
    bool legacy;       // also with commas; the result is rounded to bytes unless a part is missing
};
constexpr Form kForms[] = {
    {"rgb", Space::Srgb, {"r", "g", "b"}, {1, 1, 1}, 1.0 / 255.0, true},   {"rgba", Space::Srgb, {"r", "g", "b"}, {1, 1, 1}, 1.0 / 255.0, true},
    {"hsl", Space::Hsl, {"h", "s", "l"}, {0, 100, 100}, 1, true},          {"hsla", Space::Hsl, {"h", "s", "l"}, {0, 100, 100}, 1, true},
    {"hwb", Space::Hwb, {"h", "w", "b"}, {0, 100, 100}, 1, true},          {"lab", Space::Lab, {"l", "a", "b"}, {100, 125, 125}, 1, false},
    {"lch", Space::Lch, {"l", "c", "h"}, {100, 150, 0}, 1, false},         {"oklab", Space::Oklab, {"l", "a", "b"}, {1, 0.4, 0.4}, 1, false},
    {"oklch", Space::Oklch, {"l", "c", "h"}, {1, 0.4, 0}, 1, false}};
constexpr Form kRgbForm{"color", Space::Srgb, {"r", "g", "b"}, {1, 1, 1}, 1, false}, kXyzForm{"color", Space::XyzD65, {"x", "y", "z"}, {1, 1, 1}, 1, false};

#ifndef BRWSR_KRNL
thread_local bool g_dark = false;
#else
bool g_dark = false;
#endif

class Parser {
public:
    explicit Parser(const CssColor* current) : _current(current) {}

    bool color(std::string_view text, Tone& out) {
        const std::string_view s = trim_view(text);
        if (s.empty() || _depth > 8) return false;
        if (s[0] == '#') return hex(s.substr(1), out);
        if (s.back() != ')') {
            if (_current && ascii_ieq(s, "currentcolor")) { out = _current->tone(); return true; }
            return named(s, out);
        }
        const size_t open = s.find('(');
        if (open == std::string_view::npos) return false;
        int depth = 0;
        for (size_t i = open; i < s.size(); ++i) {
            depth += s[i] == '(' ? 1 : s[i] == ')' ? -1 : 0;
            if (depth == 0 && i + 1 < s.size()) return false;
        }
        if (depth != 0) return false;
        ++_depth;
        const bool ok = function(s.substr(0, open), trim_view(s.substr(open + 1, s.size() - open - 2)), out);
        --_depth;
        return ok;
    }

private:
    static bool hex(std::string_view h, Tone& out) {
        const bool twice = h.size() == 3 || h.size() == 4;
        if (!twice && h.size() != 6 && h.size() != 8) return false;
        int v[4] = {0, 0, 0, 255};
        const size_t step = twice ? 1 : 2;
        for (size_t i = 0; i < h.size(); i += step) {
            const int a = hex_val(h[i]), b = hex_val(h[i + step - 1]);
            if (a < 0 || b < 0) return false;
            v[i / step] = a * 16 + b;
        }
        out = to_tone(Color::rgba(static_cast<uint8_t>(v[0]), static_cast<uint8_t>(v[1]), static_cast<uint8_t>(v[2]), static_cast<uint8_t>(v[3])));
        return true;
    }

    static bool named(std::string_view s, Tone& out) {
        struct Named { std::string_view name; Color color; };
        // Sorted. System colors are those of the light scheme, the dark ones are below
        static constexpr Named kNamed[] = {
    {"-webkit-activelink", {255, 0, 0, 255}}, {"-webkit-link", {0, 0, 238, 255}}, {"activeborder", {0, 0, 0, 255}}, {"activecaption", {0, 0, 0, 255}},
    {"activetext", {255, 0, 0, 255}}, {"aliceblue", {240, 248, 255, 255}}, {"antiquewhite", {250, 235, 215, 255}},
    {"appworkspace", {255, 255, 255, 255}}, {"aqua", {0, 255, 255, 255}}, {"aquamarine", {127, 255, 212, 255}}, {"azure", {240, 255, 255, 255}},
    {"background", {255, 255, 255, 255}}, {"beige", {245, 245, 220, 255}}, {"bisque", {255, 228, 196, 255}}, {"black", {0, 0, 0, 255}},
    {"blanchedalmond", {255, 235, 205, 255}}, {"blue", {0, 0, 255, 255}}, {"blueviolet", {138, 43, 226, 255}}, {"brown", {165, 42, 42, 255}},
    {"burlywood", {222, 184, 135, 255}}, {"buttonborder", {0, 0, 0, 255}}, {"buttonface", {239, 239, 239, 255}},
    {"buttonhighlight", {239, 239, 239, 255}}, {"buttonshadow", {239, 239, 239, 255}}, {"buttontext", {0, 0, 0, 255}},
    {"cadetblue", {95, 158, 160, 255}}, {"canvas", {255, 255, 255, 255}}, {"canvastext", {0, 0, 0, 255}}, {"captiontext", {0, 0, 0, 255}},
    {"chartreuse", {127, 255, 0, 255}}, {"chocolate", {210, 105, 30, 255}}, {"coral", {255, 127, 80, 255}}, {"cornflowerblue", {100, 149, 237, 255}},
    {"cornsilk", {255, 248, 220, 255}}, {"crimson", {220, 20, 60, 255}}, {"cyan", {0, 255, 255, 255}}, {"darkblue", {0, 0, 139, 255}},
    {"darkcyan", {0, 139, 139, 255}}, {"darkgoldenrod", {184, 134, 11, 255}}, {"darkgray", {169, 169, 169, 255}}, {"darkgreen", {0, 100, 0, 255}},
    {"darkgrey", {169, 169, 169, 255}}, {"darkkhaki", {189, 183, 107, 255}}, {"darkmagenta", {139, 0, 139, 255}},
    {"darkolivegreen", {85, 107, 47, 255}}, {"darkorange", {255, 140, 0, 255}}, {"darkorchid", {153, 50, 204, 255}}, {"darkred", {139, 0, 0, 255}},
    {"darksalmon", {233, 150, 122, 255}}, {"darkseagreen", {143, 188, 143, 255}}, {"darkslateblue", {72, 61, 139, 255}},
    {"darkslategray", {47, 79, 79, 255}}, {"darkslategrey", {47, 79, 79, 255}}, {"darkturquoise", {0, 206, 209, 255}},
    {"darkviolet", {148, 0, 211, 255}}, {"deeppink", {255, 20, 147, 255}}, {"deepskyblue", {0, 191, 255, 255}}, {"dimgray", {105, 105, 105, 255}},
    {"dimgrey", {105, 105, 105, 255}}, {"dodgerblue", {30, 144, 255, 255}}, {"field", {255, 255, 255, 255}}, {"fieldtext", {0, 0, 0, 255}},
    {"firebrick", {178, 34, 34, 255}}, {"floralwhite", {255, 250, 240, 255}}, {"forestgreen", {34, 139, 34, 255}}, {"fuchsia", {255, 0, 255, 255}},
    {"gainsboro", {220, 220, 220, 255}}, {"ghostwhite", {248, 248, 255, 255}}, {"gold", {255, 215, 0, 255}}, {"goldenrod", {218, 165, 32, 255}},
    {"gray", {128, 128, 128, 255}}, {"graytext", {128, 128, 128, 255}}, {"green", {0, 128, 0, 255}}, {"greenyellow", {173, 255, 47, 255}},
    {"grey", {128, 128, 128, 255}}, {"highlight", {0, 65, 198, 204}}, {"highlighttext", {255, 255, 255, 255}}, {"honeydew", {240, 255, 240, 255}},
    {"hotpink", {255, 105, 180, 255}}, {"inactiveborder", {0, 0, 0, 255}}, {"inactivecaption", {255, 255, 255, 255}},
    {"inactivecaptiontext", {128, 128, 128, 255}}, {"indianred", {205, 92, 92, 255}}, {"indigo", {75, 0, 130, 255}},
    {"infobackground", {255, 255, 255, 255}}, {"infotext", {0, 0, 0, 255}}, {"ivory", {255, 255, 240, 255}}, {"khaki", {240, 230, 140, 255}},
    {"lavender", {230, 230, 250, 255}}, {"lavenderblush", {255, 240, 245, 255}}, {"lawngreen", {124, 252, 0, 255}},
    {"lemonchiffon", {255, 250, 205, 255}}, {"lightblue", {173, 216, 230, 255}}, {"lightcoral", {240, 128, 128, 255}},
    {"lightcyan", {224, 255, 255, 255}}, {"lightgoldenrodyellow", {250, 250, 210, 255}}, {"lightgray", {211, 211, 211, 255}},
    {"lightgreen", {144, 238, 144, 255}}, {"lightgrey", {211, 211, 211, 255}}, {"lightpink", {255, 182, 193, 255}},
    {"lightsalmon", {255, 160, 122, 255}}, {"lightseagreen", {32, 178, 170, 255}}, {"lightskyblue", {135, 206, 250, 255}},
    {"lightslategray", {119, 136, 153, 255}}, {"lightslategrey", {119, 136, 153, 255}}, {"lightsteelblue", {176, 196, 222, 255}},
    {"lightyellow", {255, 255, 224, 255}}, {"lime", {0, 255, 0, 255}}, {"limegreen", {50, 205, 50, 255}}, {"linen", {250, 240, 230, 255}},
    {"linktext", {0, 0, 238, 255}}, {"magenta", {255, 0, 255, 255}}, {"mark", {255, 255, 0, 255}}, {"marktext", {0, 0, 0, 255}},
    {"maroon", {128, 0, 0, 255}}, {"mediumaquamarine", {102, 205, 170, 255}}, {"mediumblue", {0, 0, 205, 255}}, {"mediumorchid", {186, 85, 211, 255}},
    {"mediumpurple", {147, 112, 219, 255}}, {"mediumseagreen", {60, 179, 113, 255}}, {"mediumslateblue", {123, 104, 238, 255}},
    {"mediumspringgreen", {0, 250, 154, 255}}, {"mediumturquoise", {72, 209, 204, 255}}, {"mediumvioletred", {199, 21, 133, 255}},
    {"menu", {255, 255, 255, 255}}, {"menutext", {0, 0, 0, 255}}, {"midnightblue", {25, 25, 112, 255}}, {"mintcream", {245, 255, 250, 255}},
    {"mistyrose", {255, 228, 225, 255}}, {"moccasin", {255, 228, 181, 255}}, {"navajowhite", {255, 222, 173, 255}}, {"navy", {0, 0, 128, 255}},
    {"oldlace", {253, 245, 230, 255}}, {"olive", {128, 128, 0, 255}}, {"olivedrab", {107, 142, 35, 255}}, {"orange", {255, 165, 0, 255}},
    {"orangered", {255, 69, 0, 255}}, {"orchid", {218, 112, 214, 255}}, {"palegoldenrod", {238, 232, 170, 255}}, {"palegreen", {152, 251, 152, 255}},
    {"paleturquoise", {175, 238, 238, 255}}, {"palevioletred", {219, 112, 147, 255}}, {"papayawhip", {255, 239, 213, 255}},
    {"peachpuff", {255, 218, 185, 255}}, {"peru", {205, 133, 63, 255}}, {"pink", {255, 192, 203, 255}}, {"plum", {221, 160, 221, 255}},
    {"powderblue", {176, 224, 230, 255}}, {"purple", {128, 0, 128, 255}}, {"rebeccapurple", {102, 51, 153, 255}}, {"red", {255, 0, 0, 255}},
    {"rosybrown", {188, 143, 143, 255}}, {"royalblue", {65, 105, 225, 255}}, {"saddlebrown", {139, 69, 19, 255}}, {"salmon", {250, 128, 114, 255}},
    {"sandybrown", {244, 164, 96, 255}}, {"scrollbar", {255, 255, 255, 255}}, {"seagreen", {46, 139, 87, 255}}, {"seashell", {255, 245, 238, 255}},
    {"selecteditem", {25, 103, 210, 255}}, {"selecteditemtext", {255, 255, 255, 255}}, {"sienna", {160, 82, 45, 255}},
    {"silver", {192, 192, 192, 255}}, {"skyblue", {135, 206, 235, 255}}, {"slateblue", {106, 90, 205, 255}}, {"slategray", {112, 128, 144, 255}},
    {"slategrey", {112, 128, 144, 255}}, {"snow", {255, 250, 250, 255}}, {"springgreen", {0, 255, 127, 255}}, {"steelblue", {70, 130, 180, 255}},
    {"tan", {210, 180, 140, 255}}, {"teal", {0, 128, 128, 255}}, {"thistle", {216, 191, 216, 255}}, {"threeddarkshadow", {0, 0, 0, 255}},
    {"threedface", {239, 239, 239, 255}}, {"threedhighlight", {0, 0, 0, 255}}, {"threedlightshadow", {0, 0, 0, 255}},
    {"threedshadow", {0, 0, 0, 255}}, {"tomato", {255, 99, 71, 255}}, {"transparent", {0, 0, 0, 0}}, {"turquoise", {64, 224, 208, 255}},
    {"violet", {238, 130, 238, 255}}, {"visitedtext", {85, 26, 139, 255}}, {"wheat", {245, 222, 179, 255}}, {"white", {255, 255, 255, 255}},
    {"whitesmoke", {245, 245, 245, 255}}, {"window", {255, 255, 255, 255}}, {"windowframe", {0, 0, 0, 255}}, {"windowtext", {0, 0, 0, 255}},
    {"yellow", {255, 255, 0, 255}}, {"yellowgreen", {154, 205, 50, 255}},
        };
        static constexpr Color kPaper = Color::rgb(18, 18, 18), kFace = Color::rgb(107, 107, 107), kInk = Color::white();
        static constexpr Named kDark[] = {
    {"-webkit-activelink", {255, 158, 158, 255}}, {"-webkit-link", {158, 158, 255, 255}}, {"activeborder", kInk}, {"activecaption", kInk},
    {"appworkspace", kPaper}, {"background", kPaper}, {"buttonborder", kInk}, {"buttonface", kFace}, {"buttonhighlight", kFace}, {"buttonshadow", kFace},
    {"buttontext", kInk}, {"canvas", kPaper}, {"canvastext", kInk}, {"captiontext", kInk}, {"field", {59, 59, 59, 255}}, {"fieldtext", kInk},
    {"inactiveborder", kInk}, {"inactivecaption", kPaper}, {"infobackground", kPaper}, {"infotext", kInk}, {"linktext", {158, 158, 255, 255}},
    {"menu", kPaper}, {"menutext", kInk}, {"scrollbar", kPaper}, {"selecteditem", {153, 200, 255, 255}}, {"selecteditemtext", {59, 59, 59, 255}},
    {"threeddarkshadow", kInk}, {"threedface", kFace}, {"threedhighlight", kInk}, {"threedlightshadow", kInk}, {"threedshadow", kInk},
    {"visitedtext", {208, 173, 240, 255}}, {"window", kPaper}, {"windowframe", kInk}, {"windowtext", kInk},
        };
        char low[20];
        if (s.size() > sizeof(low)) return false;
        for (size_t i = 0; i < s.size(); ++i) low[i] = ascii_lower_char(s[i]);
        const std::string_view name(low, s.size());
        const auto before = [](const Named& n, std::string_view v) { return n.name < v; };
        if (g_dark)
            if (const Named* const it = std::lower_bound(std::begin(kDark), std::end(kDark), name, before); it != std::end(kDark) && it->name == name) {
                out = to_tone(it->color);
                return true;
            }
        const Named* const it = std::lower_bound(std::begin(kNamed), std::end(kNamed), name, before);
        if (it == std::end(kNamed) || it->name != name) return false;
        out = to_tone(it->color);
        return true;
    }

    bool function(std::string_view name, std::string_view body, Tone& out) {
        for (const Form& f : kForms) if (ascii_ieq(name, f.name)) return parts(f, body, out);
        if (ascii_ieq(name, "color")) return parts(kRgbForm, body, out);
        if (ascii_ieq(name, "color-mix")) return mixture(split_args(body, ','), out);
        if (!ascii_ieq(name, "light-dark")) return false;
        const auto args = split_args(body, ',');
        Tone light, dark;
        if (args.size() != 2 || !color(args[0], light) || !color(args[1], dark)) return false;
        out = g_dark ? dark : light;
        return true;
    }

    // [from <color>]? [<space>]? three parts, and alpha
    bool parts(Form form, std::string_view body, Tone& out) {
        auto cut = [&] { // the next word
            const std::string_view w = split_args(body, ' ').front();
            body = trim_view(body.substr(w.size()));
            return w;
        };
        if (body.empty()) return false;
        Tone origin;
        const bool relative = ascii_istarts_with(body, "from") && body.size() > 4 && is_ascii_space(body[4]);
        if (relative) {
            cut();
            if (body.empty() || !color(cut(), origin) || body.empty()) return false;
        }
        const bool is_color = form.name == kRgbForm.name;
        if (is_color) {
            Space space;
            if (!parse_space(cut(), space) || hue_index(space) >= 0 || space == Space::Lab || space == Space::Oklab) return false;
            if (space == Space::XyzD50 || space == Space::XyzD65) form = kXyzForm;
            form.space = space;
        }
        const std::vector<std::string_view> comma = split_args(body, ',');
        const bool legacy = comma.size() > 1;
        std::vector<std::string_view> toks = comma;
        if (legacy) {
            if (!form.legacy || form.space == Space::Hwb || relative || toks.size() > 4) return false;
        } else {
            const std::vector<std::string_view> halves = split_args(body, '/');
            toks = split_args(halves[0], ' ');
            if (toks.size() != 3 || halves.size() > 2) return false;
            if (halves.size() == 2) toks.push_back(halves[1]);
        }
        if (toks.size() < 3) return false;

        CssKeyword keys[4];
        if (relative) {
            origin = convert(origin, form.space);
            for (int i = 0; i < 3; ++i) keys[i] = {form.keys[i], origin.none & (1u << i) ? 0.0 : origin.v[i] / form.number};
            keys[3] = {"alpha", origin.none & 8u ? 0.0 : origin.alpha};
        }
        out = {form.space, {}, relative ? origin.alpha : 1.0, 0, form.legacy && !relative};
        CssNumber::Type first = CssNumber::Type::Number;
        for (size_t i = 0; i < toks.size(); ++i) {
            if (ascii_ieq(toks[i], "none")) {
                if (legacy) return false;
                out.none |= static_cast<uint8_t>(1u << i);
                if (i == 3) out.alpha = 0.0;
                continue;
            }
            CssNumber n;
            if (!parse_css_number(toks[i], n, keys, relative ? 4 : 0) || n.type == CssNumber::Type::Time) return false;
            const bool percent = n.type == CssNumber::Type::Percent, hue = static_cast<int>(i) == hue_index(form.space);
            if (hue ? percent : n.type == CssNumber::Type::Angle) return false;
            if (i == 3) { out.alpha = std::clamp(percent ? n.value * 0.01 : n.value, 0.0, 1.0); continue; }
            // With commas all three of rgb() are of one type, and hsl() has percentages
            if (legacy && form.space == Space::Hsl && !hue && !percent) return false;
            if (legacy && form.space == Space::Srgb && i > 0 && n.type != first) return false;
            if (i == 0) first = n.type;
            out.v[i] = percent ? n.value * 0.01 * form.percent[i] : n.value * form.number;
        }
        if (!is_color && (form.space == Space::Lab || form.space == Space::Lch)) out.v[0] = std::clamp(out.v[0], 0.0, 100.0);
        if (!is_color && (form.space == Space::Oklab || form.space == Space::Oklch)) out.v[0] = std::clamp(out.v[0], 0.0, 1.0);
        if (form.space == Space::Lch || form.space == Space::Oklch) out.v[1] = std::max(out.v[1], 0.0);
        if (const int hue = hue_index(form.space); hue >= 0) out.v[hue] = turn(out.v[hue]);
        if (out.legacy) {
            if (form.space != Space::Srgb) for (int i = 1; i < 3; ++i) out.v[i] = std::max(out.v[i], 0.0);
            if (form.space == Space::Hsl) for (int i = 1; i < 3; ++i) out.v[i] = std::min(out.v[i], 100.0);
            if (!out.none) out = to_tone(to_color(out));
            else if (form.space == Space::Srgb) for (double& v : out.v) v = byte(v) / 255.0;
        }
        return true;
    }

    // color-mix(in <space> [<method> hue]?, <color> <percentage>?, <color> <percentage>?)
    bool mixture(const std::vector<std::string_view>& args, Tone& out) {
        if (args.size() != 3) return false;
        const auto how = split_args(args[0], ' ');
        Space space;
        HueMethod method = HueMethod::Shorter;
        if (how.size() < 2 || !ascii_ieq(how[0], "in") || !parse_space(how[1], space)) return false;
        if (how.size() != 2 && (how.size() != 4 || hue_index(space) < 0 || !parse_hue_method(how[2], method) || !ascii_ieq(how[3], "hue"))) return false;
        Tone c[2];
        double part[2] = {-1.0, -1.0};
        for (int i = 0; i < 2; ++i) {
            bool has = false;
            for (std::string_view tok : split_args(args[static_cast<size_t>(i) + 1], ' ')) {
                CssNumber n;
                if (part[i] < 0.0 && parse_css_number(tok, n)) {
                    if (n.type != CssNumber::Type::Percent || n.value < 0.0 || n.value > 100.0) return false;
                    part[i] = n.value;
                } else if (has || !color(tok, c[i])) {
                    return false;
                } else {
                    has = true;
                }
            }
            if (!has) return false;
        }
        if (part[0] < 0.0) part[0] = part[1] < 0.0 ? 50.0 : 100.0 - part[1];
        if (part[1] < 0.0) part[1] = 100.0 - part[0];
        const double sum = part[0] + part[1];
        if (sum <= 0.0) return false;
        out = mix(space, method, c[0], c[1], part[0] / sum, part[1] / sum);
        out.alpha *= std::min(1.0, sum * 0.01);
        return true;
    }

    const CssColor* _current;
    int _depth = 0;
};

constexpr const char* kSpaceNames[] = {"srgb", "srgb-linear", "oklab", "oklch", "lab", "lch", "hsl", "hwb", "display-p3", "a98-rgb", "prophoto-rgb",
                                       "rec2020", "xyz-d50", "xyz-d65"};

} // namespace

const char* space_name(Space space) { return kSpaceNames[static_cast<size_t>(space)]; }

bool parse_space(std::string_view s, Space& out) {
    out = Space::XyzD65;
    if (ascii_ieq(s, "xyz")) return true;
    for (size_t i = 0; i < std::size(kSpaceNames); ++i)
        if (ascii_ieq(s, kSpaceNames[i])) { out = static_cast<Space>(i); return true; }
    return false;
}

bool parse_hue_method(std::string_view s, HueMethod& out) {
    static constexpr const char* kNames[] = {"shorter", "longer", "increasing", "decreasing"};
    for (size_t i = 0; i < std::size(kNames); ++i)
        if (ascii_ieq(s, kNames[i])) { out = static_cast<HueMethod>(i); return true; }
    return false;
}

Color mix_colors(Space space, HueMethod method, const CssColor& c1, const CssColor& c2, float w1, float w2) {
    return to_color(mix(space, method, c1.tone(), c2.tone(), w1, w2));
}

} // namespace color_detail

CssColor::CssColor(const color_detail::Tone& t) : Color(color_detail::to_color(t)) {
    using color_detail::Space;
    if (!t.legacy) _exact = new Shared{t.space == Space::Hsl || t.space == Space::Hwb ? color_detail::convert(t, Space::Srgb) : t};
}

color_detail::Tone CssColor::tone() const { return _exact ? _exact->tone : color_detail::to_tone(*this); }

CssColor mix_css_colors(const CssColor& a, const CssColor& b, float t) {
    using namespace color_detail;
    if (a.exact() || b.exact()) {
        Tone out = mix(Space::Oklab, HueMethod::Shorter, a.tone(), b.tone(), 1.0 - t, t);
        if (out.alpha <= 0.0) out.v = {};
        else if (out.alpha > 1.0) for (double& v : out.v) v *= out.alpha; // easing may leave the range
        out.alpha = std::clamp(out.alpha, 0.0, 1.0);
        return CssColor(out);
    }
    const auto round = [](float v) { return static_cast<uint8_t>(std::clamp(std::lround(v), 0l, 255l)); };
    const float from = a.a, to = b.a, alpha = from + (to - from) * t;
    if (alpha <= 0.0f) return Color::clear();
    const auto channel = [&](uint8_t x, uint8_t y) { return round((x * from * (1.0f - t) + y * to * t) / alpha); }; // premultiplied
    return Color{channel(a.r, b.r), channel(a.g, b.g), channel(a.b, b.b), round(alpha)};
}

CssColor add_css_colors(const CssColor& a, const CssColor& b) {
    using namespace color_detail;
    if (a.exact() || b.exact()) {
        const Tone p = convert(a.tone(), Space::Oklab), q = convert(b.tone(), Space::Oklab);
        Tone out{Space::Oklab, {}, std::min(1.0, p.alpha + q.alpha), static_cast<uint8_t>(p.none & q.none), false};
        for (size_t i = 0; i < 3 && out.alpha > 0.0; ++i) out.v[i] = (p.v[i] * p.alpha + q.v[i] * q.alpha) / out.alpha;
        return CssColor(out);
    }
    const float alpha = std::min(255.0f, static_cast<float>(a.a + b.a));
    if (alpha <= 0.0f) return Color::clear();
    const auto channel = [&](int x, int y) { return static_cast<uint8_t>(std::clamp(std::lround(static_cast<float>(x * a.a + y * b.a) / alpha), 0l, 255l)); };
    return Color{channel(a.r, b.r), channel(a.g, b.g), channel(a.b, b.b), static_cast<uint8_t>(alpha)};
}

DarkScheme::DarkScheme(bool dark) : _outer(std::exchange(color_detail::g_dark, dark)) {}
DarkScheme::~DarkScheme() { color_detail::g_dark = _outer; }

Color canvas_color(bool dark) { return dark ? Color::rgb(18, 18, 18) : Color::white(); }

namespace {

template <typename C>
bool parse_color(std::string_view text, const CssColor* current, C& out) {
    color_detail::Tone t;
    if (!color_detail::Parser(current).color(text, t)) return false;
    if constexpr (std::is_same_v<C, Color>) out = color_detail::to_color(t);
    else out = CssColor(t);
    return true;
}

} // namespace

bool parse_css_color(std::string_view text, Color& out) { return parse_color(text, nullptr, out); }
bool parse_css_color(std::string_view text, CssColor& out) { return parse_color(text, nullptr, out); }
bool parse_css_color_with_current(std::string_view text, const CssColor& current_color, Color& out) { return parse_color(text, &current_color, out); }
bool parse_css_color_with_current(std::string_view text, const CssColor& current_color, CssColor& out) { return parse_color(text, &current_color, out); }

} // namespace brwsr
