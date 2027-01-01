// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "core/css_math.h"
#include "core/str.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>
#include <vector>

namespace brwsr {
namespace {

using Type = CssNumber::Type;
constexpr double kDegrees = 57.29577951308232;

// The unit of a product is only known when all of it is read: 1deg * 2deg / 1deg is an angle
struct Value {
    double v = 0.0;
    int percent = 0, angle = 0, time = 0; // exponents
    bool is(int p, int a, int t) const { return percent == p && angle == a && time == t; }
    bool number() const { return is(0, 0, 0); }
    bool same_type(const Value& o) const { return is(o.percent, o.angle, o.time); }
};

class Parser {
public:
    Parser(std::string_view s, const CssKeyword* keys, size_t key_count) : _s(s), _keys(keys), _key_count(key_count) {}

    // A plain value or one function, with nothing behind it
    bool whole(Value& out) {
        space();
        const bool ok = _i < _s.size() && _s[_i] != '(' && atom(out);
        space();
        return ok && _i == _s.size();
    }

private:
    static constexpr int kMaxDepth = 100; // as for lengths, protects the stack

    void space() { while (_i < _s.size() && is_ascii_space(_s[_i])) ++_i; }
    bool next(char c) {
        const size_t before = _i;
        space();
        const bool found = _i < _s.size() && _s[_i] == c;
        _i = found ? _i + 1 : before; // the space counts in front of + and -
        return found;
    }

    bool sum(Value& out) {
        if (!product(out)) return false;
        for (;;) {
            const size_t before = _i;
            space();
            // + and - stand between spaces, else they are the sign of a number
            if (_i == before || _i + 1 >= _s.size() || (_s[_i] != '+' && _s[_i] != '-') || !is_ascii_space(_s[_i + 1])) return true;
            const double sign = _s[_i++] == '+' ? 1.0 : -1.0;
            Value b;
            if (!product(b) || !out.same_type(b)) return false;
            out.v += sign * b.v;
        }
    }

    bool product(Value& out) {
        if (!atom(out)) return false;
        for (;;) {
            const bool times = next('*');
            if (!times && !next('/')) return true;
            Value b;
            if (!atom(b)) return false;
            const int k = times ? 1 : -1;
            out.v = times ? out.v * b.v : out.v / b.v;
            out.percent += k * b.percent;
            out.angle += k * b.angle;
            out.time += k * b.time;
        }
    }

    bool atom(Value& out) {
        space();
        if (_depth >= kMaxDepth) return false;
        ++_depth;
        const bool ok = read(out);
        --_depth;
        return ok;
    }

    bool read(Value& out) {
        if (next('(')) return sum(out) && next(')');
        size_t e = _i;
        while (e < _s.size() && (is_ascii_alpha(_s[e]) || is_ascii_digit(_s[e]) || _s[e] == '-')) ++e;
        const std::string_view name = _s.substr(_i, e - _i);
        if (!name.empty() && is_ascii_alpha(name[0])) {
            _i = e;
            return next('(') ? function(name, out) : constant(name, out);
        }
        return constant(name, out) || dimension(out);
    }

    bool constant(std::string_view name, Value& out) {
        const bool negative = !name.empty() && name[0] == '-';
        const std::string_view n = name.substr(negative ? 1 : 0);
        out = {};
        for (size_t i = 0; i < _key_count; ++i) if (ascii_ieq(name, _keys[i].name)) { out.v = _keys[i].value; return true; }
        if (_depth < 2) return false; // only inside of a function
        if (ascii_ieq(n, "infinity")) out.v = negative ? -std::numeric_limits<double>::infinity() : std::numeric_limits<double>::infinity();
        else if (ascii_ieq(name, "pi")) out.v = 3.14159265358979323846;
        else if (ascii_ieq(name, "e")) out.v = 2.71828182845904523536;
        else if (ascii_ieq(name, "nan")) out.v = std::numeric_limits<double>::quiet_NaN();
        else return false;
        if (negative) _i += name.size();
        return true;
    }

    bool dimension(Value& out) {
        size_t e = _i;
        auto digits = [&] { const size_t from = e; while (e < _s.size() && is_ascii_digit(_s[e])) ++e; return e > from; };
        if (e < _s.size() && (_s[e] == '+' || _s[e] == '-')) ++e;
        bool any = digits();
        if (e + 1 < _s.size() && _s[e] == '.' && is_ascii_digit(_s[e + 1])) { ++e; any = digits(); }
        if (!any) return false;
        if (e < _s.size() && (_s[e] == 'e' || _s[e] == 'E')) {
            const size_t back = e++;
            if (e < _s.size() && (_s[e] == '+' || _s[e] == '-')) ++e;
            if (!digits()) e = back;
        }
        out = {};
        out.v = std::strtod(std::string(_s.substr(_i, e - _i)).c_str(), nullptr);
        _i = e;
        if (_i < _s.size() && _s[_i] == '%') { ++_i; out.percent = 1; return true; }
        while (e < _s.size() && is_ascii_alpha(_s[e])) ++e;
        const std::string_view unit = _s.substr(_i, e - _i);
        _i = e;
        if (unit.empty()) return true;
        if (ascii_ieq(unit, "s") || ascii_ieq(unit, "ms")) {
            out.time = 1;
            if (unit.size() == 2) out.v *= 0.001;
            return true;
        }
        out.angle = 1;
        if (ascii_ieq(unit, "deg")) return true;
        if (ascii_ieq(unit, "rad")) out.v *= kDegrees;
        else if (ascii_ieq(unit, "grad")) out.v *= 0.9;
        else if (ascii_ieq(unit, "turn")) out.v *= 360.0;
        else return false;
        return true;
    }

    // Behind the opening bracket
    bool function(std::string_view name, Value& out) {
        auto is = [&](const char* n) { return ascii_ieq(name, n); };
        std::string_view strategy = "nearest";
        if (is("round")) {
            space();
            for (const std::string_view s : {"nearest", "up", "down", "to-zero"}) {
                size_t e = _i + s.size();
                if (!ascii_istarts_with(_s.substr(_i), s)) continue;
                while (e < _s.size() && is_ascii_space(_s[e])) ++e;
                if (e >= _s.size() || _s[e] != ',') continue;
                strategy = s;
                _i = e + 1;
                break;
            }
        }
        std::vector<Value> a;
        do {
            if (!sum(a.emplace_back())) return false;
        } while (next(','));
        if (!next(')')) return false;
        const size_t n = a.size();
        const bool same = std::all_of(a.begin(), a.end(), [&](const Value& x) { return x.same_type(a[0]); });
        const bool numbers = same && a[0].number();
        out = a[0];
        double& v = out.v;
        if (is("calc")) return n == 1;
        if (is("min") || is("max")) {
            for (const Value& x : a) v = std::isnan(v) || std::isnan(x.v) ? std::numeric_limits<double>::quiet_NaN() : is("min") ? std::min(v, x.v) : std::max(v, x.v);
            return same;
        }
        if (is("clamp")) {
            if (n != 3 || !same) return false;
            v = std::max(a[0].v, std::min(a[1].v, a[2].v));
            return true;
        }
        if (is("abs")) { v = std::fabs(v); return n == 1; }
        if (is("sign")) { out = {v > 0.0 ? 1.0 : v < 0.0 ? -1.0 : v}; return n == 1; }
        if (is("mod") || is("rem")) {
            if (n != 2 || !same) return false;
            const double b = a[1].v;
            v = std::fmod(v, b);
            if (is("mod") && v != 0.0 && (v < 0.0) != (b < 0.0)) v = std::isinf(b) ? std::numeric_limits<double>::quiet_NaN() : v + b;
            return true;
        }
        if (is("round")) {
            if (n > 2 || !same || (n == 1 && !numbers)) return false;
            const double b = n == 2 ? std::fabs(a[1].v) : 1.0;
            if (std::isinf(b) && std::isfinite(v)) {
                v = strategy == "up" && v > 0.0 ? b : strategy == "down" && v < 0.0 ? -b : std::copysign(0.0, v);
                return true;
            }
            const double q = v / b;
            v = b * (strategy == "up" ? std::ceil(q) : strategy == "down" ? std::floor(q) : strategy == "to-zero" ? std::trunc(q) : std::floor(q + 0.5));
            return true;
        }
        if (is("sin") || is("cos") || is("tan")) {
            if (n != 1 || !(out.number() || out.is(0, 1, 0))) return false;
            const double r = out.angle ? v / kDegrees : v;
            out = {is("sin") ? std::sin(r) : is("cos") ? std::cos(r) : std::tan(r)};
            return true;
        }
        if (is("atan2")) { out = {std::atan2(a[0].v, n == 2 ? a[1].v : 0.0) * kDegrees, 0, 1, 0}; return n == 2 && same; }
        if (is("hypot")) {
            v = 0.0;
            for (const Value& x : a) v = std::hypot(v, x.v);
            return same;
        }
        if (!numbers) return false;
        if (is("asin") || is("acos") || is("atan")) {
            out = {(is("asin") ? std::asin(v) : is("acos") ? std::acos(v) : std::atan(v)) * kDegrees, 0, 1, 0};
            return n == 1;
        }
        if (is("pow")) { if (n == 2) v = std::pow(v, a[1].v); return n == 2; }
        if (is("log")) { v = n == 2 ? std::log(v) / std::log(a[1].v) : std::log(v); return n <= 2; }
        if (is("sqrt")) v = std::sqrt(v);
        else if (is("exp")) v = std::exp(v);
        else return false;
        return n == 1;
    }

    std::string_view _s;
    const CssKeyword* _keys;
    size_t _key_count;
    size_t _i = 0;
    int _depth = 0;
};

} // namespace

bool parse_css_number(std::string_view s, CssNumber& out, const CssKeyword* keys, size_t key_count) {
    Value v;
    if (!Parser(s, keys, key_count).whole(v)) return false;
    if (v.number()) out.type = Type::Number;
    else if (v.is(1, 0, 0)) out.type = Type::Percent;
    else if (v.is(0, 1, 0)) out.type = Type::Angle;
    else if (v.is(0, 0, 1)) out.type = Type::Time;
    else return false;
    // CSS Values 4, 10.12: NaN is 0 at the end, infinity the largest value
    constexpr double most = std::numeric_limits<float>::max();
    out.value = std::isnan(v.v) ? 0.0 : std::clamp(v.v, -most, most);
    return true;
}

bool parse_number(std::string_view s, float& out) {
    CssNumber n;
    if (!parse_css_number(s, n) || n.type != Type::Number) return false;
    out = static_cast<float>(n.value);
    return true;
}

bool parse_number_or_percent(std::string_view s, float& out) {
    CssNumber n;
    if (!parse_css_number(s, n) || (n.type != Type::Number && n.type != Type::Percent)) return false;
    out = static_cast<float>(n.type == Type::Percent ? n.value * 0.01 : n.value);
    return true;
}

bool parse_degrees(std::string_view s, float& out, bool unitless) {
    CssNumber n;
    if (!parse_css_number(s, n) || (n.type != Type::Number && n.type != Type::Angle)) return false;
    if (n.type == Type::Number && !unitless && (n.value != 0.0 || s.find('(') != std::string_view::npos)) return false;
    out = static_cast<float>(n.value);
    return true;
}

bool parse_seconds(std::string_view s, float& out) {
    CssNumber n;
    if (!parse_css_number(s, n) || n.type != Type::Time) return false;
    out = static_cast<float>(n.value);
    return true;
}

} // namespace brwsr
