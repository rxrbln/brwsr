// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "core/css_math.h"
#include "core/str.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace brwsr {
namespace {

using Type = CssNumber::Type;
constexpr double kDegrees = 57.29577951308232;

bool usual_length(std::string_view unit, double& value) {
    struct Unit { std::string_view name; double px; };
    static constexpr Unit kUnits[] = {
        {"px", 1.0}, {"em", 16.0}, {"rem", 16.0}, {"vw", 12.8}, {"vh", 7.2}, {"in", 96.0}, {"cm", 96.0 / 2.54}, {"mm", 96.0 / 25.4}, {"q", 96.0 / 101.6}, {"pt", 96.0 / 72.0}, {"pc", 16.0},
        {"ch", 8.9}, {"ex", 8.3}, {"cap", 11.2}, {"ic", 16.0}, {"lh", 18.4}, {"rch", 8.9}, {"rex", 8.3}, {"rcap", 11.2}, {"ric", 16.0}, {"rlh", 18.4},
        {"vi", 12.8}, {"vb", 7.2}, {"vmin", 7.2}, {"vmax", 12.8}, {"cqw", 12.8}, {"cqh", 7.2}, {"cqi", 12.8}, {"cqb", 7.2}, {"cqmin", 7.2}, {"cqmax", 12.8},
    };
    for (const Unit& u : kUnits) {
        const bool of_window = u.name[0] == 'v' && unit.size() == u.name.size() + 1 && (ascii_istarts_with(unit, "s") || ascii_istarts_with(unit, "l") || ascii_istarts_with(unit, "d"));
        if (ascii_ieq(of_window ? unit.substr(1) : unit, u.name)) return value *= u.px, true;
    }
    return false;
}

// The unit of a product is only known when all of it is read: 1deg * 2deg / 1deg is an angle
struct Value {
    double v = 0.0;
    int percent = 0, angle = 0, time = 0, length = 0; // exponents
    double of_size = 0.0; // percentages in a length
    MathExpr ops{};       // replaces the values if it is not a sum of them

    bool is(int p, int a, int t, int l = 0) const { return percent == p && angle == a && time == t && length == l; }
    bool number() const { return is(0, 0, 0); }
    bool same_type(const Value& o) const { return is(o.percent, o.angle, o.time, o.length); }
    bool known() const { return of_size == 0.0 && ops.empty(); }
    void scale(double k) {
        v *= k;
        if (of_size != 0.0) of_size *= k;
        if (!ops.empty()) ops.push_back({MathOp::Kind::Scale, 1, static_cast<float>(k), 0.0f});
    }
    // Makes `ops` hold the value and appends another one
    void append(const Value& o) {
        begin();
        if (o.ops.empty()) ops.push_back({MathOp::Kind::Push, 0, static_cast<float>(o.of_size), static_cast<float>(o.v)});
        else ops.insert(ops.end(), o.ops.begin(), o.ops.end());
    }
    void begin() { if (ops.empty()) ops.push_back({MathOp::Kind::Push, 0, static_cast<float>(of_size), static_cast<float>(v)}); }
};

class Parser {
public:
    Parser(std::string_view s, const CssKeyword* keys, size_t key_count) : _s(s), _keys(keys), _key_count(key_count) {}
    Parser(std::string_view s, const CssLengthUnit& unit) : _s(s), _unit(&unit) {}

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
            if (sign < 0.0) b.scale(-1.0);
            if (out.ops.empty() && b.ops.empty()) {
                out.v += b.v;
                out.of_size += b.of_size;
            } else {
                out.append(b);
                out.ops.push_back({MathOp::Kind::Add, 2, 0.0f, 0.0f});
            }
        }
    }

    bool product(Value& out) {
        if (!atom(out)) return false;
        for (;;) {
            const bool times = next('*');
            if (!times && !next('/')) return true;
            Value b;
            if (!atom(b)) return false;
            if (times && out.known()) std::swap(out, b);
            if (!b.known()) return false;
            const int k = times ? 1 : -1;
            if (times || !out.ops.empty()) out.scale(times ? b.v : 1.0 / b.v);
            else {
                out.v /= b.v;
                if (out.of_size != 0.0) out.of_size /= b.v;
            }
            out.percent += k * b.percent;
            out.angle += k * b.angle;
            out.time += k * b.time;
            out.length += k * b.length;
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
        if (_i < _s.size() && _s[_i] == '%') {
            ++_i;
            if (_unit) out = {0.0, 0, 0, 0, 1, out.v};
            else out.percent = 1;
            return true;
        }
        while (e < _s.size() && is_ascii_alpha(_s[e])) ++e;
        const std::string_view unit = _s.substr(_i, e - _i);
        _i = e;
        if (unit.empty()) return true;
        if (_unit && (*_unit)(unit, out.v)) {
            out.length = 1;
            return true;
        }
        if (ascii_ieq(unit, "s") || ascii_ieq(unit, "ms")) {
            out.time = 1;
            if (unit.size() == 2) out.v *= 0.001;
            return true;
        }
        for (const auto& [name, degrees] : {std::pair<std::string_view, double>{"deg", 1.0}, {"rad", kDegrees}, {"grad", 0.9}, {"turn", 360.0}})
            if (ascii_ieq(unit, name)) {
                out.angle = 1;
                out.v *= degrees;
                return true;
            }
        if (_unit || _depth < 2 || !(g_css_number_units ? g_css_number_units->read(*g_css_number_units, unit, out.v) : usual_length(unit, out.v))) return false;
        out.length = 1;
        return true;
    }

    // Behind the opening bracket
    bool function(std::string_view name, Value& out) {
        auto is = [&](const char* n) { return ascii_ieq(name, n); };
        using Kind = MathOp::Kind;
        Kind step = is("mod") ? Kind::Mod : is("rem") ? Kind::Rem : Kind::Nearest;
        if (is("round")) {
            space();
            for (const auto& [s, kind] : {std::pair<std::string_view, Kind>{"nearest", Kind::Nearest}, {"up", Kind::Up}, {"down", Kind::Down}, {"to-zero", Kind::ToZero}}) {
                size_t e = _i + s.size();
                if (!ascii_istarts_with(_s.substr(_i), s)) continue;
                while (e < _s.size() && is_ascii_space(_s[e])) ++e;
                if (e >= _s.size() || _s[e] != ',') continue;
                step = kind;
                _i = e + 1;
                break;
            }
        }
        std::vector<Value> a;
        bool none[3] = {};
        do {
            if (is("clamp") && a.size() < 3 && (none[a.size()] = word("none"))) a.emplace_back();
            else if (!sum(a.emplace_back())) return false;
        } while (next(','));
        if (!next(')')) return false;
        const size_t n = a.size();
        if (is("clamp")) {
            if (n != 3 || none[1]) return false;
            return (none[2] || extreme(a[1], a[2], Kind::Min)) && (none[0] || extreme(a[1], a[0], Kind::Max)) && (out = std::move(a[1]), true);
        }
        const bool same = std::all_of(a.begin(), a.end(), [&](const Value& x) { return x.same_type(a[0]); });
        const bool known = std::all_of(a.begin(), a.end(), [](const Value& x) { return x.known(); });
        const bool numbers = same && a[0].number();
        out = a[0];
        double& v = out.v;
        if (is("calc")) return n == 1;
        if (is("min") || is("max")) {
            for (size_t k = 1; k < n; ++k) if (!extreme(out, a[k], is("min") ? Kind::Min : Kind::Max)) return false;
            return true;
        }
        const auto later = [&](Kind kind) { // when the size is known
            out.begin();
            for (size_t k = 1; k < n; ++k) out.append(a[k]);
            out.ops.push_back({kind, static_cast<uint32_t>(n), 0.0f, 0.0f});
            return same;
        };
        if (is("abs") || is("sign")) {
            if (n != 1) return false;
            if (!known) later(is("abs") ? Kind::Abs : Kind::Sign);
            else v = is("abs") ? std::fabs(v) : v > 0.0 ? 1.0 : v < 0.0 ? -1.0 : v;
            if (is("sign")) out.percent = out.angle = out.time = out.length = 0;
            return true;
        }
        if (is("mod") || is("rem") || is("round")) {
            if (!same || n > 2 || (n == 1 && (!numbers || !is("round")))) return false;
            if (!known) return n == 2 && later(step);
            v = stepped_value(step, v, n == 2 ? a[1].v : 1.0);
            return true;
        }
        if (is("hypot") && !known) return later(Kind::Hypot);
        if (!known) return false;
        if (is("sin") || is("cos") || is("tan")) {
            if (n != 1 || !(out.number() || out.is(0, 1, 0))) return false;
            const double r = out.angle ? v / kDegrees : v;
            out = {is("sin") ? std::sin(r) : is("cos") ? std::cos(r) : std::tan(r)};
            return true;
        }
        if (is("atan2")) { out = {std::atan2(a[0].v, n == 2 ? a[1].v : 0.0) * kDegrees, 0, 1, 0}; return n == 2 && same; }
        if (is("progress")) { // CSS Values 5, 10.6: a range without a length is jumped over
            if (n != 3 || !same) return false;
            const double length = a[2].v - a[1].v;
            out = {length != 0.0 ? (v - a[1].v) / length : v < a[1].v ? 0.0 : v > a[1].v ? 1.0 : 0.0};
            return true;
        }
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

    bool word(std::string_view w) {
        space();
        if (!ascii_istarts_with(_s.substr(_i), w)) return false;
        _i += w.size();
        return true;
    }

    // The smaller or the larger one of both
    static bool extreme(Value& a, const Value& b, MathOp::Kind kind) {
        if (!a.same_type(b)) return false;
        if (a.known() && b.known()) {
            a.v = std::isnan(a.v) || std::isnan(b.v) ? std::numeric_limits<double>::quiet_NaN() : kind == MathOp::Kind::Min ? std::min(a.v, b.v) : std::max(a.v, b.v);
            return true;
        }
        // One operation takes all arguments of a function
        const bool more = b.ops.empty() && !a.ops.empty() && a.ops.back().kind == kind;
        const uint32_t count = more ? a.ops.back().argc + 1 : 2;
        if (more) a.ops.pop_back();
        a.append(b);
        a.ops.push_back({kind, count, 0.0f, 0.0f});
        return true;
    }

    std::string_view _s;
    const CssKeyword* _keys = nullptr;
    size_t _key_count = 0;
    const CssLengthUnit* _unit = nullptr; // reads a length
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

bool is_math_function(std::string_view s) {
    const size_t open = s.find('(');
    if (open == std::string_view::npos || open < 3 || open > 8 || s.back() != ')') return false;
    const std::string_view name = s.substr(0, open);
    for (const char* f : {"calc", "min", "max", "clamp", "round", "mod", "rem", "abs", "sign", "sin", "cos", "tan", "asin", "acos", "atan", "atan2", "pow", "sqrt", "hypot", "log", "exp", "progress"})
        if (ascii_ieq(name, f)) return true;
    return false;
}

bool parse_css_length(std::string_view s, const CssLengthUnit& unit, CssLength& out) {
    Value v;
    if (!Parser(s, unit).whole(v) || !v.is(0, 0, 0, v.length) || v.length < 0 || v.length > 1) return false;
    out = {v.v, v.of_size, std::move(v.ops), v.length == 0};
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

bool parse_seconds(std::string_view s, double& out) {
    CssNumber n;
    if (!parse_css_number(s, n) || n.type != Type::Time) return false;
    out = n.value;
    return true;
}

} // namespace brwsr
