// Text of CSS declarations for scripts: element.style, cssText (CSSOM 6.7.2)
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "core/css_math.h"
#include "core/str.h"
#include "css/animation.h"
#include "css/css.h"
#include "css/declaration_text.h"
#include "css/grammar.h"
#include "css/math_text.h"
#include "css/shorthands.h"
#include "css/style.h"

#include <algorithm>
#include <cstdio>

namespace brwsr {

namespace {

bool is_name_char(char c) { return is_ascii_alpha(c) || is_ascii_digit(c) || c == '-' || c == '_' || static_cast<unsigned char>(c) >= 0x80; }

// Names in these values are those of the page and keep their case
bool has_own_names(PropId id) {
    using P = PropId;
    switch (id) {
    case P::Unknown: case P::Custom: case P::SvgStyle: case P::Font: case P::FontFamily: case P::Animation: case P::AnimationName: case P::Content:
    case P::CounterReset: case P::CounterIncrement: case P::CounterSet: case P::ContainerName: case P::ContainerShorthand: case P::ListStyle: case P::ListStyleType:
    case P::Grid: case P::GridTemplate: case P::GridTemplateAreas: case P::GridTemplateColumns: case P::GridTemplateRows: case P::GridArea:
    case P::GridRow: case P::GridRowStart: case P::GridRowEnd: case P::GridColumn: case P::GridColumnStart: case P::GridColumnEnd:
        return true;
    default: return false;
    }
}

std::string number_text(float v) {
    char buf[40];
    std::snprintf(buf, sizeof buf, "%.6g", v == 0.0f ? 0.0 : static_cast<double>(v));
    return buf;
}

std::string number_text(std::string_view text, float v, bool whole) {
    // Whole numbers have all their digits, as z-index: 2147483647
    if (whole && text.find_first_of(".eE") == std::string_view::npos) {
        const bool negative = text[0] == '-';
        text.remove_prefix(std::min(text.size(), text.find_first_not_of("+-0")));
        return text.empty() ? "0" : (negative ? "-" : "") + std::string(text);
    }
    return number_text(v);
}

// The end of the string, url() or function that begins at i
size_t skip_block(std::string_view s, size_t i) {
    int depth = 0;
    char quote = 0;
    for (; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '\\') ++i;
        else if (quote) {
            if (c == quote && (quote = 0, depth == 0)) return i + 1;
        } else if (c == '"' || c == '\'') quote = c;
        else if (c == '(') ++depth;
        else if (c == ')' && --depth <= 0) return i + 1;
    }
    return s.size();
}

void append_string(std::string& out, std::string_view s, bool escapes) {
    out += '"';
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && escapes && i + 1 < s.size()) {
            if (s[i + 1] != '\'') out += s[i];
            ++i;
        } else if (s[i] == '"') {
            out += '\\';
        }
        out += s[i];
    }
    out += '"';
}

// A longhand in a block. With var() its value is not known yet, `value` is that of the whole shorthand `from` then
struct Item {
    std::string property, value;
    bool important = false;
    const Shorthand* from = nullptr;
    bool operator==(const Item&) const = default;
};

bool has(const Shorthand& s, std::string_view longhand) { return std::find(s.longhands.begin(), s.longhands.end(), longhand) != s.longhands.end(); }

// What the properties of one side have in common, as margin of margin-top and margin-block-start, whose order counts
std::string side_group(std::string_view prop, bool& logical) {
    if (prop.starts_with("--")) return {};
    logical = false;
    bool physical = false;
    std::string out;
    for (size_t i = 0; i < prop.size();) {
        const size_t end = std::min(prop.find('-', i), prop.size());
        const std::string_view part = prop.substr(i, end - i);
        i = end + 1;
        if (part == "top" || part == "right" || part == "bottom" || part == "left") physical = true;
        else if (part == "block" || part == "inline" || part == "start" || part == "end") logical = true;
        else (out += part) += '-';
    }
    if (physical || logical) return out.empty() ? "inset-" : out;
    for (std::string_view size : {"width-", "height-"})
        if (out == size || out == "min-" + std::string(size) || out == "max-" + std::string(size)) return out.substr(0, out.size() - size.size()) + "size-";
    return {};
}

// Declarations that a shorthand resets without being able to name them
bool resets_too(std::string_view prop, std::string_view other) {
    if (prop == "all") return !other.starts_with("--") && other != "direction" && other != "unicode-bidi" && other != "all";
    return (prop == "font" || prop == "font-variant") && other.starts_with("font-variant-");
}

std::vector<Item> expand(std::string_view prop, std::string_view value, bool important, StyleText kind) {
    const Shorthand* s = find_shorthand(prop);
    if (!s) return {{std::string(prop), kind == StyleText::Plain ? std::string(value) : css_value_text(prop, value), important}};
    std::vector<Item> out;
    std::string text = kind == StyleText::Plain ? std::string(value) : css_value_text(prop, value);
    std::vector<std::string> values;
    if (contains_var(value) || !expand_shorthand(*s, text, values)) { // as a font of the system
        for (std::string_view one : s->longhands) out.push_back({std::string(one), text, important, s});
        return out;
    }
    for (size_t i = 0; i < values.size(); ++i) out.push_back({std::string(s->longhands[i]), std::move(values[i]), important});
    return out;
}

void drop_reset(std::vector<Item>& items, std::string_view prop, bool important) {
    if (prop != "all" && prop != "font" && prop != "font-variant") return;
    std::erase_if(items, [&](const Item& item) { return (!item.important || important) && resets_too(prop, item.property); });
}

bool is_valid(const Declaration& d, StyleText kind) { return kind == StyleText::Plain || is_valid_declaration(d.property, d.value, kind == StyleText::Quirks); }

// The valid declarations whose property `counts`, each longhand once
template <class F> std::vector<Item> read_block(std::string_view style, StyleText kind, F&& counts) {
    std::vector<Item> items;
    for (const Declaration& d : parse_inline_style(style)) {
        if (!counts(d.property) || !is_valid(d, kind)) continue;
        std::vector<Item> added = expand(d.property, d.value, d.important, kind);
        drop_reset(items, d.property, d.important);
        for (Item& item : added) {
            const auto old = std::find_if(items.begin(), items.end(), [&](const Item& o) { return o.property == item.property; });
            if (old != items.end()) {
                if (old->important && !item.important) continue;
                items.erase(old);
            }
            items.push_back(std::move(item));
        }
    }
    return items;
}
std::vector<Item> read_block(std::string_view style, StyleText kind) { return read_block(style, kind, [](std::string_view) { return true; }); }

// The value that these longhands give a shorthand, empty if they do not
std::string value_of(const Shorthand& s, const std::vector<const Item*>& items) {
    const Item& first = *items.front();
    std::vector<std::string_view> values;
    for (const Item* item : items) {
        if (item->important != first.important || item->from != first.from || (first.from && item->value != first.value)) return {};
        values.push_back(item->value);
    }
    if (first.from) return first.from == &s ? first.value : std::string();
    std::string text = shorthand_text(s, values);
    return is_valid_declaration(s.name, text, false) ? text : std::string();
}

// Those of the longhands of `s`, empty if one is missing
std::vector<const Item*> longhands_in(const std::vector<Item>& items, const Shorthand& s) {
    std::vector<const Item*> out;
    for (std::string_view longhand : s.longhands) {
        const auto it = std::find_if(items.begin(), items.end(), [&](const Item& item) { return item.property == longhand; });
        if (it == items.end()) return {};
        out.push_back(&*it);
    }
    return out;
}

// Whether declarations between the longhands set the same sides in the other way, so that their order has to stay
bool is_mixed(const Shorthand& s, const std::vector<const Item*>& of) {
    const auto [first, last] = std::minmax_element(of.begin(), of.end());
    for (const Item* item = *first; item < *last; ++item) {
        bool logical = false, other = false;
        if (has(s, item->property)) continue;
        const std::string group = side_group(item->property, logical);
        if (!group.empty() && std::any_of(of.begin(), of.end(), [&](const Item* one) { return side_group(one->property, other) == group && other != logical; })) return true;
    }
    return false;
}

// CSSOM 6.7.2: serialize a CSS declaration block
std::string block_text(const std::vector<Item>& items) {
    std::string out;
    std::vector<bool> done(items.size());
    const auto add = [&](std::string_view prop, std::string_view value, bool important) {
        if (!out.empty()) out += ' ';
        ((out += prop) += ": ") += value;
        out += important ? " !important;" : ";";
    };
    const auto add_unknown = [&](const Shorthand& from, size_t i) {
        add(from.name, items[i].value, items[i].important);
        for (size_t k = i; k < items.size(); ++k) if (items[k].from == &from && items[k].value == items[i].value) done[k] = true;
    };
    for (size_t i = 0; i < items.size(); ++i) {
        if (done[i]) continue;
        if (items[i].from) { add_unknown(*items[i].from, i); continue; }
        // A shorthand with var() comes before what replaces a part of it
        for (size_t k = i + 1; k < items.size(); ++k) if (!done[k] && items[k].from && has(*items[k].from, items[i].property)) add_unknown(*items[k].from, k);
        for (const Shorthand* s : shorthands_of(items[i].property)) {
            const std::vector<const Item*> of = longhands_in(items, *s);
            if (of.empty() || std::any_of(of.begin(), of.end(), [&](const Item* one) { return done[static_cast<size_t>(one - items.data())]; }) || is_mixed(*s, of)) continue;
            const std::string value = value_of(*s, of);
            if (value.empty()) continue;
            add(s->name, value, items[i].important);
            for (const Item* one : of) done[static_cast<size_t>(one - items.data())] = true;
            break;
        }
        if (!done[i]) add(items[i].property, items[i].value, items[i].important);
    }
    return out;
}

// Functions by their names, with the unit of a plain 0 in them; that of rotate3d() is for the last one only
struct FunctionText { std::string_view name, unit{}; size_t from = 0; };
constexpr FunctionText kFunctions[] = {
    {"translate", "px"}, {"translateX", "px"}, {"translateY", "px"}, {"translateZ", "px"}, {"translate3d", "px"}, {"perspective", "px"}, {"blur", "px"}, {"drop-shadow", "px"},
    {"rotate", "deg"}, {"rotateX", "deg"}, {"rotateY", "deg"}, {"rotateZ", "deg"}, {"rotate3d", "deg", 3}, {"skew", "deg"}, {"skewX", "deg"}, {"skewY", "deg"}, {"hue-rotate", "deg"},
    {"scale"}, {"scaleX"}, {"scaleY"}, {"scaleZ"}, {"scale3d"}, {"matrix"}, {"matrix3d"},
    {"inset", "px"}, {"xywh", "px"}, {"rect", "px"}, {"circle", "px"}, {"ellipse", "px"}, {"polygon", "px"}, {"minmax", "px"}, {"fit-content", "px"},
    {"linear-gradient", "px"}, {"repeating-linear-gradient", "px"}, {"radial-gradient", "px"}, {"repeating-radial-gradient", "px"}, {"conic-gradient", "deg"}, {"repeating-conic-gradient", "deg"},
};

// Whether a plain 0 outside of functions is a length, beside the properties that take no numbers
bool zero_is_length(PropId id) {
    using P = PropId;
    switch (id) {
    case P::BoxShadow: case P::TextShadow: case P::Translate: case P::Perspective: case P::PerspectiveOrigin: case P::FlexBasis:
    case P::GridTemplateColumns: case P::GridTemplateRows: case P::GridAutoColumns: case P::GridAutoRows: return true;
    default: return false;
    }
}

// CSS Color 4, 15: percentages and calculations in lab(), oklch(), color() and the like are numbers, angles are in degrees
std::string color_function_text(std::string_view name, std::string_view args) {
    struct Space { std::string_view name; double per_cent[3]; double light; };
    static constexpr Space kSpaces[] = {{"color", {0.01, 0.01, 0.01}, 0.0}, {"lab", {1.0, 1.25, 1.25}, 100.0}, {"lch", {1.0, 1.5, 0.0}, 100.0}, {"oklab", {0.01, 0.004, 0.004}, 1.0}, {"oklch", {0.01, 0.004, 0.0}, 1.0}};
    const auto* const space = std::find_if(std::begin(kSpaces), std::end(kSpaces), [&](const Space& s) { return ascii_ieq(s.name, name); });
    if (space == std::end(kSpaces)) return {};
    const auto halves = split_items(args, '/');
    if (halves.empty() || halves.size() > 2) return {};
    std::vector<std::string_view> words = split_items(halves[0], ' ');
    std::string out = std::string(space->name) + '(';
    if (space->name == "color" && !words.empty()) {
        out += ascii_lower(words[0]) + ' ';
        words.erase(words.begin());
    }
    if (words.size() != 3) return {};
    const auto number = [](std::string_view w, double per_cent, bool hue, double& v) {
        CssNumber n;
        if (!parse_css_number(w, n) || n.type == CssNumber::Type::Time || (n.type == CssNumber::Type::Angle && !hue) || (n.type == CssNumber::Type::Percent && hue)) return false;
        v = n.type == CssNumber::Type::Percent ? n.value * per_cent : n.value;
        return true;
    };
    for (size_t i = 0; i < 3; ++i) {
        double v = 0.0;
        if (i) out += ' ';
        if (ascii_ieq(words[i], "none")) out += "none";
        else if (!number(words[i], space->per_cent[i], i == 2 && space->per_cent[2] == 0.0, v)) return {};
        else out += number_text(static_cast<float>(i == 0 && space->light > 0.0 ? std::clamp(v, 0.0, space->light) : i == 1 && space->per_cent[2] == 0.0 ? std::max(v, 0.0) : v));
    }
    if (double alpha = 0.0; halves.size() == 2) {
        if (ascii_ieq(halves[1], "none")) out += " / none";
        else if (!number(halves[1], 0.01, false, alpha)) return {};
        else if (alpha < 1.0) out += " / " + number_text(static_cast<float>(std::max(alpha, 0.0)));
    }
    return out + ')';
}

// A shadow has its color first and `inset` last
std::string shadow_text(std::string_view shadow) {
    std::string color, lengths, inset;
    for (std::string_view w : split_items(shadow, ' ')) {
        if (w == "inset") inset = " inset";
        else if (is_ascii_digit(w[0]) || w[0] == '-' || w[0] == '.' || is_math_function(w)) lengths += ' ' + std::string(w);
        else color = ' ' + std::string(w);
    }
    return (color + lengths + inset).substr(1);
}

// What a value says twice or by default is left out of its text, or added where the standard has it
std::string shortest_text(PropId id, std::string_view prop, std::string text) {
    const size_t space = text.find(' ');
    const std::string_view first = std::string_view(text).substr(0, space), rest = space == std::string::npos ? std::string_view() : std::string_view(text).substr(space + 1);
    if (prop.starts_with("font-variant") && space != std::string::npos) return words_in_grammar_order(prop, text);
    if (id == PropId::BorderSpacing) return first == rest ? std::string(first) : text;
    if (id == PropId::AspectRatio) {
        if (const size_t at = text.starts_with("auto ") ? 5 : 0; text != "auto" && is_ascii_digit(text[at]) && text.find('/') == std::string::npos) text.insert(std::min(text.find(' ', at), text.size()), " / 1");
        return text;
    }
    if (first == "first" && rest == "baseline" && id != PropId::Unknown && id != PropId::Custom) return std::string(rest);
    if (const bool inner = id == PropId::Filter || id == PropId::BackdropFilter; inner || ((id == PropId::BoxShadow || id == PropId::TextShadow) && space != std::string::npos)) {
        std::string out;
        for (std::string_view one : split_items(text, inner ? ' ' : ',')) {
            if (!out.empty()) out += inner ? " " : ", ";
            if (!inner) out += shadow_text(one);
            else if (one.starts_with("drop-shadow(")) out += "drop-shadow(" + shadow_text(one.substr(12, one.size() - 13)) + ')';
            else out += one;
        }
        return out;
    }
    if (space != std::string::npos && (id == PropId::Translate || id == PropId::Scale)) { // CSS Transforms 2, 5
        const bool scale = id == PropId::Scale;
        const auto w = split_items(text, ' ');
        if (w.size() > 3) return text;
        if (w.size() == 3 && w[2] != (scale ? "1" : "0px")) return text;
        return w[1] == (scale ? w[0] : std::string_view("0px")) ? std::string(w[0]) : std::string(w[0]) + ' ' + std::string(w[1]);
    }
    if (id == PropId::Rotate && space != std::string::npos) {
        auto w = split_items(text, ' ');
        if (w.size() == 4 || w.size() == 2) {
            if (!(is_ascii_digit(w.back()[0]) || w.back()[0] == '-' || w.back()[0] == '.' || is_math_function(w.back()))) std::rotate(w.begin(), w.begin() + 1, w.end());
            const std::string_view axis = w.size() == 2 ? w[0] : w[0] == "1" && w[1] == "0" && w[2] == "0" ? "x" : w[0] == "0" && w[1] == "1" && w[2] == "0" ? "y" : w[0] == "0" && w[1] == "0" && w[2] == "1" ? "z" : "";
            if (axis == "z") return std::string(w.back());
            if (!axis.empty()) return std::string(axis) + ' ' + std::string(w.back());
            return std::string(w[0]) + ' ' + std::string(w[1]) + ' ' + std::string(w[2]) + ' ' + std::string(w[3]);
        }
    }
    if (id == PropId::PerspectiveOrigin || id == PropId::TransformOrigin) {
        auto w = split_items(text, ' ');
        if (w.empty() || w.size() > 3 || is_css_wide(text)) return text;
        const auto is_y = [](std::string_view one) { return one == "top" || one == "bottom"; };
        if (w.size() == 1) w.insert(is_y(w[0]) ? w.begin() : w.end(), "center");
        else if (is_y(w[0]) || w[1] == "left" || w[1] == "right") std::swap(w[0], w[1]);
        return std::string(w[0]) + ' ' + std::string(w[1]) + (w.size() == 3 ? ' ' + std::string(w[2]) : "");
    }
    if (id == PropId::Clip && text.starts_with("rect(") && text.find(',') == std::string::npos) {
        std::string out;
        for (const char c : text) out += c == ' ' ? std::string(", ") : std::string(1, c);
        return out;
    }
    if (id == PropId::ClipPath && text.starts_with("inset(") && skip_block(text, 5) == text.size()) { // as few sides and radii as say the same
        const auto few = [](std::string_view list) {
            auto w = split_items(list, ' ');
            if (w.size() == 4 && w[3] == w[1]) w.pop_back();
            if (w.size() == 3 && w[2] == w[0]) w.pop_back();
            if (w.size() == 2 && w[1] == w[0]) w.pop_back();
            std::string out;
            for (std::string_view one : w) out += (out.empty() ? "" : " ") + std::string(one);
            return out;
        };
        const std::string_view args = std::string_view(text).substr(6, text.size() - 7);
        const size_t round = args.find(" round ");
        std::string out = "inset(" + few(args.substr(0, round));
        if (round != std::string_view::npos) {
            const auto radii = split_items(args.substr(round + 7), '/');
            const std::string x = few(radii[0]), y = few(radii.back());
            if (x != "0px" || y != "0px") out += " round " + x + (x == y ? "" : " / " + y);
        }
        return out + ')';
    }
    if (id == PropId::ObjectPosition) {
        const Shorthand& position = *find_shorthand("background-position");
        std::vector<std::string> xy;
        return expand_shorthand(position, text, xy) ? shorthand_text(position, {xy[0], xy[1]}) : text;
    }
    if (prop == "mask-repeat" || id == PropId::BackgroundRepeat) {
        std::string out;
        for (size_t at = 0; at <= text.size();) {
            const size_t end = std::min(text.find(", ", at), text.size());
            std::string_view one = std::string_view(text).substr(at, end - at);
            if (one == "repeat no-repeat") one = "repeat-x";
            else if (one == "no-repeat repeat") one = "repeat-y";
            else if (const size_t half = one.find(' '); half != std::string_view::npos && one.substr(0, half) == one.substr(half + 1)) one = one.substr(0, half);
            if (at) out += ", ";
            out += one;
            at = end + 2;
        }
        return out;
    }
    if (prop == "stroke-dasharray" && space != std::string::npos && text.find(',') == std::string::npos) {
        std::string out;
        for (std::string_view one : split_items(text, ' ')) out += (out.empty() ? "" : ", ") + std::string(one);
        return out;
    }
    if ((id == PropId::TransitionTimingFunction || id == PropId::AnimationTimingFunction) && text.find("linear(") != std::string::npos) {
        std::string out;
        for (std::string_view one : split_items(text, ',')) {
            TimingFunction f;
            out += (out.empty() ? "" : ", ") + (one.starts_with("linear(") && parse_timing_function(one, f) ? f.str() : std::string(one));
        }
        text = std::move(out);
    }
    if (const size_t at = id == PropId::ClipPath ? text.find("(closest-side") : std::string::npos; at != std::string::npos) { // the radius by default
        size_t end = at + 13;
        while (text.compare(end, 13, " closest-side") == 0) end += 13;
        if (text[end] == ')') text.erase(at + 1, end - at - 1);
        else if (text.compare(end, 4, " at ") == 0) text.erase(at + 1, end - at);
    }
    if (text.find("steps(") != std::string::npos)
        for (std::string_view word : {", end)", ", jump-end)"})
            for (size_t at = text.find(word); at != std::string::npos; at = text.find(word, at)) text.replace(at, word.size(), ")");
    return text;
}

} // namespace

std::string css_value_text(std::string_view prop, std::string_view val) {
    val = trim_view(val);
    if (prop.starts_with("--") || contains_var(val)) return std::string(val);
    const PropId id = lookup_prop_id(prop);
    if (id == PropId::FontFamily && is_font_family_list(val)) return font_family_list_text(val);
    if (id == PropId::ColorScheme)
        if (std::string text = color_scheme_text(val); !text.empty()) return text;
    if (uint8_t off = 0; id == PropId::FontSynthesis && parse_font_synthesis(val, off)) return font_synthesis_text(off);
    if (std::vector<std::pair<uint32_t, float>> v; id == PropId::FontVariationSettings && parse_font_variations(val, v) && val.find('(') == std::string_view::npos) return font_variations_text(v);
    const bool own_names = has_own_names(id), length = takes_lengths(id);
    std::string out;
    int depth = 0; // of functions
    bool space = false;
    struct Open { const FunctionText* function; size_t args; };
    std::vector<Open> open; // functions around
    const auto unit_of_zero = [&]() -> std::string_view {
        if (open.empty()) return depth == 0 && zero_is_length(id) ? "px" : "";
        const FunctionText* const f = open.back().function;
        if (!f || open.back().args < f->from) return "";
        if (const size_t at = f->name.ends_with("conic-gradient") && open.back().args == 0 ? out.rfind(" at ") : std::string::npos; at != std::string::npos && at > out.rfind('(')) return "px";
        return f->unit;
    };
    for (size_t i = 0; i < val.size();) {
        const char c = val[i];
        if (is_ascii_space(c)) {
            space = true;
            ++i;
            continue;
        }
        const bool tight = out.empty() || out.back() == '(' || out.back() == ' ' || c == ',' || c == ')';
        if (std::exchange(space, false) && !tight) out += ' ';
        if (c == ',') {
            out += ", ";
            ++i;
            if (!open.empty()) ++open.back().args;
        } else if (c == '/' && depth == 0) {
            if (!out.empty() && out.back() != ' ') out += ' ';
            out += "/ ";
            ++i;
        } else if (c == '"' || c == '\'') {
            const size_t end = skip_block(val, i);
            const bool closed = end > i + 1 && val[end - 1] == c;
            append_string(out, val.substr(i + 1, end - i - 1 - closed), true);
            i = end;
        } else if (c == '#') {
            size_t end = i + 1;
            while (end < val.size() && is_name_char(val[end])) ++end;
            Color color;
            out += parse_css_color(val.substr(i, end - i), color) ? css_color_text(color) : std::string(val.substr(i, end - i));
            i = end;
        } else if (float v = 0.0f; const size_t len = is_ascii_digit(c) || c == '.' || c == '+' || c == '-' ? scan_css_number(val.substr(i), v) : 0) {
            size_t end = i + len;
            if (end < val.size() && val[end] == '%') ++end;
            else while (end < val.size() && is_name_char(val[end])) ++end;
            const std::string_view unit = val.substr(i + len, end - i - len);
            const bool scale = depth == 0 ? id == PropId::Scale : !open.empty() && open.back().function && open.back().function->name.starts_with("scale");
            if (unit == "%" && (scale || (id == PropId::Opacity && depth == 0))) out += number_text(v * 0.01f);
            else if (const std::string_view px = v == 0.0f && unit.empty() ? unit_of_zero() : ""; !px.empty()) out += '0' + std::string(px);
            else out += number_text(val.substr(i, len), v, unit.empty()) + (unit.empty() && length && depth == 0 ? "px" : ascii_lower(unit));
            i = end;
        } else if (is_name_char(c) || c == '\\') {
            size_t end = i;
            while (end < val.size() && (is_name_char(val[end]) || val[end] == '\\')) end += val[end] == '\\' ? 2 : 1;
            end = std::min(end, val.size());
            const std::string_view name = val.substr(i, end - i);
            if (end < val.size() && val[end] == '(') {
                const auto is = [&](std::initializer_list<std::string_view> names) { return std::any_of(names.begin(), names.end(), [&](std::string_view n) { return ascii_ieq(n, name); }); };
                const size_t close = skip_block(val, end);
                Color color;
                if (is({"url"})) {
                    std::string_view arg = val.substr(end + 1, close - end - 1);
                    if (!arg.empty() && arg.back() == ')') arg.remove_suffix(1);
                    arg = trim_view(arg);
                    const bool quoted = arg.size() >= 2 && (arg[0] == '"' || arg[0] == '\'') && arg.back() == arg[0];
                    out += "url(";
                    append_string(out, quoted ? arg.substr(1, arg.size() - 2) : arg, true);
                    out += ')';
                    i = close;
                } else if (is({"rgb", "rgba", "hsl", "hsla", "hwb"}) && !ascii_istarts_with(trim_view(val.substr(end + 1, close - end - 1)), "from ") && parse_css_color(val.substr(i, close - i), color)) {
                    out += css_color_text(color);
                    i = close;
                } else if (std::string math = is_math_function(val.substr(i, close - i)) ? math_function_text(val.substr(i, close - i)) : std::string(); !math.empty()) {
                    out += math;
                    i = close;
                } else if (std::string text = val[close - 1] == ')' ? color_function_text(name, val.substr(end + 1, close - end - 2)) : std::string(); !text.empty()) {
                    out += text;
                    i = close;
                } else {
                    const auto* const f = std::find_if(std::begin(kFunctions), std::end(kFunctions), [&](const FunctionText& one) { return ascii_ieq(one.name, name); });
                    open.push_back({f == std::end(kFunctions) ? nullptr : f, 0});
                    out += open.back().function ? f->name : name;
                    out += '(';
                    ++depth;
                    i = end + 1;
                }
            } else {
                out += own_names || name.find('\\') != std::string_view::npos ? std::string(name) : ascii_lower(name);
                i = end;
            }
        } else {
            if (c == '(') ++depth, open.push_back({nullptr, 0});
            else if (c == ')' && depth > 0) --depth, open.pop_back();
            out += c;
            ++i;
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return shortest_text(id, prop, std::move(out));
}

bool is_valid_declaration(std::string_view prop, std::string_view val, bool quirks) {
    if (prop.starts_with("--")) return true;
    const PropId id = lookup_prop_id(prop);
    if (id == PropId::Unknown) return false;
    if (quirks && has_length_quirk(id) && lacks_unit(prop, val)) return true;
    return supports_declaration(prop, ascii_lower(val));
}

std::vector<Declaration> style_declarations(std::string_view style, StyleText kind) {
    std::vector<Declaration> out;
    for (Item& item : read_block(style, kind)) {
        const PropId id = lookup_prop_id(item.property);
        out.push_back({std::move(item.property), item.from ? std::string() : std::move(item.value), item.important, id});
    }
    return out;
}

std::string style_text(std::string_view style, StyleText kind) { return block_text(read_block(style, kind)); }

std::string declared_value(std::string_view style, std::string_view prop, StyleText kind, bool* important) {
    if (important) *important = false;
    if (const Shorthand* s = find_shorthand(prop)) {
        const std::vector<Item> items = read_block(style, kind, [&](std::string_view name) {
            if (name == prop || has(*s, name)) return true;
            const Shorthand* other = find_shorthand(name);
            return other && std::any_of(s->longhands.begin(), s->longhands.end(), [&](std::string_view one) { return has(*other, one); });
        });
        const std::vector<const Item*> of = longhands_in(items, *s);
        if (of.empty()) return {};
        if (important) *important = std::all_of(of.begin(), of.end(), [](const Item* one) { return one->important; });
        return value_of(*s, of);
    }
    const auto& shorthands = shorthands_of(prop);
    Declaration found;
    for (Declaration& d : parse_inline_style(style)) {
        if (d.property != prop && std::none_of(shorthands.begin(), shorthands.end(), [&](const Shorthand* s) { return s->name == d.property; })) continue;
        if ((found.important && !d.important) || !is_valid(d, kind)) continue;
        found = std::move(d);
    }
    if (important) *important = found.important;
    if (found.property.empty()) return {};
    for (Item& item : expand(found.property, found.value, found.important, kind))
        if (item.property == prop) return item.from ? std::string() : std::move(item.value);
    return {};
}

bool changes_others(std::string_view style, std::string_view prop) {
    if (prop.starts_with("--")) return false;
    if (prop == "all" || prop == "font-variant" || find_shorthand(prop)) return true;
    const auto has_declaration = [&](std::string_view name) {
        for (size_t at = style.find(name); at != std::string_view::npos; at = style.find(name, at + 1))
            if ((at == 0 || style[at - 1] == ' ') && at + name.size() < style.size() && style[at + name.size()] == ':') return true;
        return false;
    };
    bool logical = false;
    if (!side_group(prop, logical).empty() && (logical || style.find("-size:") != std::string_view::npos || style.find("-block") != std::string_view::npos || style.find("-inline") != std::string_view::npos)) return true;
    for (const Shorthand* s : shorthands_of(prop))
        if (has_declaration(s->name) || std::all_of(s->longhands.begin(), s->longhands.end(), [&](std::string_view one) { return one == prop || has_declaration(one); })) return true;
    return false;
}

bool change_declaration(std::string_view style, std::string_view prop, std::string_view val, bool important, StyleText kind, std::string& out) {
    const std::vector<Item> before = read_block(style, kind);
    std::vector<Item> items = before;
    const auto at = [&](std::string_view name) { return std::find_if(items.begin(), items.end(), [&](const Item& item) { return item.property == name; }); };
    if (val.empty()) {
        const Shorthand* s = find_shorthand(prop);
        const auto gone = [&](const Item& item) { return item.property == prop || (s && has(*s, item.property)); };
        for (Item& item : items)
            // The rest of a shorthand with var() still needs it
            if (gone(item) && item.from && std::any_of(items.begin(), items.end(), [&](const Item& o) { return o.from == item.from && !gone(o); })) item.value = "revert-layer", item.from = nullptr;
        std::erase_if(items, [&](const Item& item) { return gone(item) && item.value != "revert-layer"; });
    } else {
        std::vector<Item> added = expand(prop, val, important, StyleText::Plain);
        drop_reset(items, prop, true);
        for (Item& item : added) {
            auto old = at(item.property);
            bool logical = false, other = false;
            const std::string group = side_group(item.property, logical);
            if (old != items.end() && !group.empty() && std::any_of(old, items.end(), [&](const Item& o) { return side_group(o.property, other) == group && other != logical; })) {
                items.erase(old);
                old = items.end();
            }
            if (old != items.end()) *old = std::move(item);
            else items.push_back(std::move(item));
        }
    }
    if (items == before) return false;
    out = block_text(items);
    return true;
}

} // namespace brwsr
