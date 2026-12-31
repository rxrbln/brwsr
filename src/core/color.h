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

namespace color_detail {

inline constexpr float kPi = 3.14159265358979323846f;

inline float srgb_to_linear(float c) {
    float a = std::fabs(c);
    float lin = (a <= 0.04045f) ? (a / 12.92f) : std::pow((a + 0.055f) / 1.055f, 2.4f);
    return (c < 0.0f) ? -lin : lin;
}

inline float linear_to_srgb(float c) {
    float a = std::fabs(c);
    float enc = (a <= 0.0031308f) ? (12.92f * a) : (1.055f * std::pow(a, 1.0f / 2.4f) - 0.055f);
    return (c < 0.0f) ? -enc : enc;
}

inline Color linear_srgb_to_rgba(float lr, float lg, float lb, float alpha) {
    float sr = std::clamp(linear_to_srgb(lr), 0.0f, 1.0f);
    float sg = std::clamp(linear_to_srgb(lg), 0.0f, 1.0f);
    float sb = std::clamp(linear_to_srgb(lb), 0.0f, 1.0f);
    return {clamp_u8(sr * 255.0f), clamp_u8(sg * 255.0f),
            clamp_u8(sb * 255.0f), clamp_u8(std::clamp(alpha, 0.0f, 1.0f) * 255.0f)};
}

inline float cbrt_compat(float x) {
    if (x == 0.0f) return 0.0f;
    return std::copysign(std::pow(std::fabs(x), 1.0f / 3.0f), x);
}

inline void xyz_d65_to_linear_srgb(float x, float y, float z, float& lr, float& lg, float& lb) {
    lr =  3.2409699419f * x - 1.5373831776f * y - 0.4986107603f * z;
    lg = -0.9692436363f * x + 1.8759675015f * y + 0.0415550574f * z;
    lb =  0.0556300797f * x - 0.2039769589f * y + 1.0569715142f * z;
}

inline void xyz_d50_to_d65(float x50, float y50, float z50, float& x65, float& y65, float& z65) {
    x65 =  0.9554734527f * x50 - 0.0230985369f * y50 + 0.0632593087f * z50;
    y65 = -0.0283697069f * x50 + 1.0099954580f * y50 + 0.0210413990f * z50;
    z65 =  0.0123140017f * x50 - 0.0205076964f * y50 + 1.3303659366f * z50;
}

inline Color display_p3_to_rgba(float r, float g, float b, float alpha) {
    float pr = srgb_to_linear(r);
    float pg = srgb_to_linear(g);
    float pb = srgb_to_linear(b);
    float x = 0.4865709486f * pr + 0.2656676932f * pg + 0.1982172852f * pb;
    float y = 0.2289745641f * pr + 0.6917385218f * pg + 0.0792869141f * pb;
    float z = 0.0000000000f * pr + 0.0451133819f * pg + 1.0439443689f * pb;
    float lr = 0, lg = 0, lb = 0;
    xyz_d65_to_linear_srgb(x, y, z, lr, lg, lb);
    return linear_srgb_to_rgba(lr, lg, lb, alpha);
}

inline Color hwb_to_rgba(float h, float w, float b, float alpha) {
    if (w + b >= 1.0f) {
        float gray = std::clamp(w / (w + b), 0.0f, 1.0f);
        uint8_t g8 = clamp_u8(gray * 255.0f);
        return {g8, g8, g8, clamp_u8(std::clamp(alpha, 0.0f, 1.0f) * 255.0f)};
    }
    Color pure = hsl_to_rgba(h, 1.0f, 0.5f, 1.0f);
    float scale = 1.0f - w - b;
    float rr = std::clamp((pure.r / 255.0f) * scale + w, 0.0f, 1.0f);
    float gg = std::clamp((pure.g / 255.0f) * scale + w, 0.0f, 1.0f);
    float bb = std::clamp((pure.b / 255.0f) * scale + w, 0.0f, 1.0f);
    return {clamp_u8(rr * 255.0f), clamp_u8(gg * 255.0f),
            clamp_u8(bb * 255.0f), clamp_u8(std::clamp(alpha, 0.0f, 1.0f) * 255.0f)};
}

inline Color oklab_to_rgba(float L, float a, float b, float alpha) {
    L = std::clamp(L, 0.0f, 1.0f);
    float l_ = L + 0.3963377774f * a + 0.2158037573f * b;
    float m_ = L - 0.1055613458f * a - 0.0638541728f * b;
    float s_ = L - 0.0894841775f * a - 1.2914855480f * b;
    float l = l_ * l_ * l_;
    float m = m_ * m_ * m_;
    float s = s_ * s_ * s_;
    float lr = +4.0767416621f * l - 3.3077115913f * m + 0.2309699292f * s;
    float lg = -1.2684380046f * l + 2.6097574011f * m - 0.3413193965f * s;
    float lb = -0.0041960863f * l - 0.7034186147f * m + 1.7076147010f * s;
    return linear_srgb_to_rgba(lr, lg, lb, alpha);
}

inline void rgba_to_oklab(Color c, float& L, float& a, float& b) {
    float lr = srgb_to_linear(c.r / 255.0f);
    float lg = srgb_to_linear(c.g / 255.0f);
    float lb = srgb_to_linear(c.b / 255.0f);
    float l = 0.4122214708f * lr + 0.5363325363f * lg + 0.0514459929f * lb;
    float m = 0.2119034982f * lr + 0.6806995451f * lg + 0.1073969566f * lb;
    float s = 0.0883024619f * lr + 0.2817188376f * lg + 0.6299787005f * lb;
    float l_ = cbrt_compat(l);
    float m_ = cbrt_compat(m);
    float s_ = cbrt_compat(s);
    L = 0.2104542553f * l_ + 0.7936177850f * m_ - 0.0040720468f * s_;
    a = 1.9779984951f * l_ - 2.4285922050f * m_ + 0.4505937099f * s_;
    b = 0.0259040371f * l_ + 0.7827717662f * m_ - 0.8086757660f * s_;
}

inline Color oklch_to_rgba(float L, float C, float H_deg, float alpha) {
    C = std::max(0.0f, C);
    float rad = H_deg * (kPi / 180.0f);
    return oklab_to_rgba(L, C * std::cos(rad), C * std::sin(rad), alpha);
}

inline void rgba_to_oklch(Color c, float& L, float& C, float& H_deg, bool& achromatic) {
    float a = 0.0f, b = 0.0f;
    rgba_to_oklab(c, L, a, b);
    C = std::sqrt(a * a + b * b);
    if (C < 1e-5f) {
        H_deg = 0.0f;
        achromatic = true;
    } else {
        H_deg = std::atan2(b, a) * (180.0f / kPi);
        if (H_deg < 0.0f) H_deg += 360.0f;
        achromatic = false;
    }
}

inline Color lab_to_rgba(float L, float a, float b, float alpha) {
    L = std::clamp(L, 0.0f, 100.0f);
    constexpr float kKappa = 24389.0f / 27.0f;
    constexpr float kEpsilon = 216.0f / 24389.0f;
    float f1 = (L + 16.0f) / 116.0f;
    float f0 = a / 500.0f + f1;
    float f2 = f1 - b / 200.0f;
    float f0_3 = f0 * f0 * f0;
    float f1_3 = f1 * f1 * f1;
    float f2_3 = f2 * f2 * f2;
    float x = (f0_3 > kEpsilon) ? f0_3 : ((116.0f * f0 - 16.0f) / kKappa);
    float y = (L > kKappa * kEpsilon) ? f1_3 : (L / kKappa);
    float z = (f2_3 > kEpsilon) ? f2_3 : ((116.0f * f2 - 16.0f) / kKappa);
    float x50 = x * 0.9642956764f;
    float y50 = y * 1.0f;
    float z50 = z * 0.8251046025f;
    float x65 = 0, y65 = 0, z65 = 0;
    xyz_d50_to_d65(x50, y50, z50, x65, y65, z65);
    float lr = 0, lg = 0, lb = 0;
    xyz_d65_to_linear_srgb(x65, y65, z65, lr, lg, lb);
    return linear_srgb_to_rgba(lr, lg, lb, alpha);
}

inline Color lch_to_rgba(float L, float C, float H_deg, float alpha) {
    C = std::max(0.0f, C);
    float rad = H_deg * (kPi / 180.0f);
    return lab_to_rgba(L, C * std::cos(rad), C * std::sin(rad), alpha);
}

inline void rgba_to_hsl(Color c, float& h, float& s, float& l, bool& achromatic) {
    float r = c.r / 255.0f, g = c.g / 255.0f, b = c.b / 255.0f;
    float mx = std::max(r, std::max(g, b));
    float mn = std::min(r, std::min(g, b));
    float d = mx - mn;
    l = 0.5f * (mx + mn);
    if (d < 1e-6f) {
        h = 0.0f; s = 0.0f; achromatic = true;
        return;
    }
    achromatic = false;
    s = d / (1.0f - std::fabs(2.0f * l - 1.0f));
    if (mx == r) h = 60.0f * std::fmod((g - b) / d, 6.0f);
    else if (mx == g) h = 60.0f * ((b - r) / d + 2.0f);
    else h = 60.0f * ((r - g) / d + 4.0f);
    if (h < 0.0f) h += 360.0f;
}

inline bool parse_num_strict(std::string_view s, float& out) {
    s = trim_view(s);
    if (s.empty()) return false;
    std::string tmp(s);
    char* end = nullptr;
    float v = std::strtof(tmp.c_str(), &end);
    if (end == tmp.c_str() || *end != '\0' || !std::isfinite(v)) return false;
    out = v;
    return true;
}

// Lightweight recursive-descent evaluator for CSS Values 4 §10.9 calc()/min()/max()/clamp()
// inside color channels (e.g. Discord's `hsl(223 calc(1 * 6.7%) 20.6% / 1)`).
inline bool eval_color_math(std::string_view expr, float& out_val, bool& out_pct, int depth = 0) {
    if (depth > 8) return false;
    expr = trim_view(expr);
    if (expr.empty()) return false;

    auto eval_list_fn = [&](std::string_view inner, int mode, float& rv, bool& rpct) -> bool {
        // mode: 0=min, 1=max, 2=clamp
        float vals[16]{};
        bool pcts[16]{};
        int n = 0;
        size_t st = 0;
        int pd = 0;
        for (size_t i = 0; i <= inner.size(); ++i) {
            if (i < inner.size()) {
                if (inner[i] == '(') ++pd;
                else if (inner[i] == ')' && pd > 0) --pd;
            }
            if (i == inner.size() || (inner[i] == ',' && pd == 0)) {
                if (n >= 16) return false;
                if (!eval_color_math(inner.substr(st, i - st), vals[n], pcts[n], depth + 1)) return false;
                ++n;
                st = i + 1;
            }
        }
        if (n == 0) return false;
        rpct = pcts[0];
        if (mode == 0) {
            float m = vals[0];
            for (int k = 1; k < n; ++k) if (vals[k] < m) m = vals[k];
            rv = m;
            return true;
        }
        if (mode == 1) {
            float m = vals[0];
            for (int k = 1; k < n; ++k) if (vals[k] > m) m = vals[k];
            rv = m;
            return true;
        }
        if (mode == 2 && n == 3) {
            rv = std::clamp(vals[1], vals[0], vals[2]);
            rpct = pcts[0] || pcts[1] || pcts[2];
            return true;
        }
        return false;
    };

    struct Parser {
        std::string_view s;
        size_t p = 0;
        int depth = 0;
        const decltype(eval_list_fn)& list_fn;
        int expr_depth = 0;

        void skip_ws() { while (p < s.size() && is_ascii_space(s[p])) ++p; }
        bool parse_expr(float& v, bool& pct) {
            if (!parse_term(v, pct)) return false;
            for (;;) {
                skip_ws();
                if (p >= s.size() || (s[p] != '+' && s[p] != '-')) break;
                char op = s[p++];
                float rhs = 0.0f; bool rpct = false;
                if (!parse_term(rhs, rpct)) return false;
                v = (op == '+') ? (v + rhs) : (v - rhs);
                pct = pct || rpct;
            }
            return std::isfinite(v);
        }
        bool parse_term(float& v, bool& pct) {
            if (!parse_factor(v, pct)) return false;
            for (;;) {
                skip_ws();
                if (p >= s.size() || (s[p] != '*' && s[p] != '/')) break;
                char op = s[p++];
                float rhs = 0.0f; bool rpct = false;
                if (!parse_factor(rhs, rpct)) return false;
                if (op == '*') v *= rhs;
                else {
                    if (rhs == 0.0f) return false;
                    v /= rhs;
                }
                pct = pct || rpct;
            }
            return std::isfinite(v);
        }
        bool parse_factor(float& v, bool& pct) {
            bool neg = false;
            for (;;) {
                skip_ws();
                if (p >= s.size()) return false;
                if (s[p] == '+') { ++p; continue; }
                if (s[p] == '-') { ++p; neg = !neg; continue; }
                break;
            }
            if (s[p] == '(') {
                constexpr int kMaxExprDepth = 32;
                if (expr_depth >= kMaxExprDepth) return false;
                ++expr_depth;
                ++p;
                const bool ok = parse_expr(v, pct);
                --expr_depth;
                if (!ok) return false;
                skip_ws();
                if (p >= s.size() || s[p] != ')') return false;
                ++p;
                if (neg) v = -v;
                return true;
            }
            // Nested calc()/min()/max()/clamp()
            if ((s[p] >= 'a' && s[p] <= 'z') || (s[p] >= 'A' && s[p] <= 'Z')) {
                size_t id_st = p;
                while (p < s.size() && ((s[p] >= 'a' && s[p] <= 'z') || (s[p] >= 'A' && s[p] <= 'Z'))) ++p;
                std::string_view fn = s.substr(id_st, p - id_st);
                if (p >= s.size() || s[p] != '(') return false;
                size_t body_st = ++p;
                int pd = 1;
                while (p < s.size() && pd > 0) {
                    if (s[p] == '(') ++pd;
                    else if (s[p] == ')') --pd;
                    ++p;
                }
                if (pd != 0) return false;
                std::string_view inner = s.substr(body_st, p - body_st - 1);
                bool ok = false;
                if (ascii_ieq(fn, "calc")) ok = eval_color_math(inner, v, pct, depth + 1);
                else if (ascii_ieq(fn, "min")) ok = list_fn(inner, 0, v, pct);
                else if (ascii_ieq(fn, "max")) ok = list_fn(inner, 1, v, pct);
                else if (ascii_ieq(fn, "clamp")) ok = list_fn(inner, 2, v, pct);
                if (!ok) return false;
                if (neg) v = -v;
                return true;
            }
            size_t num_st = p;
            bool has_digit = false;
            while (p < s.size() && ((s[p] >= '0' && s[p] <= '9') || s[p] == '.')) {
                if (s[p] >= '0' && s[p] <= '9') has_digit = true;
                ++p;
            }
            if (!has_digit) return false;
            if (p < s.size() && (s[p] == 'e' || s[p] == 'E')) {
                size_t ep = p + 1;
                if (ep < s.size() && (s[ep] == '+' || s[ep] == '-')) ++ep;
                size_t dg = ep;
                while (ep < s.size() && s[ep] >= '0' && s[ep] <= '9') ++ep;
                if (ep > dg) p = ep;
            }
            if (!parse_num_strict(s.substr(num_st, p - num_st), v)) return false;
            pct = false;
            if (p < s.size() && s[p] == '%') {
                pct = true;
                ++p;
            } else {
                // Optional angle unit (deg/rad/grad/turn)
                size_t u_st = p;
                while (p < s.size() && ((s[p] >= 'a' && s[p] <= 'z') || (s[p] >= 'A' && s[p] <= 'Z'))) ++p;
                std::string_view unit = s.substr(u_st, p - u_st);
                if (!unit.empty()) {
                    if (ascii_ieq(unit, "deg")) {}
                    else if (ascii_ieq(unit, "rad")) v *= (180.0f / kPi);
                    else if (ascii_ieq(unit, "grad")) v *= 0.9f;
                    else if (ascii_ieq(unit, "turn")) v *= 360.0f;
                    else return false;
                }
            }
            if (neg) v = -v;
            return true;
        }
    };

    // Unwrap outer calc()/min()/max()/clamp() if the whole expression is a single call
    if (expr.back() == ')') {
        size_t op = expr.find('(');
        if (op != std::string_view::npos && op > 0) {
            int pd = 0;
            bool wraps = true;
            for (size_t i = op; i < expr.size(); ++i) {
                if (expr[i] == '(') ++pd;
                else if (expr[i] == ')') { --pd; if (pd == 0 && i + 1 < expr.size()) { wraps = false; break; } }
            }
            if (wraps && pd == 0) {
                std::string_view fn = expr.substr(0, op);
                std::string_view inner = expr.substr(op + 1, expr.size() - op - 2);
                if (ascii_ieq(fn, "min")) return eval_list_fn(inner, 0, out_val, out_pct);
                if (ascii_ieq(fn, "max")) return eval_list_fn(inner, 1, out_val, out_pct);
                if (ascii_ieq(fn, "clamp")) return eval_list_fn(inner, 2, out_val, out_pct);
                if (ascii_ieq(fn, "calc")) return eval_color_math(inner, out_val, out_pct, depth + 1);
            }
        }
    }

    Parser pr{expr, 0, depth, eval_list_fn};
    float v = 0.0f; bool pct = false;
    if (!pr.parse_expr(v, pct)) return false;
    pr.skip_ws();
    if (pr.p != expr.size()) return false;
    out_val = v;
    out_pct = pct;
    return true;
}

inline bool parse_angle(std::string_view tok, float& deg) {
    tok = trim_view(tok);
    if (tok.empty()) return false;
    if (ascii_ieq(tok, "none")) { deg = 0.0f; return true; }
    if (tok.find('(') != std::string_view::npos) {
        bool pct = false;
        return eval_color_math(tok, deg, pct);
    }
    float scale = 1.0f;
    if (tok.size() > 4 && ascii_ieq(tok.substr(tok.size() - 4), "grad")) {
        tok.remove_suffix(4); scale = 0.9f;
    } else if (tok.size() > 4 && ascii_ieq(tok.substr(tok.size() - 4), "turn")) {
        tok.remove_suffix(4); scale = 360.0f;
    } else if (tok.size() > 3 && ascii_ieq(tok.substr(tok.size() - 3), "deg")) {
        tok.remove_suffix(3); scale = 1.0f;
    } else if (tok.size() > 3 && ascii_ieq(tok.substr(tok.size() - 3), "rad")) {
        tok.remove_suffix(3); scale = 180.0f / kPi;
    }
    float v = 0.0f;
    if (!parse_num_strict(tok, v)) return false;
    deg = v * scale;
    return true;
}

inline bool parse_chan(std::string_view tok, float& val, bool& is_pct) {
    tok = trim_view(tok);
    if (tok.empty()) return false;
    if (ascii_ieq(tok, "none")) { val = 0.0f; is_pct = false; return true; }
    if (tok.find('(') != std::string_view::npos) {
        return eval_color_math(tok, val, is_pct);
    }
    is_pct = false;
    if (tok.back() == '%') {
        is_pct = true;
        tok.remove_suffix(1);
    }
    return parse_num_strict(tok, val);
}

inline bool parse_alpha(std::string_view tok, float& alpha) {
    float v = 1.0f;
    bool pct = false;
    if (!parse_chan(tok, v, pct)) return false;
    alpha = std::clamp(pct ? (v * 0.01f) : v, 0.0f, 1.0f);
    return true;
}

inline std::vector<std::string_view> split_top_level_commas(std::string_view s) {
    std::vector<std::string_view> out;
    size_t start = 0;
    int depth = 0;
    for (size_t i = 0; i <= s.size(); ++i) {
        if (i < s.size()) {
            if (s[i] == '(') ++depth;
            else if (s[i] == ')' && depth > 0) --depth;
        }
        if (i == s.size() || (s[i] == ',' && depth == 0)) {
            out.push_back(trim_view(s.substr(start, i - start)));
            start = i + 1;
        }
    }
    return out;
}

inline std::vector<std::string_view> split_top_level_ws(std::string_view s) {
    std::vector<std::string_view> out;
    size_t i = 0, n = s.size();
    while (i < n) {
        while (i < n && is_ascii_space(s[i])) ++i;
        if (i >= n) break;
        size_t start = i;
        int depth = 0;
        while (i < n && (!is_ascii_space(s[i]) || depth > 0)) {
            if (s[i] == '(') ++depth;
            else if (s[i] == ')' && depth > 0) --depth;
            ++i;
        }
        out.push_back(s.substr(start, i - start));
    }
    return out;
}

// Splits a color function body into 3 channel tokens + optional alpha token.
// Parenthesis-depth-aware so calc()/min()/max()/clamp() inside channels work cleanly.
inline bool split_color_args(std::string_view body, bool allow_commas,
                             std::string_view toks[4], int& count) {
    body = trim_view(body);
    if (body.empty()) return false;
    count = 0;

    size_t slash = std::string_view::npos;
    size_t comma = std::string_view::npos;
    int depth = 0;
    for (size_t i = 0; i < body.size(); ++i) {
        if (body[i] == '(') { ++depth; continue; }
        if (body[i] == ')') { if (depth > 0) --depth; continue; }
        if (depth != 0) continue;
        if (body[i] == '/') {
            if (slash != std::string_view::npos) return false;
            slash = i;
        } else if (body[i] == ',') {
            if (comma == std::string_view::npos) comma = i;
        }
    }
    if (slash != std::string_view::npos) {
        if (comma != std::string_view::npos) return false;
        auto left = split_top_level_ws(body.substr(0, slash));
        auto right = split_top_level_ws(body.substr(slash + 1));
        if (left.size() != 3 || right.size() != 1) return false;
        toks[0] = left[0]; toks[1] = left[1]; toks[2] = left[2]; toks[3] = right[0];
        count = 4;
        return true;
    }
    if (comma != std::string_view::npos) {
        if (!allow_commas) return false;
        auto parts = split_top_level_commas(body);
        if (parts.size() != 3 && parts.size() != 4) return false;
        for (size_t i = 0; i < parts.size(); ++i) {
            if (parts[i].empty()) return false;
            toks[count++] = parts[i];
        }
        return true;
    }
    auto parts = split_top_level_ws(body);
    if (parts.size() != 3) return false;
    toks[0] = parts[0]; toks[1] = parts[1]; toks[2] = parts[2];
    count = 3;
    return true;
}

enum class HueMethod : uint8_t { Shorter, Longer, Increasing, Decreasing };

inline float interp_hue(float h1, bool ach1, float h2, bool ach2, float w1, float w2, HueMethod method) {
    if (ach1 && ach2) return 0.0f;
    if (ach1) return h2;
    if (ach2) return h1;
    h1 = std::fmod(h1, 360.0f); if (h1 < 0.0f) h1 += 360.0f;
    h2 = std::fmod(h2, 360.0f); if (h2 < 0.0f) h2 += 360.0f;
    float diff = h2 - h1;
    switch (method) {
    case HueMethod::Shorter:
        if (diff > 180.0f) h1 += 360.0f;
        else if (diff < -180.0f) h2 += 360.0f;
        break;
    case HueMethod::Longer:
        if (diff > 0.0f && diff < 180.0f) h1 += 360.0f;
        else if (diff > -180.0f && diff <= 0.0f) h2 += 360.0f;
        break;
    case HueMethod::Increasing:
        if (h2 < h1) h2 += 360.0f;
        break;
    case HueMethod::Decreasing:
        if (h1 < h2) h1 += 360.0f;
        break;
    }
    float h = std::fmod(w1 * h1 + w2 * h2, 360.0f);
    return (h < 0.0f) ? (h + 360.0f) : h;
}

// Color spaces to interpolate in (CSS Color 4 12.1); the XYZ spaces are linear like SrgbLinear
enum class MixSpace : uint8_t { Srgb, SrgbLinear, Oklab, Oklch, Lab, Lch, Hsl, Hwb };

inline bool parse_mix_space(std::string_view s, MixSpace& out) {
    static constexpr std::pair<const char*, MixSpace> kNames[] = {
        {"srgb", MixSpace::Srgb}, {"srgb-linear", MixSpace::SrgbLinear}, {"xyz", MixSpace::SrgbLinear}, {"xyz-d50", MixSpace::SrgbLinear},
        {"xyz-d65", MixSpace::SrgbLinear}, {"oklab", MixSpace::Oklab}, {"oklch", MixSpace::Oklch}, {"lab", MixSpace::Lab}, {"lch", MixSpace::Lch},
        {"hsl", MixSpace::Hsl}, {"hwb", MixSpace::Hwb}};
    for (const auto& [name, space] : kNames) if (ascii_ieq(s, name)) { out = space; return true; }
    return false;
}

inline bool parse_hue_method(std::string_view s, HueMethod& out) {
    static constexpr std::pair<const char*, HueMethod> kNames[] = {
        {"shorter", HueMethod::Shorter}, {"longer", HueMethod::Longer}, {"increasing", HueMethod::Increasing}, {"decreasing", HueMethod::Decreasing}};
    for (const auto& [name, method] : kNames) if (ascii_ieq(s, name)) { out = method; return true; }
    return false;
}

inline void rgba_to_lab(Color c, float& L, float& a, float& b) {
    const float lr = srgb_to_linear(c.r / 255.0f), lg = srgb_to_linear(c.g / 255.0f), lb = srgb_to_linear(c.b / 255.0f);
    const float x = 0.4123907993f * lr + 0.3575843394f * lg + 0.1804807884f * lb;
    const float y = 0.2126390059f * lr + 0.7151686788f * lg + 0.0721923154f * lb;
    const float z = 0.0193308187f * lr + 0.1191947798f * lg + 0.9505321522f * lb;
    auto f = [](float v) { return v > 216.0f / 24389.0f ? cbrt_compat(v) : (24389.0f / 27.0f * v + 16.0f) / 116.0f; };
    const float fx = f((1.0479297925f * x + 0.0229468706f * y - 0.0501922663f * z) / 0.9642956764f);
    const float fy = f(0.0296278087f * x + 0.9904344267f * y - 0.0170737991f * z);
    const float fz = f((-0.0092430406f * x + 0.0150551914f * y + 0.7518742814f * z) / 0.8251046025f);
    L = 116.0f * fy - 16.0f;
    a = 500.0f * (fx - fy);
    b = 200.0f * (fy - fz);
}

// `w1` parts of one color and `w2` of the other, 1 together, premultiplied by their alpha
inline Color mix_colors(MixSpace space, HueMethod method, Color c1, Color c2, float w1, float w2, float alpha_mult = 1.0f) {
    const float a1 = c1.a / 255.0f, a2 = c2.a / 255.0f, alpha = w1 * a1 + w2 * a2;
    const float out_alpha = std::clamp(alpha * alpha_mult, 0.0f, 1.0f);
    auto mix = [&](float x, float y) { return alpha <= 1e-6f ? w1 * x + w2 * y : (w1 * x * a1 + w2 * y * a2) / alpha; };
    // Three numbers in the space; the angle comes last
    auto split = [&](Color c, float (&v)[3], bool& gray) {
        gray = false;
        auto polar = [&] {
            const float a = v[1], b = v[2];
            v[1] = std::sqrt(a * a + b * b);
            gray = v[1] < (space == MixSpace::Lch ? 1.5e-2f : 1e-4f);
            v[2] = gray ? 0.0f : std::atan2(b, a) * (180.0f / kPi);
        };
        switch (space) {
        case MixSpace::Srgb: v[0] = c.r / 255.0f; v[1] = c.g / 255.0f; v[2] = c.b / 255.0f; break;
        case MixSpace::SrgbLinear: v[0] = srgb_to_linear(c.r / 255.0f); v[1] = srgb_to_linear(c.g / 255.0f); v[2] = srgb_to_linear(c.b / 255.0f); break;
        case MixSpace::Oklab: rgba_to_oklab(c, v[0], v[1], v[2]); break;
        case MixSpace::Oklch: rgba_to_oklab(c, v[0], v[1], v[2]); polar(); break;
        case MixSpace::Lab: rgba_to_lab(c, v[0], v[1], v[2]); break;
        case MixSpace::Lch: rgba_to_lab(c, v[0], v[1], v[2]); polar(); break;
        case MixSpace::Hsl: rgba_to_hsl(c, v[2], v[0], v[1], gray); break;
        case MixSpace::Hwb: {
            float s = 0.0f, l = 0.0f;
            rgba_to_hsl(c, v[2], s, l, gray);
            v[0] = std::min({c.r, c.g, c.b}) / 255.0f;
            v[1] = 1.0f - std::max({c.r, c.g, c.b}) / 255.0f;
            break;
        }
        }
    };
    float p[3], q[3];
    bool gray1 = false, gray2 = false;
    split(c1, p, gray1);
    split(c2, q, gray2);
    const bool angle = space == MixSpace::Oklch || space == MixSpace::Lch || space == MixSpace::Hsl || space == MixSpace::Hwb;
    const float x = mix(p[0], q[0]), y = mix(p[1], q[1]);
    const float z = angle ? interp_hue(p[2], gray1, q[2], gray2, w1, w2, method) : mix(p[2], q[2]);
    auto byte = [](float v) { return clamp_u8(std::clamp(v, 0.0f, 1.0f) * 255.0f); };
    switch (space) {
    case MixSpace::Srgb: break;
    case MixSpace::SrgbLinear: return linear_srgb_to_rgba(x, y, z, out_alpha);
    case MixSpace::Oklab: return oklab_to_rgba(x, y, z, out_alpha);
    case MixSpace::Oklch: return oklch_to_rgba(x, y, z, out_alpha);
    case MixSpace::Lab: return lab_to_rgba(x, y, z, out_alpha);
    case MixSpace::Lch: return lch_to_rgba(x, y, z, out_alpha);
    case MixSpace::Hsl: return hsl_to_rgba(z, x, y, out_alpha);
    case MixSpace::Hwb: return hwb_to_rgba(z, x, y, out_alpha);
    }
    return {byte(x), byte(y), byte(z), byte(out_alpha)};
}

inline bool parse_css_color_impl(std::string_view raw, Color& out, const Color* current_color, int depth) {
    if (depth > 8) return false;
    std::string_view s = trim_view(raw);
    if (s.empty()) return false;

    if (current_color && ascii_ieq(s, "currentColor")) {
        out = *current_color;
        return true;
    }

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

    if (s.back() == ')') {
        size_t open = s.find('(');
        if (open != std::string_view::npos && open > 0) {
            int pd = 0;
            bool wraps = true;
            for (size_t i = open; i < s.size(); ++i) {
                if (s[i] == '(') ++pd;
                else if (s[i] == ')') {
                    --pd;
                    if (pd == 0 && i + 1 < s.size()) { wraps = false; break; }
                }
            }
            if (pd != 0) wraps = false;
            std::string_view fn = wraps ? s.substr(0, open) : std::string_view{};
            std::string_view body = wraps ? s.substr(open + 1, s.size() - open - 2) : std::string_view{};
            if (!wraps) fn = {};

            // CSS Color 4: rgb() / rgba() (legacy comma & modern space + / alpha)
            if (ascii_ieq(fn, "rgb") || ascii_ieq(fn, "rgba")) {
                std::string_view toks[4];
                int cnt = 0;
                if (!split_color_args(body, true, toks, cnt)) return false;
                float c[3]{}; bool p[3]{};
                for (int k = 0; k < 3; ++k)
                    if (!parse_chan(toks[k], c[k], p[k])) return false;
                float alpha = 1.0f;
                if (cnt == 4 && !parse_alpha(toks[3], alpha)) return false;
                auto chan = [](float val, bool is_p) { return clamp_u8(is_p ? val * 2.55f : val); };
                out = {chan(c[0], p[0]), chan(c[1], p[1]), chan(c[2], p[2]), clamp_u8(alpha * 255.0f)};
                return true;
            }

            // CSS Color 4: hsl() / hsla() (legacy comma & modern space + / alpha)
            if (ascii_ieq(fn, "hsl") || ascii_ieq(fn, "hsla")) {
                std::string_view toks[4];
                int cnt = 0;
                if (!split_color_args(body, true, toks, cnt)) return false;
                float h = 0.0f, sat = 0.0f, lit = 0.0f;
                bool ps = false, pl = false;
                if (!parse_angle(toks[0], h) || !parse_chan(toks[1], sat, ps) || !parse_chan(toks[2], lit, pl))
                    return false;
                float alpha = 1.0f;
                if (cnt == 4 && !parse_alpha(toks[3], alpha)) return false;
                out = hsl_to_rgba(h, sat * 0.01f, lit * 0.01f, alpha);
                return true;
            }

            // CSS Color 4: hwb(H W% B% [/ A])
            if (ascii_ieq(fn, "hwb")) {
                std::string_view toks[4];
                int cnt = 0;
                if (!split_color_args(body, false, toks, cnt)) return false;
                float h = 0.0f, w = 0.0f, b = 0.0f;
                bool pw = false, pb = false;
                if (!parse_angle(toks[0], h) || !parse_chan(toks[1], w, pw) || !parse_chan(toks[2], b, pb))
                    return false;
                float alpha = 1.0f;
                if (cnt == 4 && !parse_alpha(toks[3], alpha)) return false;
                out = hwb_to_rgba(h, w * 0.01f, b * 0.01f, alpha);
                return true;
            }

            // CSS Color 4: oklab(L a b [/ A])
            if (ascii_ieq(fn, "oklab")) {
                std::string_view toks[4];
                int cnt = 0;
                if (!split_color_args(body, false, toks, cnt)) return false;
                float L = 0.0f, a = 0.0f, b = 0.0f;
                bool pL = false, pa = false, pb = false;
                if (!parse_chan(toks[0], L, pL) || !parse_chan(toks[1], a, pa) || !parse_chan(toks[2], b, pb))
                    return false;
                float alpha = 1.0f;
                if (cnt == 4 && !parse_alpha(toks[3], alpha)) return false;
                if (pL) L *= 0.01f;
                if (pa) a *= 0.004f; // 100% = 0.4
                if (pb) b *= 0.004f;
                out = oklab_to_rgba(L, a, b, alpha);
                return true;
            }

            // CSS Color 4: oklch(L C H [/ A])
            if (ascii_ieq(fn, "oklch")) {
                std::string_view toks[4];
                int cnt = 0;
                if (!split_color_args(body, false, toks, cnt)) return false;
                float L = 0.0f, C = 0.0f, H = 0.0f;
                bool pL = false, pC = false;
                if (!parse_chan(toks[0], L, pL) || !parse_chan(toks[1], C, pC) || !parse_angle(toks[2], H))
                    return false;
                float alpha = 1.0f;
                if (cnt == 4 && !parse_alpha(toks[3], alpha)) return false;
                if (pL) L *= 0.01f;
                if (pC) C *= 0.004f; // 100% = 0.4
                out = oklch_to_rgba(L, C, H, alpha);
                return true;
            }

            // CSS Color 4: lab(L a b [/ A])
            if (ascii_ieq(fn, "lab")) {
                std::string_view toks[4];
                int cnt = 0;
                if (!split_color_args(body, false, toks, cnt)) return false;
                float L = 0.0f, a = 0.0f, b = 0.0f;
                bool pL = false, pa = false, pb = false;
                if (!parse_chan(toks[0], L, pL) || !parse_chan(toks[1], a, pa) || !parse_chan(toks[2], b, pb))
                    return false;
                float alpha = 1.0f;
                if (cnt == 4 && !parse_alpha(toks[3], alpha)) return false;
                if (pa) a *= 1.25f; // 100% = 125
                if (pb) b *= 1.25f;
                out = lab_to_rgba(L, a, b, alpha);
                return true;
            }

            // CSS Color 4: lch(L C H [/ A])
            if (ascii_ieq(fn, "lch")) {
                std::string_view toks[4];
                int cnt = 0;
                if (!split_color_args(body, false, toks, cnt)) return false;
                float L = 0.0f, C = 0.0f, H = 0.0f;
                bool pL = false, pC = false;
                if (!parse_chan(toks[0], L, pL) || !parse_chan(toks[1], C, pC) || !parse_angle(toks[2], H))
                    return false;
                float alpha = 1.0f;
                if (cnt == 4 && !parse_alpha(toks[3], alpha)) return false;
                if (pC) C *= 1.5f; // 100% = 150
                out = lch_to_rgba(L, C, H, alpha);
                return true;
            }

            // CSS Color 4: color(<colorspace> c1 c2 c3 [/ alpha])
            if (ascii_ieq(fn, "color")) {
                std::string_view b = trim_view(body);
                if (b.find(',') != std::string_view::npos) return false;
                size_t slash = b.find('/');
                float alpha = 1.0f;
                std::string_view left = b;
                if (slash != std::string_view::npos) {
                    if (b.find('/', slash + 1) != std::string_view::npos) return false;
                    auto rt = split_ws(b.substr(slash + 1));
                    if (rt.size() != 1 || !parse_alpha(rt[0], alpha)) return false;
                    left = b.substr(0, slash);
                }
                auto parts = split_ws(left);
                if (parts.size() != 4) return false;
                float c[3]{}; bool p[3]{};
                for (int k = 0; k < 3; ++k) {
                    if (!parse_chan(parts[k + 1], c[k], p[k])) return false;
                    if (p[k]) c[k] *= 0.01f;
                }
                std::string_view cs = parts[0];
                if (ascii_ieq(cs, "srgb")) {
                    out = {clamp_u8(std::clamp(c[0], 0.0f, 1.0f) * 255.0f),
                           clamp_u8(std::clamp(c[1], 0.0f, 1.0f) * 255.0f),
                           clamp_u8(std::clamp(c[2], 0.0f, 1.0f) * 255.0f),
                           clamp_u8(alpha * 255.0f)};
                    return true;
                }
                if (ascii_ieq(cs, "srgb-linear")) {
                    out = linear_srgb_to_rgba(c[0], c[1], c[2], alpha);
                    return true;
                }
                if (ascii_ieq(cs, "display-p3")) {
                    out = display_p3_to_rgba(c[0], c[1], c[2], alpha);
                    return true;
                }
                if (ascii_ieq(cs, "xyz") || ascii_ieq(cs, "xyz-d65")) {
                    float lr = 0, lg = 0, lb = 0;
                    xyz_d65_to_linear_srgb(c[0], c[1], c[2], lr, lg, lb);
                    out = linear_srgb_to_rgba(lr, lg, lb, alpha);
                    return true;
                }
                if (ascii_ieq(cs, "xyz-d50")) {
                    float x65 = 0, y65 = 0, z65 = 0, lr = 0, lg = 0, lb = 0;
                    xyz_d50_to_d65(c[0], c[1], c[2], x65, y65, z65);
                    xyz_d65_to_linear_srgb(x65, y65, z65, lr, lg, lb);
                    out = linear_srgb_to_rgba(lr, lg, lb, alpha);
                    return true;
                }
                return false;
            }

            // CSS Color 5: light-dark(<light-color>, <dark-color>) -> resolves to <light-color>
            if (ascii_ieq(fn, "light-dark")) {
                auto args = split_top_level_commas(body);
                if (args.size() != 2 || args[0].empty() || args[1].empty()) return false;
                Color dark_dummy;
                if (!ascii_ieq(args[1], "currentColor") &&
                    !parse_css_color_impl(args[1], dark_dummy, current_color, depth + 1))
                    return false;
                return parse_css_color_impl(args[0], out, current_color, depth + 1);
            }

            // CSS Color 5: color-mix(in <space> [<hue-method>], <color1> [<pct1>], <color2> [<pct2>])
            if (ascii_ieq(fn, "color-mix")) {
                auto args = split_top_level_commas(body);
                if (args.size() != 3) return false;
                auto space_toks = split_ws(args[0]);
                if (space_toks.size() < 2 || !ascii_ieq(space_toks[0], "in")) return false;
                MixSpace space;
                HueMethod hmethod = HueMethod::Shorter;
                if (!parse_mix_space(space_toks[1], space)) return false;
                if (space_toks.size() == 4 ? !ascii_ieq(space_toks[3], "hue") || !parse_hue_method(space_toks[2], hmethod) : space_toks.size() != 2)
                    return false;

                auto parse_mix_stop = [&](std::string_view arg, Color& col, float& pct, bool& has_pct) -> bool {
                    auto toks = split_top_level_ws(arg);
                    if (toks.empty() || toks.size() > 2) return false;
                    has_pct = false;
                    pct = 0.0f;
                    if (toks.size() == 1) {
                        return parse_css_color_impl(toks[0], col, current_color, depth + 1);
                    }
                    bool p0 = (!toks[0].empty() && toks[0].back() == '%');
                    bool p1 = (!toks[1].empty() && toks[1].back() == '%');
                    if (p1 && !p0) {
                        if (!parse_num_strict(toks[1].substr(0, toks[1].size() - 1), pct)) return false;
                        has_pct = true;
                        return parse_css_color_impl(toks[0], col, current_color, depth + 1);
                    }
                    if (p0 && !p1) {
                        if (!parse_num_strict(toks[0].substr(0, toks[0].size() - 1), pct)) return false;
                        has_pct = true;
                        return parse_css_color_impl(toks[1], col, current_color, depth + 1);
                    }
                    return false;
                };

                Color c1, c2;
                float p1 = 0.0f, p2 = 0.0f;
                bool hp1 = false, hp2 = false;
                if (!parse_mix_stop(args[1], c1, p1, hp1) || !parse_mix_stop(args[2], c2, p2, hp2))
                    return false;
                if (!hp1 && !hp2) { p1 = 50.0f; p2 = 50.0f; }
                else if (hp1 && !hp2) { p2 = 100.0f - p1; }
                else if (!hp1 && hp2) { p1 = 100.0f - p2; }
                if (p1 < 0.0f || p2 < 0.0f || p1 > 100.0f || p2 > 100.0f) return false;
                float psum = p1 + p2;
                if (psum <= 1e-6f) return false;
                float alpha_mult = (psum < 100.0f) ? (psum * 0.01f) : 1.0f;
                float w1 = p1 / psum;
                float w2 = p2 / psum;

                out = mix_colors(space, hmethod, c1, c2, w1, w2, alpha_mult);
                return true;
            }
        }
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
        {"antiquewhite", 250, 235, 215, 255}, {"lightsteelblue", 176, 196, 222, 255}, {"bisque", 255, 228, 196, 255}, {"blanchedalmond", 255, 235, 205, 255},
        {"blueviolet", 138, 43, 226, 255}, {"burlywood", 222, 184, 135, 255}, {"chartreuse", 127, 255, 0, 255},
        {"cornsilk", 255, 248, 220, 255}, {"darkcyan", 0, 139, 139, 255}, {"darkgoldenrod", 184, 134, 11, 255},
        {"darkkhaki", 189, 183, 107, 255}, {"darkmagenta", 139, 0, 139, 255}, {"darkolivegreen", 85, 107, 47, 255},
        {"darkorange", 255, 140, 0, 255}, {"darkorchid", 153, 50, 204, 255}, {"darksalmon", 233, 150, 122, 255},
        {"darkseagreen", 143, 188, 143, 255}, {"darkslateblue", 72, 61, 139, 255}, {"darkslategrey", 47, 79, 79, 255},
        {"darkturquoise", 0, 206, 209, 255}, {"darkviolet", 148, 0, 211, 255}, {"deeppink", 255, 20, 147, 255},
        {"floralwhite", 255, 250, 240, 255}, {"goldenrod", 218, 165, 32, 255}, {"greenyellow", 173, 255, 47, 255},
        {"honeydew", 240, 255, 240, 255}, {"lavenderblush", 255, 240, 245, 255}, {"lawngreen", 124, 252, 0, 255},
        {"lemonchiffon", 255, 250, 205, 255}, {"lightcoral", 240, 128, 128, 255}, {"lightcyan", 224, 255, 255, 255},
        {"lightgoldenrodyellow", 250, 250, 210, 255}, {"lightpink", 255, 182, 193, 255}, {"lightsalmon", 255, 160, 122, 255},
        {"lightseagreen", 32, 178, 170, 255}, {"lightskyblue", 135, 206, 250, 255}, {"lightslategrey", 119, 136, 153, 255},
        {"lightyellow", 255, 255, 224, 255}, {"limegreen", 50, 205, 50, 255}, {"mediumaquamarine", 102, 205, 170, 255},
        {"mediumblue", 0, 0, 205, 255}, {"mediumorchid", 186, 85, 211, 255}, {"mediumpurple", 147, 112, 219, 255},
        {"mediumslateblue", 123, 104, 238, 255}, {"mediumspringgreen", 0, 250, 154, 255}, {"mediumturquoise", 72, 209, 204, 255},
        {"mediumvioletred", 199, 21, 133, 255}, {"mistyrose", 255, 228, 225, 255}, {"moccasin", 255, 228, 181, 255},
        {"navajowhite", 255, 222, 173, 255}, {"oldlace", 253, 245, 230, 255}, {"olivedrab", 107, 142, 35, 255},
        {"palegoldenrod", 238, 232, 170, 255}, {"paleturquoise", 175, 238, 238, 255}, {"palevioletred", 219, 112, 147, 255},
        {"papayawhip", 255, 239, 213, 255}, {"peachpuff", 255, 218, 185, 255}, {"peru", 205, 133, 63, 255},
        {"powderblue", 176, 224, 230, 255}, {"rosybrown", 188, 143, 143, 255}, {"saddlebrown", 139, 69, 19, 255},
        {"sandybrown", 244, 164, 96, 255}, {"seashell", 255, 245, 238, 255}, {"sienna", 160, 82, 45, 255},
        {"slategrey", 112, 128, 144, 255}, {"thistle", 216, 191, 216, 255},
    };
    for (const auto& c : kNamed) {
        if (ascii_ieq(s, c.name)) {
            out = {c.r, c.g, c.b, c.a};
            return true;
        }
    }
    return false;
}

} // namespace color_detail

inline bool parse_css_color(std::string_view raw, Color& out) {
    return color_detail::parse_css_color_impl(raw, out, nullptr, 0);
}

inline bool parse_css_color_with_current(std::string_view raw, Color current_color, Color& out) {
    return color_detail::parse_css_color_impl(raw, out, &current_color, 0);
}

} // namespace brwsr
