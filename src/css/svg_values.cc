// Properties of SVG: their names, initial values and the text of their values
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#include "css/svg_values.h"

#include "core/css_math.h"
#include "core/str.h"
#include "css/css.h"
#include "css/style.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <utility>

namespace brwsr {

namespace {

enum class Kind : uint8_t { Keyword, Paint, Color, Alpha, Number, Count, Length, Dashes, Reference, Order, Ratio, Rect, Contain, Cursor, Features, Names, ClipMargin };

struct Property {
    std::string_view name;
    Kind kind;
    bool inherited;
    std::string_view initial;
    std::string_view words = {}; // other keywords than the initial one, each with a space behind it
};

// SVG 2, Filter Effects 1 and Masking 1, and CSS properties whose fields in the style say less than their text; sorted
constexpr Property kProperties[] = {
    {"-webkit-box-align", Kind::Keyword, false, "stretch", "baseline center end start "},
    {"-webkit-box-direction", Kind::Keyword, false, "normal", "reverse "},
    {"-webkit-box-flex", Kind::Number, false, "0"},
    {"-webkit-box-ordinal-group", Kind::Number, false, "1"},
    {"-webkit-box-orient", Kind::Keyword, false, "horizontal", "block-axis inline-axis vertical "},
    {"-webkit-box-pack", Kind::Keyword, false, "start", "center end justify "},
    {"accent-color", Kind::Color, true, "auto"},
    {"alignment-baseline", Kind::Keyword, false, "auto", "baseline before-edge text-before-edge middle central after-edge text-after-edge ideographic alphabetic hanging mathematical "},
    {"appearance", Kind::Keyword, false, "none", "auto base-select button checkbox listbox menulist menulist-button meter progress-bar push-button radio searchfield "
                                                "slider-horizontal square-button textarea textfield "},
    {"aspect-ratio", Kind::Ratio, false, "auto"},
    {"baseline-shift", Kind::Length, false, "0px", "sub super "},
    {"box-decoration-break", Kind::Keyword, false, "slice", "clone "},
    {"break-after", Kind::Keyword, false, "auto", "avoid avoid-column avoid-page column left page recto right verso "},
    {"break-before", Kind::Keyword, false, "auto", "avoid avoid-column avoid-page column left page recto right verso "},
    {"break-inside", Kind::Keyword, false, "auto", "avoid avoid-column avoid-page "},
    {"caret-color", Kind::Color, true, "auto"},
    {"clip", Kind::Rect, false, "auto"},
    {"clip-rule", Kind::Keyword, true, "nonzero", "evenodd "},
    {"color-interpolation", Kind::Keyword, true, "srgb", "auto linearrgb "},
    {"color-interpolation-filters", Kind::Keyword, true, "linearrgb", "auto srgb "},
    {"column-fill", Kind::Keyword, false, "balance", "auto "},
    {"contain", Kind::Contain, false, "none"},
    {"cursor", Kind::Cursor, true, "auto", "alias all-scroll cell col-resize context-menu copy crosshair default e-resize ew-resize grab grabbing help move n-resize ne-resize "
                                           "nesw-resize no-drop none not-allowed ns-resize nw-resize nwse-resize pointer progress row-resize s-resize se-resize sw-resize text "
                                           "vertical-text w-resize wait zoom-in zoom-out "},
    {"display", Kind::Keyword, false, "", "-webkit-box -webkit-inline-box flow-root inline-table table-column-group table-footer-group table-header-group "},
    {"dominant-baseline", Kind::Keyword, true, "auto", "use-script ideographic alphabetic hanging mathematical central middle text-after-edge text-before-edge "},
    {"fill-opacity", Kind::Alpha, true, "1"},
    {"fill-rule", Kind::Keyword, true, "nonzero", "evenodd "},
    {"flood-color", Kind::Color, false, "rgb(0, 0, 0)"},
    {"flood-opacity", Kind::Alpha, false, "1"},
    {"font-feature-settings", Kind::Features, true, "normal"},
    {"image-rendering", Kind::Keyword, true, "auto", "pixelated -webkit-optimize-contrast "},
    {"isolation", Kind::Keyword, false, "auto", "isolate "},
    {"lighting-color", Kind::Color, false, "rgb(255, 255, 255)"},
    {"marker-end", Kind::Reference, true, "none"},
    {"marker-mid", Kind::Reference, true, "none"},
    {"marker-start", Kind::Reference, true, "none"},
    {"mask-type", Kind::Keyword, false, "luminance", "alpha "},
    {"orphans", Kind::Count, true, "2"},
    {"overflow-clip-margin", Kind::ClipMargin, false, "0px"},
    {"paint-order", Kind::Order, true, "normal"},
    {"pointer-events", Kind::Keyword, true, "auto", "all bounding-box fill none painted stroke visible visiblefill visiblepainted visiblestroke "},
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
    {"transform-box", Kind::Keyword, false, "view-box", "border-box content-box fill-box stroke-box "},
    {"vector-effect", Kind::Keyword, false, "none", "non-scaling-stroke "},
    {"visibility", Kind::Keyword, true, "visible", "collapse "},
    {"widows", Kind::Count, true, "2"},
    {"will-change", Kind::Names, false, "auto"},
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
    if (is_math_function(val)) return parse_number(val, out);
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
    CssColor c;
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

std::vector<std::string_view> words_of(std::string_view val) {
    std::vector<std::string_view> out;
    for (size_t i = 0; i < val.size();) {
        while (i < val.size() && is_ascii_space(val[i])) ++i;
        const size_t from = i;
        for (int depth = 0; i < val.size() && (depth > 0 || !is_ascii_space(val[i])); ++i) depth += (val[i] == '(') - (val[i] == ')');
        if (i > from) out.push_back(val.substr(from, i - from));
    }
    return out;
}

// `auto`, a number or two with a slash between them, or both
bool parse_ratio(std::string_view val, std::string& out) {
    std::string spaced;
    int depth = 0;
    for (const char c : val) {
        depth += (c == '(') - (c == ')');
        spaced += c == '/' && depth == 0 ? " / " : std::string(1, c);
    }
    bool automatic = false;
    std::string numbers;
    const auto words = words_of(spaced);
    for (size_t i = 0; i < words.size(); ++i) {
        float a = 0.0f, b = 1.0f;
        if (ascii_ieq(words[i], "auto") && !automatic) {
            automatic = true;
            continue;
        }
        if (!numbers.empty() || !whole_number(words[i], false, a) || a < 0.0f) return false;
        if (i + 1 < words.size() && words[i + 1] == "/") {
            if (i + 2 == words.size() || !whole_number(words[i + 2], false, b) || b < 0.0f) return false;
            i += 2;
        }
        numbers = number_text(a) + " / " + number_text(b);
    }
    out = automatic && !numbers.empty() ? "auto " + numbers : numbers;
    return !out.empty();
}

// rect() of CSS 2, with or without commas
bool parse_rect(std::string_view val, const SvgLengthText& length, std::string& out) {
    if (!ascii_istarts_with(val, "rect(") || val.back() != ')') return false;
    std::string edges(val.substr(5, val.size() - 6));
    std::replace(edges.begin(), edges.end(), ',', ' ');
    const auto words = words_of(edges);
    if (words.size() != 4) return false;
    out = "rect(";
    for (size_t i = 0; i < 4; ++i) {
        std::string one = "auto";
        if (!ascii_ieq(words[i], "auto") && !length(words[i], one)) return false;
        out += (i ? ", " : "") + one;
    }
    out += ")";
    return true;
}

// CSS Overflow 4 3.2: a box and a length, each once; the padding box is not said
bool parse_clip_margin(std::string_view val, const SvgLengthText& length, std::string& out) {
    std::string box, by;
    for (const std::string_view w : words_of(val)) {
        const std::string word = ascii_lower(w);
        if (word == "content-box" || word == "padding-box" || word == "border-box") {
            if (!std::exchange(box, word).empty()) return false;
        } else if (!by.empty() || !length(w, by) || by[0] == '-' || by.find('%') != std::string::npos) {
            return false;
        }
    }
    if (by.empty()) by = "0px";
    out = box.empty() || box == "padding-box" ? by : by == "0px" ? box : box + " " + by;
    return true;
}

bool parse_contain(std::string_view val, std::string& out) {
    static constexpr std::string_view kParts[] = {"size", "inline-size", "layout", "style", "paint"};
    bool on[std::size(kParts)] = {};
    const auto words = words_of(val);
    if (words.size() == 1 && (ascii_ieq(val, "strict") || ascii_ieq(val, "content"))) {
        out = ascii_lower(val);
        return true;
    }
    for (const std::string_view w : words) {
        const auto it = std::find_if(std::begin(kParts), std::end(kParts), [&](std::string_view p) { return ascii_ieq(p, w); });
        if (it == std::end(kParts) || std::exchange(on[it - std::begin(kParts)], true)) return false;
    }
    if (on[0] && on[1]) return false;
    out.clear();
    for (size_t i = 0; i < std::size(kParts); ++i)
        if (on[i]) (out += out.empty() ? "" : " ") += kParts[i];
    if (out == "size layout style paint") out = "strict";
    else if (out == "layout style paint") out = "content";
    return true;
}

// Pictures with the place of their point, and a keyword behind them
bool parse_cursor(std::string_view val, std::string_view known, std::string& out) {
    std::string text;
    while (ascii_istarts_with(val, "url(")) {
        std::string one;
        const size_t n = parse_reference(val, one), comma = val.find(',', n);
        if (n == 0 || comma == std::string_view::npos) return false;
        const auto at = words_of(val.substr(n, comma - n));
        float v = 0.0f;
        if (!at.empty() && at.size() != 2) return false;
        for (const std::string_view w : at) {
            if (!whole_number(w, false, v)) return false;
            one += " " + number_text(v);
        }
        text += one + ", ";
        val = trim_view(val.substr(comma + 1));
    }
    std::string word = ascii_lower(val);
    for (const std::string_view same : {"-webkit-grab", "-webkit-grabbing", "-webkit-zoom-in", "-webkit-zoom-out"})
        if (word == same) word.erase(0, 8);
    if (word != "auto" && !has_word(known, word)) return false;
    out = text + word;
    return true;
}

// Tags of OpenType with their values, in the order of the tags
bool parse_features(std::string_view val, std::string& out) {
    std::vector<std::pair<std::string, std::string>> list;
    for (size_t from = 0; from <= val.size();) {
        const size_t comma = std::min(val.find(',', from), val.size());
        const std::string_view one = trim_view(val.substr(from, comma - from));
        from = comma + 1;
        if (one.size() < 6 || (one[0] != '"' && one[0] != '\'') || one[5] != one[0]) return false;
        const std::string_view value = trim_view(one.substr(6));
        float v = 1.0f;
        if (ascii_ieq(value, "off")) v = 0.0f;
        else if (!value.empty() && !ascii_ieq(value, "on") && !whole_number(value, false, v)) return false;
        const std::string tag(one.substr(1, 4));
        list.erase(std::remove_if(list.begin(), list.end(), [&](const auto& o) { return o.first == tag; }), list.end());
        list.emplace_back(tag, v == 1.0f ? "" : " " + number_text(v));
    }
    std::sort(list.begin(), list.end());
    out.clear();
    for (const auto& [tag, v] : list) out += (out.empty() ? "\"" : ", \"") + tag + "\"" + v;
    return true;
}

// Names with commas between them, as they are written
bool parse_names(std::string_view val, std::string& out) {
    out.clear();
    for (size_t from = 0; from <= val.size();) {
        const size_t comma = std::min(val.find(',', from), val.size());
        const std::string_view one = trim_view(val.substr(from, comma - from));
        from = comma + 1;
        const auto in_name = [](char c) { return is_ascii_alpha(c) || is_ascii_digit(c) || c == '-' || c == '_' || static_cast<unsigned char>(c) >= 0x80; };
        if (one.empty() || !std::all_of(one.begin(), one.end(), in_name)) return false;
        out += (out.empty() ? "" : ", ") + ascii_lower(one);
    }
    return true;
}

} // namespace

void add_text_properties(std::vector<std::string_view>& names) {
    for (const Property& p : kProperties) names.push_back(p.name);
}

static_assert(std::size(kProperties) <= FieldSet::kSize - FieldSet::kTextField);
size_t text_property_count() { return std::size(kProperties); }
std::string_view text_property_name(size_t index) { return kProperties[index].name; }

size_t text_property_index(std::string_view name) {
    const Property* p = find_property(name);
    return p ? static_cast<size_t>(p - kProperties) : std::size(kProperties);
}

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

SvgValuesRef SvgValuesRef::drawn() const {
    static constexpr std::string_view kOfBoxes[] = {
        "-webkit-box-align", "-webkit-box-direction", "-webkit-box-flex", "-webkit-box-ordinal-group", "-webkit-box-orient", "-webkit-box-pack", "accent-color", "appearance",
        "aspect-ratio", "box-decoration-break", "break-after", "break-before", "break-inside", "caret-color", "clip", "column-fill", "contain", "cursor", "display", "isolation",
        "orphans", "overflow-clip-margin", "pointer-events", "visibility", "widows", "will-change"};
    static_assert(std::is_sorted(std::begin(kOfBoxes), std::end(kOfBoxes)));
    const auto of_box = [](const auto& v) { return std::binary_search(std::begin(kOfBoxes), std::end(kOfBoxes), v.first); };
    if (!p || std::none_of(p->list.begin(), p->list.end(), of_box)) return *this;
    auto out = std::make_shared<SvgValues>(*p);
    std::erase_if(out->list, of_box);
    if (out->list.empty()) return {};
    return {std::move(out)};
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
    case Kind::Color:
        if (p->initial == "auto" && ascii_ieq(val, "auto")) {
            out = "auto";
            return true;
        }
        return parse_color_value(val, out);
    case Kind::Alpha:
        if (!whole_number(val, true, v)) return false;
        out = number_text(std::clamp(v, 0.0f, 1.0f));
        return true;
    case Kind::Number:
        if (!whole_number(val, false, v) || v < 0.0f) return false;
        out = number_text(v);
        return true;
    case Kind::Count: {
        const bool math = is_math_function(val);
        if (!whole_number(val, false, v) || (!math && (v < 1.0f || v != std::floor(v) || val.find_first_of(".eE") != std::string_view::npos))) return false;
        out = number_text(math ? std::max(1.0f, std::round(v)) : v);
        return true;
    }
    case Kind::Length:
        if (has_word(p->words, out = ascii_lower(val))) return true;
        if (name == "baseline-shift" && out == "baseline") return length("0", out);
        return length(val, out) && (name != "stroke-width" || out[0] != '-');
    case Kind::Dashes: return parse_dashes(val, length, out);
    case Kind::Reference: return parse_reference(val, out) == val.size();
    case Kind::Order: return parse_order(val, out);
    case Kind::Ratio: return parse_ratio(val, out);
    case Kind::Rect: return parse_rect(val, length, out);
    case Kind::Contain: return parse_contain(val, out);
    case Kind::Cursor: return parse_cursor(val, p->words, out);
    case Kind::Features: return parse_features(val, out);
    case Kind::Names: return parse_names(val, out);
    case Kind::ClipMargin: return parse_clip_margin(val, length, out);
    }
    return false;
}

} // namespace brwsr
