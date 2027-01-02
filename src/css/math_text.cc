// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "css/math_text.h"
#include "core/css_math.h"
#include "core/str.h"
#include "css/css.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

namespace brwsr {
namespace {

// A node of the calculation tree
struct Calc {
    enum class Kind : uint8_t { Value, Sum, Product, Negate, Invert, Function, Other }; // Other: what only an element knows, as size or env()
    Kind kind = Kind::Value;
    double v = 0.0;
    std::string name{}; // the unit of a value, the name of a function, or the text of another one
    std::vector<Calc> of{};

    bool is_value() const { return kind == Kind::Value; }
    bool number() const { return is_value() && name.empty(); }
    bool sum_of_values() const { return kind == Kind::Sum && std::all_of(of.begin(), of.end(), [](const Calc& c) { return c.is_value(); }); }
};
using Kind = Calc::Kind;

// Units that are a fixed part of another one
void to_canonical(double& v, std::string& unit) {
    struct Unit { std::string_view name, as; double by; };
    static constexpr Unit kUnits[] = {
        {"in", "px", 96.0}, {"cm", "px", 96.0 / 2.54}, {"mm", "px", 96.0 / 25.4}, {"q", "px", 96.0 / 101.6}, {"pt", "px", 96.0 / 72.0}, {"pc", "px", 16.0},
        {"rad", "deg", 57.29577951308232}, {"grad", "deg", 0.9}, {"turn", "deg", 360.0}, {"ms", "s", 0.001}, {"khz", "hz", 1000.0},
        {"x", "dppx", 1.0}, {"dpi", "dppx", 1.0 / 96.0}, {"dpcm", "dppx", 2.54 / 96.0},
    };
    for (const Unit& u : kUnits)
        if (unit == u.name) {
            v *= u.by;
            unit = u.as;
            return;
        }
}

bool is_canonical(std::string_view unit) { return unit.empty() || unit == "px" || unit == "deg" || unit == "s" || unit == "hz" || unit == "dppx"; }

std::string value_text(double v, std::string_view unit) {
    const std::string u(unit);
    if (std::isnan(v)) return "NaN" + (u.empty() ? "" : " * 1" + u);
    if (std::isinf(v)) return (v < 0.0 ? "-infinity" : "infinity") + (u.empty() ? "" : " * 1" + u);
    char buf[40];
    std::snprintf(buf, sizeof buf, "%.6g", v == 0.0 ? 0.0 : v);
    return buf + u;
}

Calc negated(Calc c) {
    if (c.is_value()) c.v = -c.v;
    else if (c.kind == Kind::Negate) return Calc(std::move(c.of[0]));
    else if (c.sum_of_values()) for (Calc& one : c.of) one.v = -one.v;
    else {
        Calc out{Kind::Negate};
        out.of.push_back(std::move(c));
        return out;
    }
    return c;
}

// Numbers, percentages, units by name, then all else as it was written
void sort_terms(std::vector<Calc>& terms) {
    const auto rank = [](const Calc& c) { return !c.is_value() ? 3 : c.name.empty() ? 0 : c.name == "%" ? 1 : 2; };
    std::stable_sort(terms.begin(), terms.end(), [&](const Calc& a, const Calc& b) { return rank(a) != rank(b) ? rank(a) < rank(b) : rank(a) == 2 && a.name < b.name; });
}

Calc simple_sum(std::vector<Calc> parts) {
    Calc out{Kind::Sum};
    const auto add = [&](Calc c) {
        const auto same = c.is_value() ? std::find_if(out.of.begin(), out.of.end(), [&](const Calc& o) { return o.is_value() && o.name == c.name; }) : out.of.end();
        if (same != out.of.end()) same->v += c.v;
        else out.of.push_back(std::move(c));
    };
    for (Calc& c : parts) {
        if (c.kind == Kind::Sum) for (Calc& one : c.of) add(std::move(one));
        else add(std::move(c));
    }
    if (out.of.size() == 1) return Calc(std::move(out.of[0]));
    sort_terms(out.of);
    return out;
}

Calc inverted(Calc c) {
    if (c.number()) c.v = 1.0 / c.v;
    else if (c.kind == Kind::Invert) return Calc(std::move(c.of[0]));
    else {
        Calc out{Kind::Invert};
        out.of.push_back(std::move(c));
        return out;
    }
    return c;
}

Calc simple_product(std::vector<Calc> parts) {
    Calc out{Kind::Product};
    double k = 1.0;
    const auto add = [&](Calc c) {
        if (c.number()) { k *= c.v; return; }
        // A unit and the same one below the line are nothing
        const bool below = c.kind == Kind::Invert;
        const Calc& u = below ? c.of[0] : c;
        if (u.is_value())
            for (size_t i = 0; i < out.of.size(); ++i) {
                const Calc& o = out.of[i];
                const Calc& other = o.kind == Kind::Invert ? o.of[0] : o;
                if (below == (o.kind == Kind::Invert) || !other.is_value() || other.name != u.name) continue;
                k *= below ? other.v / u.v : u.v / other.v;
                out.of.erase(out.of.begin() + static_cast<ptrdiff_t>(i));
                return;
            }
        out.of.push_back(std::move(c));
    };
    for (Calc& c : parts) {
        if (c.kind == Kind::Product) for (Calc& one : c.of) add(std::move(one));
        else if (c.kind == Kind::Negate) { k = -k; add(std::move(c.of[0])); }
        else add(std::move(c));
    }
    if (out.of.empty()) return {Kind::Value, k};
    if (out.of.size() == 1) {
        Calc& one = out.of[0];
        if (one.is_value()) one.v *= k;
        else if (one.sum_of_values()) for (Calc& c : one.of) c.v *= k;
        if (k == 1.0 || one.is_value() || one.sum_of_values()) return Calc(std::move(one));
    }
    if (k != 1.0) out.of.push_back({Kind::Value, k});
    sort_terms(out.of);
    return out;
}

// Without the brackets around it
std::string inner_text(const Calc& c);
std::string tree_text(const Calc& c) {
    const bool open = c.kind == Kind::Sum || c.kind == Kind::Product || c.kind == Kind::Negate || c.kind == Kind::Invert || (c.is_value() && !c.name.empty() && !std::isfinite(c.v));
    return open ? "(" + inner_text(c) + ")" : inner_text(c);
}
std::string inner_text(const Calc& c) {
    std::string out;
    switch (c.kind) {
    case Kind::Value: return value_text(c.v, c.name);
    case Kind::Other: return c.name;
    case Kind::Negate: return "-1 * " + tree_text(c.of[0]);
    case Kind::Invert: return "1 / " + tree_text(c.of[0]);
    case Kind::Sum:
        for (const Calc& one : c.of) {
            if (out.empty()) out = tree_text(one);
            else if (one.kind == Kind::Negate) out += " - " + tree_text(one.of[0]);
            else if (one.is_value() && one.v < 0.0) out += " - " + tree_text({Kind::Value, -one.v, one.name});
            else out += " + " + tree_text(one);
        }
        return out;
    case Kind::Product:
        for (const Calc& one : c.of) {
            if (out.empty()) out = tree_text(one);
            else out += one.kind == Kind::Invert ? " / " + tree_text(one.of[0]) : " * " + tree_text(one);
        }
        return out;
    case Kind::Function:
        for (const Calc& one : c.of) out += (out.empty() ? "" : ", ") + inner_text(one);
        return c.name + "(" + out + ")";
    }
    return out;
}

class Reader {
public:
    explicit Reader(std::string_view s) : _s(s) {}

    std::optional<Calc> whole() {
        auto c = atom();
        space();
        return c && _i == _s.size() ? std::move(c) : std::nullopt;
    }

private:
    static constexpr int kMaxDepth = 100; // protects the stack

    void space() { while (_i < _s.size() && is_ascii_space(_s[_i])) ++_i; }
    bool next(char c) {
        const size_t before = _i;
        space();
        const bool found = _i < _s.size() && _s[_i] == c;
        _i = found ? _i + 1 : before;
        return found;
    }

    std::optional<Calc> sum() {
        std::vector<Calc> parts;
        bool minus = false;
        for (;;) {
            auto c = product();
            if (!c) return c;
            parts.push_back(minus ? negated(std::move(*c)) : std::move(*c));
            const size_t before = _i;
            space();
            if (_i == before || _i + 1 >= _s.size() || (_s[_i] != '+' && _s[_i] != '-') || !is_ascii_space(_s[_i + 1])) return simple_sum(std::move(parts));
            minus = _s[_i++] == '-';
        }
    }

    std::optional<Calc> product() {
        std::vector<Calc> parts;
        bool below = false;
        for (;;) {
            auto c = atom();
            if (!c) return c;
            parts.push_back(below ? inverted(std::move(*c)) : std::move(*c));
            below = next('/');
            if (!below && !next('*')) return simple_product(std::move(parts));
        }
    }

    std::optional<Calc> atom() {
        space();
        if (_depth >= kMaxDepth) return std::nullopt;
        ++_depth;
        auto c = read();
        --_depth;
        return c;
    }

    std::optional<Calc> read() {
        if (next('(')) {
            auto c = sum();
            return c && next(')') ? std::move(c) : std::nullopt;
        }
        if (_i >= _s.size()) return std::nullopt;
        float seen = 0.0f;
        if (const size_t len = scan_css_number(_s.substr(_i), seen)) {
            Calc c;
            c.v = std::strtod(std::string(_s.substr(_i, len)).c_str(), nullptr);
            _i += len;
            size_t e = _i;
            if (e < _s.size() && _s[e] == '%') ++e;
            else while (e < _s.size() && is_ascii_alpha(_s[e])) ++e;
            c.name = ascii_lower(_s.substr(_i, e - _i));
            _i = e;
            to_canonical(c.v, c.name);
            return c;
        }
        const size_t from = _i;
        while (_i < _s.size() && (is_ascii_alpha(_s[_i]) || is_ascii_digit(_s[_i]) || _s[_i] == '-' || _s[_i] == '_')) ++_i;
        const std::string name = ascii_lower(_s.substr(from, _i - from));
        if (name.empty()) return std::nullopt;
        if (_i < _s.size() && _s[_i] == '(') return function(name, from);
        constexpr double inf = std::numeric_limits<double>::infinity();
        for (const auto& [word, v] : {std::pair<std::string_view, double>{"pi", 3.14159265358979323846}, {"e", 2.71828182845904523536}, {"infinity", inf}, {"-infinity", -inf}, {"nan", std::numeric_limits<double>::quiet_NaN()}})
            if (name == word) return Calc{Kind::Value, v};
        return Calc{Kind::Other, 0.0, name};
    }

    std::optional<Calc> function(const std::string& name, size_t from) {
        if (!is_math_function(name + "()")) {
            int depth = 0;
            for (; _i < _s.size(); ++_i) {
                depth += _s[_i] == '(' ? 1 : _s[_i] == ')' ? -1 : 0;
                if (depth == 0) return Calc{Kind::Other, 0.0, std::string(_s.substr(from, ++_i - from))};
            }
            return std::nullopt;
        }
        ++_i;
        Calc c{Kind::Function, 0.0, name};
        do {
            auto one = sum();
            if (!one) return one;
            c.of.push_back(std::move(*one));
        } while (next(','));
        if (!next(')')) return std::nullopt;
        if (name == "calc") return c.of.size() == 1 ? std::optional<Calc>(std::move(c.of[0])) : std::nullopt;
        return known(c) ? value_of(c) : std::optional<Calc>(std::move(c));
    }

    // Whether only numbers and absolute units are in it, beside words as `up` and `none`
    static bool known(const Calc& c) {
        return std::all_of(c.of.begin(), c.of.end(), [](const Calc& a) { return a.is_value() ? is_canonical(a.name) : a.kind == Kind::Other && a.name.find('(') == std::string::npos; });
    }

    static std::optional<Calc> value_of(const Calc& c) {
        std::string text = c.name, unit;
        char buf[40];
        for (const Calc& a : c.of) {
            text += &a == &c.of[0] ? "(" : ", ";
            if (!a.is_value()) { text += a.name; continue; }
            if (std::isfinite(a.v)) { std::snprintf(buf, sizeof buf, "%.17g", a.v); text += buf + a.name; }
            else text += "calc(" + value_text(a.v, a.name) + ")";
            unit = a.name;
        }
        text += ')';
        CssNumber n;
        if (parse_css_number(text, n)) {
            if (n.type == CssNumber::Type::Percent) return std::nullopt;
            return Calc{Kind::Value, n.value, n.type == CssNumber::Type::Angle ? "deg" : n.type == CssNumber::Type::Time ? "s" : ""};
        }
        // The other units are like px for the evaluation
        CssLength l;
        if (!parse_css_length(text, [&](std::string_view u, double&) { return u == unit; }, l) || !l.ops.empty()) return std::nullopt;
        return Calc{Kind::Value, l.px, l.number ? "" : unit};
    }

    std::string_view _s;
    size_t _i = 0;
    int _depth = 0;
};

} // namespace

std::string math_function_text(std::string_view s) {
    const auto c = Reader(s).whole();
    if (!c) return {};
    return c->kind == Kind::Function ? inner_text(*c) : "calc(" + inner_text(*c) + ")";
}

} // namespace brwsr
