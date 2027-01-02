// Text of CSS declarations for scripts: element.style, cssText (CSSOM 6.7.2)
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "core/str.h"
#include "css/css.h"
#include "css/declaration_text.h"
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

constexpr std::string_view kSides[] = {"-top", "-right", "-bottom", "-left"};

// The shorthand with one value for each side that a property belongs to, and the number of the side
bool side_of(std::string_view prop, std::string& shorthand, size_t& side) {
    for (size_t i = 0; i < 4; ++i) {
        if (prop == kSides[i].substr(1)) {
            shorthand = "inset";
        } else if (prop.starts_with("border") && prop.substr(6).starts_with(kSides[i])) {
            const std::string_view what = prop.substr(6 + kSides[i].size());
            if (what != "-width" && what != "-style" && what != "-color") return false;
            shorthand = "border" + std::string(what);
        } else if (prop.ends_with(kSides[i])) {
            shorthand = prop.substr(0, prop.size() - kSides[i].size());
            if (shorthand != "margin" && shorthand != "padding" && shorthand != "scroll-margin" && shorthand != "scroll-padding") return false;
        } else {
            continue;
        }
        side = i;
        return true;
    }
    return false;
}

std::string side_name(std::string_view shorthand, size_t side) {
    const std::string s(kSides[side]);
    if (shorthand == "inset") return s.substr(1);
    return shorthand.starts_with("border-") ? "border" + s + std::string(shorthand.substr(6)) : std::string(shorthand) + s;
}

// The value for one side of a shorthand, empty with var()
std::string side_value(std::string_view value, size_t side) {
    if (contains_var(value)) return {};
    std::vector<std::string_view> parts;
    for (size_t i = 0; i < value.size();) {
        size_t end = i;
        while (end < value.size() && value[end] != ' ') end = value[end] == '(' ? skip_block(value, end) : end + 1;
        if (end > i) parts.push_back(value.substr(i, end - i));
        i = end + 1;
    }
    if (parts.empty() || parts.size() > 4) return {};
    static constexpr size_t kFrom[4][4] = {{0, 0, 0, 0}, {0, 1, 0, 1}, {0, 1, 2, 1}, {0, 1, 2, 3}};
    return std::string(parts[kFrom[parts.size() - 1][side]]);
}

// Whether a declaration of `shorthand` sets `prop`
bool resets(std::string_view shorthand, std::string_view prop) {
    std::string of;
    size_t side;
    if (side_of(prop, of, side) && of == shorthand) return true;
    const auto one_of = [&](std::initializer_list<std::string_view> names) { return std::find(names.begin(), names.end(), prop) != names.end(); };
    if (shorthand == "inset") return prop.starts_with("inset-");
    if (shorthand == "gap") return one_of({"row-gap", "column-gap"});
    if (shorthand == "text-box") return one_of({"text-box-trim", "text-box-edge"});
    if (shorthand == "overflow") return one_of({"overflow-x", "overflow-y"});
    if (shorthand == "flex") return one_of({"flex-grow", "flex-shrink", "flex-basis"});
    if (shorthand == "flex-flow") return one_of({"flex-direction", "flex-wrap"});
    if (shorthand == "columns") return one_of({"column-width", "column-count"});
    if (shorthand == "place-content") return one_of({"align-content", "justify-content"});
    if (shorthand == "place-items") return one_of({"align-items", "justify-items"});
    if (shorthand == "place-self") return one_of({"align-self", "justify-self"});
    if (shorthand == "font" && prop == "line-height") return true;
    if (!prop.starts_with(shorthand) || prop.size() <= shorthand.size() || prop[shorthand.size()] != '-') return false;
    if (shorthand.starts_with("border")) return prop.find("radius") == std::string_view::npos && prop != "border-collapse" && prop != "border-spacing";
    if (shorthand == "outline") return prop != "outline-offset";
    if (shorthand == "container") return prop != "container";
    return shorthand == "margin" || shorthand == "padding" || shorthand == "background" || shorthand == "font" || shorthand == "list-style" || shorthand == "animation" ||
           shorthand == "transition" || shorthand == "text-decoration" || shorthand == "column-rule" || shorthand == "scroll-margin" || shorthand == "scroll-padding";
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
            if (id == PropId::Opacity && unit == "%" && depth == 0) out += number_text(v * 0.01f);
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
                } else {
                    out += name;
                    out += '(';
                    ++depth;
                    i = end + 1;
                }
            } else {
                out += own_names || name.find('\\') != std::string_view::npos ? std::string(name) : ascii_lower(name);
                i = end;
            }
        } else {
            if (c == '(') ++depth;
            else if (c == ')' && depth > 0) --depth;
            out += c;
            ++i;
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

bool is_valid_declaration(std::string_view prop, std::string_view val, bool quirks) {
    if (prop.starts_with("--")) return true;
    const PropId id = lookup_prop_id(prop);
    if (id == PropId::Unknown) return false;
    if ((id == PropId::SvgStyle && prop != "marker" && !is_svg_property(prop)) || (quirks && has_length_quirk(id) && lacks_unit(prop, val))) return true;
    return supports_declaration(prop, ascii_lower(val));
}

std::vector<Declaration> style_declarations(std::string_view style, bool quirks) {
    std::vector<Declaration> out;
    for (Declaration& d : parse_inline_style(style)) {
        if (!is_valid_declaration(d.property, d.value, quirks)) continue;
        const auto old = std::find_if(out.begin(), out.end(), [&](const Declaration& o) { return o.property == d.property; });
        if (old != out.end()) {
            if (old->important && !d.important) continue;
            out.erase(old);
        }
        d.value = css_value_text(d.property, d.value);
        out.push_back(std::move(d));
    }
    return out;
}

std::string declarations_text(const std::vector<Declaration>& decls) {
    std::string out;
    for (const Declaration& d : decls) {
        if (!out.empty()) out += ' ';
        out += d.property + ": " + d.value + (d.important ? " !important;" : ";");
    }
    return out;
}

bool is_wide(std::string_view v) {
    for (std::string_view w : {"inherit", "initial", "unset", "revert", "revert-layer"}) if (ascii_ieq(v, w)) return true;
    return false;
}

// The value that a shorthand with a width, a style and a color has for `prop`, false if it does not set it
bool line_value(std::string_view shorthand, std::string_view prop, std::string_view value, std::string& out) {
    const bool border = shorthand.starts_with("border");
    if (!border && shorthand != "outline" && shorthand != "column-rule") return false;
    if (!prop.starts_with(shorthand) || prop.size() <= shorthand.size()) return false;
    std::string_view rest = prop.substr(shorthand.size());
    if (shorthand == "border") {
        for (std::string_view side : kSides) {
            if (!rest.starts_with(side)) continue;
            rest.remove_prefix(side.size());
            break;
        }
        if (rest.empty()) { out = value; return true; }
    } else if (border && std::find(std::begin(kSides), std::end(kSides), shorthand.substr(6)) == std::end(kSides)) {
        return false;
    }
    if (rest != "-width" && rest != "-style" && rest != "-color") return false;
    out = contains_var(value) ? std::string() : is_wide(value) ? std::string(value) : line_part(value, rest.substr(1));
    return true;
}

std::string declared_value(std::string_view style, std::string_view prop, bool quirks, bool* important) {
    std::string shorthand, value;
    size_t side = 0;
    bool found_important = false;
    const bool sided = side_of(prop, shorthand, side);
    for (const Declaration& d : parse_inline_style(style)) {
        const bool own = d.property == prop;
        if (std::string part; !own && !(found_important && !d.important) && line_value(d.property, prop, d.value, part) && is_valid_declaration(d.property, d.value, quirks)) {
            value = std::move(part);
            found_important = d.important;
            continue;
        }
        if ((!own && (!sided || d.property != shorthand)) || (found_important && !d.important) || !is_valid_declaration(d.property, d.value, quirks)) continue;
        value = css_value_text(d.property, d.value);
        if (!own) value = side_value(value, side);
        found_important = d.important;
    }
    if (important) *important = found_important;
    return value;
}

bool is_css_shorthand(std::string_view prop) {
    static constexpr std::string_view kNames[] = {"margin", "padding", "inset", "border", "border-top", "border-right", "border-bottom", "border-left", "border-width", "border-style",
        "border-color", "background", "font", "outline", "list-style", "animation", "transition", "text-decoration", "column-rule", "columns", "gap", "overflow", "flex", "flex-flow",
        "place-content", "place-items", "place-self", "scroll-margin", "scroll-padding", "container"};
    return std::find(std::begin(kNames), std::end(kNames), prop) != std::end(kNames);
}

bool shares_declarations(std::string_view style, std::string_view prop) {
    std::string shorthand;
    size_t side = 0;
    return is_css_shorthand(prop) || (side_of(prop, shorthand, side) && ascii_lower(style).find(shorthand) != std::string::npos);
}

std::string change_declaration(std::string_view style, std::string_view prop, std::string_view val, bool important, bool quirks) {
    std::vector<Declaration> decls = style_declarations(style, quirks);
    std::string shorthand;
    size_t side = 0;
    if (side_of(prop, shorthand, side)) {
        // The other sides stay when one of them goes or changes
        const auto it = std::find_if(decls.begin(), decls.end(), [&](const Declaration& d) { return d.property == shorthand; });
        if (it != decls.end() && !side_value(it->value, 0).empty()) {
            const Declaration all = *it;
            size_t at = static_cast<size_t>(it - decls.begin());
            decls.erase(it);
            for (size_t i = 0; i < 4; ++i, ++at) {
                Declaration d = all;
                d.property = side_name(shorthand, i);
                d.prop_id = lookup_prop_id(d.property);
                d.value = side_value(all.value, i);
                decls.insert(decls.begin() + static_cast<std::ptrdiff_t>(at), std::move(d));
            }
        }
    }
    decls.erase(std::remove_if(decls.begin(), decls.end(), [&](const Declaration& d) { return resets(prop, d.property) || (val.empty() && d.property == prop); }), decls.end());
    if (!val.empty()) {
        auto same = std::find_if(decls.begin(), decls.end(), [&](const Declaration& d) { return d.property == prop; });
        if (same == decls.end()) same = decls.insert(same, {std::string(prop), {}, false, lookup_prop_id(prop)});
        same->value = std::string(val);
        same->important = important;
    }
    return declarations_text(decls);
}

} // namespace brwsr
