// Properties of SVG: their names, initial values and the text of their values
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#include "css/svg_values.h"

#include "core/str.h"
#include "css/css.h"
#include "css/style.h"

#include <algorithm>
#include <cstdio>
#include <iterator>

namespace brwsr {

namespace {

enum class Kind : uint8_t { Keyword, Paint, Color, Alpha, Number, Length, Dashes, Reference, Order };

struct Property {
    std::string_view name;
    Kind kind;
    bool inherited;
    std::string_view initial;
    std::string_view words = {}; // other keywords than the initial one, each with a space behind it
};

// SVG 2, Filter Effects 1 and Masking 1; sorted
constexpr Property kProperties[] = {
    {"alignment-baseline", Kind::Keyword, false, "auto", "baseline before-edge text-before-edge middle central after-edge text-after-edge ideographic alphabetic hanging mathematical "},
    {"baseline-shift", Kind::Length, false, "0px", "sub super "},
    {"clip-rule", Kind::Keyword, true, "nonzero", "evenodd "},
    {"color-interpolation", Kind::Keyword, true, "srgb", "auto linearrgb "},
    {"color-interpolation-filters", Kind::Keyword, true, "linearrgb", "auto srgb "},
    {"dominant-baseline", Kind::Keyword, true, "auto", "use-script ideographic alphabetic hanging mathematical central middle text-after-edge text-before-edge "},
    {"fill-opacity", Kind::Alpha, true, "1"},
    {"fill-rule", Kind::Keyword, true, "nonzero", "evenodd "},
    {"flood-color", Kind::Color, false, "rgb(0, 0, 0)"},
    {"flood-opacity", Kind::Alpha, false, "1"},
    {"image-rendering", Kind::Keyword, true, "auto", "pixelated -webkit-optimize-contrast "},
    {"lighting-color", Kind::Color, false, "rgb(255, 255, 255)"},
    {"marker-end", Kind::Reference, true, "none"},
    {"marker-mid", Kind::Reference, true, "none"},
    {"marker-start", Kind::Reference, true, "none"},
    {"mask-type", Kind::Keyword, false, "luminance", "alpha "},
    {"paint-order", Kind::Order, true, "normal"},
    {"shape-rendering", Kind::Keyword, true, "auto", "optimizespeed crispedges geometricprecision "},
    {"stop-color", Kind::Color, false, "rgb(0, 0, 0)"},
    {"stop-opacity", Kind::Alpha, false, "1"},
    {"stroke", Kind::Paint, true, "none"},
    {"stroke-dasharray", Kind::Dashes, true, "none"},
    {"stroke-dashoffset", Kind::Length, true, "0px"},
    {"stroke-linecap", Kind::Keyword, true, "butt", "round square "},
    {"stroke-linejoin", Kind::Keyword, true, "miter", "round bevel "},
    {"stroke-miterlimit", Kind::Number, true, "4"},
    {"stroke-opacity", Kind::Alpha, true, "1"},
    {"stroke-width", Kind::Length, true, "1px"},
    {"text-anchor", Kind::Keyword, true, "start", "middle end "},
    {"text-rendering", Kind::Keyword, true, "auto", "optimizespeed optimizelegibility geometricprecision "},
    {"vector-effect", Kind::Keyword, false, "none", "non-scaling-stroke "},
};

const Property* find_property(std::string_view name) {
    const auto it = std::lower_bound(std::begin(kProperties), std::end(kProperties), name, [](const Property& p, std::string_view n) { return p.name < n; });
    return it != std::end(kProperties) && it->name == name ? it : nullptr;
}

bool has_word(std::string_view words, std::string_view word) {
    while (!words.empty()) {
        const size_t end = words.find(' ');
        if (words.substr(0, end) == word) return true;
        words.remove_prefix(end + 1);
    }
    return false;
}

// A whole number, of CSS or in percent
bool whole_number(std::string_view val, bool percent, float& out) {
    const size_t n = scan_css_number(val, out);
    if (n == 0) return false;
    if (percent && val.substr(n) == "%") out /= 100.0f;
    else if (n != val.size()) return false;
    return true;
}

std::string number_text(float v) {
    char buf[40];
    std::snprintf(buf, sizeof buf, "%.6g", static_cast<double>(v));
    return buf;
}

bool parse_color_value(std::string_view val, std::string& out) {
    Color c;
    if (ascii_ieq(val, "currentcolor")) {
        out = "currentcolor";
        return true;
    }
    if (!parse_css_color_with_current(val, Color::black(), c)) return false;
    out = css_color_text(c);
    return true;
}

// url("...") and the length of its text, 0 if there is none
size_t parse_reference(std::string_view val, std::string& out) {
    if (!ascii_istarts_with(val, "url(")) return 0;
    size_t i = 4;
    while (i < val.size() && is_ascii_space(val[i])) ++i;
    const char quote = i < val.size() && (val[i] == '"' || val[i] == '\'') ? val[i++] : 0;
    const size_t end = quote ? val.find(quote, i) : val.find(')', i);
    const size_t close = end == std::string_view::npos ? end : val.find(')', end);
    if (close == std::string_view::npos) return 0;
    out = "url(\"";
    out += quote ? val.substr(i, end - i) : trim_view(val.substr(i, end - i));
    out += "\")";
    return close + 1;
}

bool parse_paint(std::string_view val, std::string& out) {
    if (ascii_ieq(val, "none") || ascii_ieq(val, "context-fill") || ascii_ieq(val, "context-stroke")) {
        out = ascii_lower(val);
        return true;
    }
    const size_t n = parse_reference(val, out);
    if (n == 0) return parse_color_value(val, out);
    const std::string_view other = trim_view(val.substr(n));
    if (other.empty()) return true;
    std::string text = "none";
    if (!ascii_ieq(other, "none") && !parse_color_value(other, text)) return false;
    out += " " + text;
    return true;
}

bool parse_dashes(std::string_view val, const SvgLengthText& length, std::string& out) {
    out.clear();
    for (size_t i = 0; i < val.size();) {
        size_t end = i;
        for (int depth = 0; end < val.size() && (depth > 0 || (!is_ascii_space(val[end]) && val[end] != ',')); ++end) depth += val[end] == '(' ? 1 : val[end] == ')' ? -1 : 0;
        std::string one;
        if (end == i || !length(val.substr(i, end - i), one) || one[0] == '-') return false;
        out += (out.empty() ? "" : ", ") + one;
        for (i = end; i < val.size() && is_ascii_space(val[i]);) ++i;
        if (i < val.size() && val[i] == ',') {
            while (++i < val.size() && is_ascii_space(val[i])) {}
            if (i == val.size()) return false;
        }
    }
    return !out.empty();
}

// Fill, stroke and markers in any order; what is left out follows in this one
bool parse_order(std::string_view val, std::string& out) {
    std::vector<std::string> parts;
    for (size_t i = 0; i < val.size();) {
        while (i < val.size() && is_ascii_space(val[i])) ++i;
        const size_t from = i;
        while (i < val.size() && !is_ascii_space(val[i])) ++i;
        if (i == from) break;
        parts.push_back(ascii_lower(val.substr(from, i - from)));
        if (!has_word("fill stroke markers ", parts.back()) || std::count(parts.begin(), parts.end(), parts.back()) > 1) return false;
    }
    if (parts.empty()) return false;
    // The shortest text that means the same
    if (parts.size() > 1) {
        const std::string first = parts[0];
        parts.resize(parts[1] == (first == "fill" ? "stroke" : "fill") ? 1 : 2);
    }
    out.clear();
    for (const std::string& p : parts) out += (out.empty() ? "" : " ") + p;
    return true;
}

} // namespace

bool is_svg_property(std::string_view name) { return find_property(name) != nullptr; }

std::string_view svg_initial_value(std::string_view name) {
    const Property* p = find_property(name);
    return p ? p->initial : std::string_view{};
}

void SvgValuesRef::set(std::string_view name, const std::string* value) {
    const Property* prop = find_property(name);
    if (!prop && name == "fill") name = "fill"; // url() only, colors have a field
    else if (!prop) return;
    else name = prop->name;
    if (!value && !find(name)) return;
    auto out = p ? std::make_shared<SvgValues>(*p) : std::make_shared<SvgValues>();
    auto it = std::find_if(out->list.begin(), out->list.end(), [&](const auto& v) { return v.first == name; });
    if (!value) out->list.erase(it);
    else if (it != out->list.end()) it->second = *value;
    else out->list.emplace_back(name, *value);
    out->own |= value && prop && !prop->inherited;
    p = out->list.empty() ? nullptr : std::move(out);
}

SvgValuesRef SvgValuesRef::inherited() const {
    if (!p || !p->own) return *this;
    auto out = std::make_shared<SvgValues>();
    for (const auto& v : p->list)
        if (const Property* prop = find_property(v.first); !prop || prop->inherited) out->list.push_back(v);
    return {out->list.empty() ? nullptr : std::move(out)};
}

bool parse_svg_value(std::string_view name, std::string_view val, const SvgLengthText& length, std::string& out) {
    val = trim_view(val);
    const Property* p = find_property(name);
    if (!p || val.empty()) return false;
    if (ascii_ieq(val, p->initial)) {
        out = p->initial;
        return true;
    }
    float v = 0.0f;
    switch (p->kind) {
    case Kind::Keyword:
        out = ascii_lower(val);
        return has_word(p->words, out);
    case Kind::Paint: return parse_paint(val, out);
    case Kind::Color: return parse_color_value(val, out);
    case Kind::Alpha:
        if (!whole_number(val, true, v)) return false;
        out = number_text(std::clamp(v, 0.0f, 1.0f));
        return true;
    case Kind::Number:
        if (!whole_number(val, false, v) || v < 0.0f) return false;
        out = number_text(v);
        return true;
    case Kind::Length:
        if (has_word(p->words, out = ascii_lower(val))) return true;
        if (name == "baseline-shift" && out == "baseline") return length("0", out);
        return length(val, out) && (name != "stroke-width" || out[0] != '-');
    case Kind::Dashes: return parse_dashes(val, length, out);
    case Kind::Reference: return parse_reference(val, out) == val.size();
    case Kind::Order: return parse_order(val, out);
    }
    return false;
}

} // namespace brwsr
