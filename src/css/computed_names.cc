// Properties of getComputedStyle() that stand for others: aliases, logical ones and shorthands
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#include "css/computed_names.h"

#include "css/css.h"
#include "css/style.h"
#include "css/svg_values.h"

#include <algorithm>
#include <array>
#include <iterator>
#include <unordered_map>

namespace brwsr {

namespace {

constexpr std::string_view kSides[] = {"top", "right", "bottom", "left"};

// The values of the longhands, in this order
struct Shorthand {
    std::string_view name;
    std::array<std::string_view, 4> parts;
};
constexpr Shorthand kShorthands[] = {
    {"border-block", {"border-block-start", "border-block-end"}},
    {"border-inline", {"border-inline-start", "border-inline-end"}},
    {"container", {"container-name", "container-type"}},
    {"flex", {"flex-grow", "flex-shrink", "flex-basis"}},
    {"flex-flow", {"flex-direction", "flex-wrap"}},
    {"list-style", {"list-style-position", "list-style-image", "list-style-type"}},
    {"outline", {"outline-color", "outline-style", "outline-width"}},
};

// Two values, or one for both
constexpr Shorthand kPairs[] = {
    {"gap", {"row-gap", "column-gap"}},
    {"overflow", {"overflow-x", "overflow-y"}},
    {"place-content", {"align-content", "justify-content"}},
    {"place-items", {"align-items", "justify-items"}},
    {"place-self", {"align-self", "justify-self"}},
};

// Groups with a value for each side: what is before the side, and what is behind it
constexpr std::pair<std::string_view, std::string_view> kSideGroups[] = {
    {"margin-", ""}, {"padding-", ""}, {"", ""}, {"scroll-margin-", ""}, {"scroll-padding-", ""}, {"border-", "-width"}, {"border-", "-style"}, {"border-", "-color"}, {"border-", ""},
};

struct Axes {
    size_t inline_start = 3, block_start = 0; // indices of kSides
};

// Between the commas that are in no brackets or quotes
std::vector<std::string_view> layers(std::string_view text) {
    std::vector<std::string_view> out;
    int depth = 0;
    char quote = 0;
    size_t from = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (quote) {
            if (c == '\\') ++i;
            else if (c == quote) quote = 0;
        } else if (c == '"' || c == '\'') {
            quote = c;
        } else if (c == '(') {
            ++depth;
        } else if (c == ')') {
            --depth;
        } else if (c == ',' && depth == 0) {
            out.push_back(text.substr(from, i - from));
            from = i + 2; // computed values have a space there
        }
    }
    if (from <= text.size()) out.push_back(text.substr(from));
    return out;
}

class Names {
public:
    explicit Names(const PropertyText& longhand) : _longhand(longhand) {}

    bool text(std::string_view prop, std::string& out) const {
        prop = standard_name(prop);
        if (const std::string physical = physical_name(prop); !physical.empty()) return text(physical, out);
        const bool known = pair_text(prop, out) || listed(prop, out) || sides(prop, out) || special(prop, out);
        return known || _longhand(prop, out);
    }

private:
    const PropertyText& _longhand;

    std::string get(std::string_view prop) const {
        std::string out;
        return text(prop, out) ? out : std::string();
    }

    Axes axes() const {
        const std::string mode = get("writing-mode");
        const bool rtl = get("direction") == "rtl";
        if (mode.starts_with("vertical")) return {rtl ? size_t(2) : size_t(0), mode == "vertical-rl" ? size_t(1) : size_t(3)};
        return {rtl ? size_t(1) : size_t(3), 0};
    }

    // `name` behind "block-" or "inline-": the side that "start" and "end" are, or nothing
    static std::string_view side_of(std::string_view& name, const Axes& a, bool block) {
        const bool start = name.starts_with("start");
        if (!start && !name.starts_with("end")) return {};
        name.remove_prefix(start ? 5 : 3);
        return kSides[((block ? a.block_start : a.inline_start) + (start ? 0 : 2)) % 4];
    }

    // The physical property that a logical longhand is, or nothing
    std::string physical_name(std::string_view prop) const {
        if (prop == "inline-size" || prop == "block-size" || prop.ends_with("-inline-size") || prop.ends_with("-block-size")) {
            const size_t at = prop.rfind("inline-size") != std::string_view::npos ? prop.rfind("inline-size") : prop.rfind("block-size");
            const std::string_view before = prop.substr(0, at);
            if (!before.empty() && before != "min-" && before != "max-") return {};
            const bool upright = get("writing-mode") == "horizontal-tb";
            return std::string(before) + ((prop[at] == 'i') == upright ? "width" : "height");
        }
        if (prop.starts_with("border-") && prop.ends_with("-radius")) { // border-start-end-radius: the block side first
            std::string_view rest = prop.substr(7);
            const Axes a = axes();
            const std::string_view first = side_of(rest, a, true);
            if (first.empty() || rest.empty()) return {};
            rest.remove_prefix(1);
            const std::string_view second = side_of(rest, a, false);
            if (second.empty()) return {};
            const bool block_is_y = first == "top" || first == "bottom";
            return "border-" + std::string(block_is_y ? first : second) + "-" + std::string(block_is_y ? second : first) + "-radius";
        }
        for (const std::string_view group : {"margin-", "padding-", "inset-", "scroll-margin-", "scroll-padding-", "border-"}) {
            if (!prop.starts_with(group)) continue;
            std::string_view rest = prop.substr(group.size());
            const bool block = rest.starts_with("block-");
            if (!block && !rest.starts_with("inline-")) return {};
            rest.remove_prefix(block ? 6 : 7);
            const std::string_view side = side_of(rest, axes(), block);
            return side.empty() ? std::string() : std::string(group == "inset-" ? "" : group) + std::string(side) + std::string(rest);
        }
        return {};
    }

    static bool join(const std::string& a, const std::string& b, std::string& out) {
        out = a.empty() || b.empty() ? "" : a == b ? a : a + " " + b;
        return true;
    }

    // margin-block, border-inline-color, gap and their like
    bool pair_text(std::string_view prop, std::string& out) const {
        for (const Shorthand& s : kPairs)
            if (s.name == prop) return join(get(s.parts[0]), get(s.parts[1]), out);
        for (const std::string_view group : {"margin-", "padding-", "inset-", "scroll-margin-", "scroll-padding-", "border-"}) {
            if (!prop.starts_with(group)) continue;
            const std::string_view rest = prop.substr(group.size());
            const size_t n = rest.starts_with("block") ? 5 : rest.starts_with("inline") ? 6 : 0;
            const std::string_view behind = rest.substr(std::min(n, rest.size()));
            if (!n || (group == "border-" ? behind != "-width" && behind != "-style" && behind != "-color" : !behind.empty())) continue;
            const std::string start(prop.substr(0, group.size() + n));
            return join(get(start + "-start" + std::string(behind)), get(start + "-end" + std::string(behind)), out);
        }
        return false;
    }

    bool listed(std::string_view prop, std::string& out) const {
        for (const Shorthand& s : kShorthands) {
            if (s.name != prop) continue;
            out.clear();
            if (prop.starts_with("border-")) { // no text if the two differ
                const std::string start = get(s.parts[0]);
                if (start == get(s.parts[1])) out = start;
                return true;
            }
            const char* between = prop == "container" ? " / " : " ";
            for (const std::string_view part : s.parts) {
                if (part.empty()) break;
                std::string v = get(part);
                if (v.empty() && part == "list-style-image") v = "none";
                if (prop == "container" && part == "container-type" && v == "normal") break;
                if (v.empty()) return out.clear(), true;
                out += (out.empty() ? "" : between) + v;
            }
            return true;
        }
        return false;
    }

    // CSSOM 6.7.2: sides are left out when they repeat
    bool sides(std::string_view prop, std::string& out) const {
        if (prop == "border") {
            out = get("border-top");
            for (const char* side : {"border-right", "border-bottom", "border-left"})
                if (get(side) != out) out.clear();
            return true;
        }
        for (const std::string_view side : kSides) {
            if (!prop.starts_with("border-") || prop.substr(7) != side) continue;
            const std::string own(prop);
            out = get(own + "-width") + " " + get(own + "-style") + " " + get(own + "-color");
            return true;
        }
        for (const auto& [before, behind] : kSideGroups) {
            const bool inset = before.empty();
            if (before == "border-" && behind.empty()) continue;
            const std::string name = inset ? "inset" : std::string(before.substr(0, before.size() - 1)) + std::string(behind);
            if (name != prop) continue;
            std::array<std::string, 4> v;
            for (size_t i = 0; i < 4; ++i) v[i] = get(std::string(before) + std::string(kSides[i]) + std::string(behind));
            size_t n = 4;
            if (v[3] == v[1]) n = v[2] != v[0] ? 3 : v[1] != v[0] ? 2 : 1;
            out = v[0];
            for (size_t i = 1; i < n; ++i) out += " " + v[i];
            return true;
        }
        return false;
    }

    // The items of a list that all longhands of a shorthand have
    struct Lists {
        std::vector<std::string> text;
        std::vector<std::vector<std::string_view>> items;

        Lists(const Names& n, std::initializer_list<std::string_view> props) {
            for (const std::string_view p : props) text.push_back(n.get(p));
            for (const std::string& t : text) items.push_back(layers(t));
        }
        std::string_view at(size_t prop, size_t layer) const { return items[prop].empty() ? std::string_view{} : items[prop][layer % items[prop].size()]; }
    };

    static void add(std::string& line, std::string_view word) {
        if (word.empty()) return;
        if (!line.empty()) line += ' ';
        line += word;
    }

    std::string background() const {
        const Lists l(*this, {"background-image", "background-repeat", "background-position", "background-size", "background-origin", "background-clip", "background-attachment"});
        std::string out;
        for (size_t i = 0, n = l.items[0].size(); i < n; ++i) {
            std::string line = i + 1 == n ? get("background-color") : std::string();
            add(line, l.at(0, i));
            add(line, l.at(1, i));
            add(line, l.at(6, i));
            add(line, l.at(2, i));
            line += " / " + std::string(l.at(3, i));
            add(line, l.at(4, i));
            add(line, l.at(5, i));
            out += (i ? ", " : "") + line;
        }
        return out;
    }

    std::string mask() const {
        const Lists l(*this, {"mask-image", "mask-position", "mask-size", "mask-repeat", "mask-origin", "mask-clip", "mask-composite", "mask-mode"});
        std::string out;
        for (size_t i = 0; i < l.items[0].size(); ++i) {
            std::string line;
            if (l.at(0, i) != "none") add(line, l.at(0, i));
            const bool sized = l.at(2, i) != "auto";
            if (sized || l.at(1, i) != "0% 0%") add(line, l.at(1, i));
            if (sized) line += " / " + std::string(l.at(2, i));
            if (l.at(3, i) != "repeat") add(line, l.at(3, i));
            const std::string_view origin = l.at(4, i), clip = l.at(5, i);
            if (origin != "border-box" || clip != "border-box") add(line, origin);
            if (clip != origin) add(line, clip);
            if (l.at(6, i) != "add") add(line, l.at(6, i));
            if (!l.at(7, i).empty() && l.at(7, i) != "match-source") add(line, l.at(7, i));
            out += (i ? ", " : "") + (line.empty() ? "none" : line);
        }
        return out;
    }

    std::string transition() const {
        const Lists l(*this, {"transition-property", "transition-duration", "transition-timing-function", "transition-delay", "transition-behavior"});
        std::string out;
        for (size_t i = 0; i < l.items[0].size(); ++i) {
            std::string line;
            if (l.at(0, i) != "all") add(line, l.at(0, i));
            const bool late = l.at(3, i) != "0s";
            if (late || l.at(1, i) != "0s") add(line, l.at(1, i));
            if (l.at(2, i) != "ease") add(line, l.at(2, i));
            if (late) add(line, l.at(3, i));
            if (l.at(4, i) != "normal") add(line, l.at(4, i));
            out += (i ? ", " : "") + (line.empty() ? "all" : line);
        }
        return out;
    }

    std::string animation() const {
        const Lists l(*this, {"animation-duration", "animation-timing-function", "animation-delay", "animation-iteration-count", "animation-direction", "animation-fill-mode",
                              "animation-play-state", "animation-name"});
        std::string out;
        for (size_t i = 0; i < l.items[7].size(); ++i) {
            std::string line;
            for (size_t p = 0; p < l.items.size(); ++p) add(line, l.at(p, i));
            out += (i ? ", " : "") + line;
        }
        // Chromium has the name first in the initial value only
        return out == "0s ease 0s 1 normal none running none" ? "none 0s ease 0s 1 normal none running" : out;
    }

    // Empty if it cannot say what the longhands do
    std::string font() const {
        for (const std::string_view p : {"font-variant-ligatures", "font-variant-numeric", "font-variant-east-asian", "font-feature-settings", "font-variation-settings"})
            if (const std::string v = get(p); !v.empty() && v != "normal") return {};
        if (get("font-optical-sizing") == "none" || get("font-kerning") != "auto") return {};
        float wide = 100.0f;
        if (parse_font_stretch(get("font-stretch"), wide) && font_stretch_word(wide).empty()) return {};
        std::string out;
        if (const std::string style = get("font-style"); style != "normal") add(out, style);
        if (const std::string caps = get("font-variant-caps"); caps == "small-caps") add(out, caps);
        else if (caps != "normal") return {};
        if (const std::string weight = get("font-weight"); weight != "400") add(out, weight);
        if (wide != 100.0f) add(out, std::string(font_stretch_word(wide)));
        add(out, get("font-size"));
        if (const std::string line = get("line-height"); line != "normal") out += " / " + line;
        add(out, get("font-family"));
        return out;
    }

    // Lines of a grid; the last ones are left out if they follow from the others (CSS Grid 2, 8.4)
    std::string lines(std::initializer_list<std::string_view> props) const {
        std::vector<std::string> v;
        for (const std::string_view p : props) v.push_back(get(p));
        const auto follows = [](const std::string& end, const std::string& start) {
            const bool name = !start.empty() && start != "auto" && start.find(' ') == std::string::npos && !(start[0] >= '0' && start[0] <= '9') && start[0] != '-';
            return end == (name ? start : "auto");
        };
        const size_t half = v.size() / 2;
        size_t n = v.size();
        while (n > 1 && follows(v[n - 1], v[n - 1 < half || half == 1 ? 0 : n - 1 - half])) --n;
        std::string out = v[0];
        for (size_t i = 1; i < n; ++i) out += " / " + v[i];
        return out;
    }

    std::string grid_template() const {
        const std::string rows = get("grid-template-rows"), columns = get("grid-template-columns"), areas = get("grid-template-areas");
        if (areas == "none" || areas.empty()) return rows == "none" && columns == "none" ? "none" : rows + " / " + columns;
        std::string out;
        std::string_view sizes = rows;
        for (size_t i = 0; i < areas.size();) {
            const size_t end = areas.find('"', i + 1);
            if (end == std::string::npos) break;
            add(out, std::string_view(areas).substr(i, end + 1 - i));
            size_t at = 0; // one size
            for (int depth = 0; at < sizes.size() && (depth > 0 || sizes[at] != ' '); ++at) depth += (sizes[at] == '(') - (sizes[at] == ')');
            if (rows != "none") add(out, sizes.substr(0, at));
            sizes.remove_prefix(std::min(at + 1, sizes.size()));
            i = end + 2;
        }
        return columns == "none" ? out : out + " / " + columns;
    }

    bool special(std::string_view prop, std::string& out) const {
        if (prop == "background") out = background();
        else if (prop == "mask") out = mask();
        else if (prop == "transition") out = transition();
        else if (prop == "animation") out = animation();
        else if (prop == "font") out = font();
        else if (prop == "font-variant") {
            out.clear();
            for (const std::string_view p : {"font-variant-ligatures", "font-variant-caps", "font-variant-numeric", "font-variant-east-asian"}) if (const std::string v = get(p); v != "normal") add(out, v);
            if (out.empty()) out = "normal";
            else if (out.starts_with("none ")) out.clear(); // none has no other words beside it
        }
        else if (prop == "grid-row") out = lines({"grid-row-start", "grid-row-end"});
        else if (prop == "grid-column") out = lines({"grid-column-start", "grid-column-end"});
        else if (prop == "grid-area") out = lines({"grid-row-start", "grid-column-start", "grid-row-end", "grid-column-end"});
        else if (prop == "grid-template") out = grid_template();
        else if (prop == "grid") {
            out.clear();
            for (const char* part : {"grid-template-rows", "grid-template-columns", "grid-template-areas", "grid-auto-flow", "grid-auto-rows", "grid-auto-columns"}) out += (out.empty() ? "" : " / ") + get(part);
        } else if (prop == "columns") {
            out = get("column-width") + " " + get("column-count");
        } else if (prop == "column-rule") {
            const std::string style = get("column-rule-style");
            out = get("column-rule-width") + (style == "none" ? "" : " " + style) + " " + get("column-rule-color");
        } else if (prop == "text-decoration") {
            out.clear();
            if (const std::string line = get("text-decoration-line"); line != "none") add(out, line);
            if (const std::string thickness = get("text-decoration-thickness"); thickness != "auto") add(out, thickness);
            if (const std::string style = get("text-decoration-style"); style != "solid") add(out, style);
            add(out, get("text-decoration-color"));
        } else if (prop == "text-wrap") {
            const std::string mode = get("text-wrap-mode"), style = get("text-wrap-style");
            out = style == "auto" ? mode : mode == "wrap" ? style : mode + " " + style;
        } else if (prop == "marker") {
            out = get("marker-start");
            for (const char* other : {"marker-mid", "marker-end"})
                if (get(other) != out) out.clear();
        } else {
            return false;
        }
        return true;
    }
};

} // namespace

bool computed_text(std::string_view prop, const PropertyText& longhand, std::string& out) { return Names(longhand).text(prop, out); }

const std::vector<std::string_view>& computed_longhands() {
    // In the order of their names, those with a prefix last
    static const std::vector<std::string_view> names = [] {
        std::vector<std::string_view> v = {
            "align-content", "align-items", "align-self", "animation-delay", "animation-direction", "animation-duration", "animation-fill-mode", "animation-iteration-count",
            "animation-name", "animation-play-state", "animation-timing-function", "appearance", "aspect-ratio", "backdrop-filter", "backface-visibility", "background-clip",
            "anchor-name", "anchor-scope", "background-attachment", "background-blend-mode", "background-color", "background-image", "background-origin", "background-position", "background-repeat", "background-size", "block-size", "border-block-end-color",
            "border-block-end-style", "border-block-end-width", "border-block-start-color", "border-block-start-style", "border-block-start-width", "border-bottom-color",
            "border-bottom-left-radius", "border-bottom-right-radius", "border-bottom-style", "border-bottom-width", "border-collapse", "border-end-end-radius",
            "border-end-start-radius", "border-image-outset", "border-image-repeat", "border-image-slice", "border-image-source", "border-image-width",
            "border-inline-end-color", "border-inline-end-style", "border-inline-end-width", "border-inline-start-color", "border-inline-start-style",
            "border-inline-start-width", "border-left-color", "border-left-style", "border-left-width", "border-right-color", "border-right-style", "border-right-width",
            "border-spacing", "border-start-end-radius", "border-start-start-radius", "border-top-color", "border-top-left-radius", "border-top-right-radius", "border-top-style",
            "border-top-width", "bottom", "box-shadow", "box-sizing", "break-inside", "caption-side", "clear", "clip", "clip-path", "color", "color-scheme", "column-count", "column-gap",
            "column-rule-color", "column-rule-style", "column-rule-width", "column-span", "column-width", "contain", "contain-intrinsic-block-size", "contain-intrinsic-height", "contain-intrinsic-inline-size", "contain-intrinsic-width", "container-name", "container-type", "content", "content-visibility",
            "counter-increment", "counter-reset", "counter-set", "direction", "display", "fill", "filter", "empty-cells", "field-sizing", "flex-basis", "flex-direction", "flex-grow", "flex-shrink", "flex-wrap", "float",
            "font-family", "font-feature-settings", "font-kerning", "font-optical-sizing", "font-size", "font-stretch", "font-style", "font-synthesis-small-caps", "font-synthesis-style", "font-synthesis-weight", "font-variant-ligatures", "font-variation-settings", "font-weight", "grid-auto-columns", "grid-auto-flow", "grid-auto-rows",
            "grid-column-end", "grid-column-start", "grid-row-end", "grid-row-start", "grid-template-areas", "grid-template-columns", "grid-template-rows", "height", "hyphenate-character", "hyphens",
            "inline-size", "inset-block-end", "inset-block-start", "inset-inline-end", "inset-inline-start", "isolation", "justify-content", "justify-items", "justify-self",
            "left", "letter-spacing", "line-height", "list-style-image", "list-style-position", "list-style-type", "margin-block-end", "margin-block-start", "margin-bottom", "margin-inline-end",
            "margin-inline-start", "margin-left", "margin-right", "margin-top", "mask-clip", "mask-composite", "mask-image", "mask-mode", "mask-origin", "mask-position",
            "mask-repeat", "mask-size", "max-block-size", "max-height", "max-inline-size", "max-width", "min-block-size", "min-height", "min-inline-size", "min-width",
            "mix-blend-mode", "object-fit", "object-position", "opacity", "order", "outline-color", "outline-offset", "outline-style", "outline-width", "overflow-wrap",
            "overflow-x", "overflow-y", "overscroll-behavior-block", "overscroll-behavior-inline", "padding-block-end", "padding-block-start", "padding-bottom", "padding-inline-end", "padding-inline-start", "padding-left",
            "padding-right", "padding-top", "perspective", "perspective-origin", "pointer-events", "position", "right", "rotate", "row-gap", "scale", "scroll-behavior",
            "scroll-margin-block-end", "scroll-margin-block-start", "scroll-margin-inline-end", "scroll-margin-inline-start", "scroll-padding-block-end",
            "scroll-padding-block-start", "scroll-padding-inline-end", "scroll-padding-inline-start", "scroll-snap-align", "scroll-snap-stop", "scroll-snap-type", "resize", "scrollbar-color", "scrollbar-gutter", "scrollbar-width", "tab-size", "table-layout", "text-align",
            "text-align-last", "text-decoration-color", "text-decoration-line", "text-decoration-skip-ink", "text-decoration-style", "text-decoration-thickness", "text-indent", "text-overflow", "text-shadow", "text-transform", "text-wrap-mode", "text-wrap-style", "top",
            "transform", "transform-origin", "transform-style", "transition-behavior", "transition-delay", "transition-duration", "transition-property", "transition-timing-function", "translate",
            "vertical-align", "visibility", "white-space-collapse", "width", "will-change", "word-break", "word-spacing", "writing-mode", "z-index", "zoom", "-webkit-border-image", "-webkit-line-clamp", "-webkit-text-fill-color",
            "-webkit-text-stroke-color", "-webkit-text-stroke-width",
            "animation-composition", "animation-range-end", "animation-range-start", "animation-timeline", "font-variant-caps", "font-variant-east-asian", "font-variant-numeric", "position-anchor", "position-area", "position-try-fallbacks",
            "position-try-order", "quotes", "scroll-timeline-axis", "scroll-timeline-name", "text-box-edge", "text-box-trim", "text-underline-offset", "timeline-scope", "unicode-bidi",
            "view-timeline-axis", "view-timeline-inset", "view-timeline-name", "view-transition-class", "view-transition-name"};
        add_text_properties(v);
        // What the cascade keeps as text comes in between
        std::sort(v.begin(), v.end(), [](std::string_view a, std::string_view b) { return (a[0] == '-') != (b[0] == '-') ? b[0] == '-' : a < b; });
        v.erase(std::unique(v.begin(), v.end()), v.end());
        return v;
    }();
    return names;
}

const std::vector<StyleName>& style_names() {
    static const std::vector<StyleName> names = [] {
        std::vector<StyleName> v;
        for (std::string& css : property_names()) {
            std::string script;
            for (const char c : std::string_view(css).substr(css[0] == '-')) {
                if (!script.empty() && script.back() == '-') script.back() = static_cast<char>(c - 'a' + 'A');
                else script += c;
            }
            v.push_back({std::move(css), std::move(script)});
        }
        std::sort(v.begin(), v.end(), [](const StyleName& a, const StyleName& b) { return a.script < b.script; });
        return v;
    }();
    return names;
}

const StyleName* find_style_name(std::string_view key) {
    // CSSOM 6.7.1: -webkit-filter is also webkitFilter, WebkitFilter and webkit-filter
    static const std::unordered_map<std::string, const StyleName*, StringViewHash, StringViewEq> spellings = [] {
        std::unordered_map<std::string, const StyleName*, StringViewHash, StringViewEq> m;
        for (const StyleName& name : style_names()) {
            m.emplace(name.css, &name);
            m.emplace(name.script, &name);
            if (name.css[0] != '-') continue;
            m.emplace(name.css.substr(1), &name);
            m.emplace("W" + name.script.substr(1), &name);
        }
        return m;
    }();
    const auto it = spellings.find(key);
    return it == spellings.end() ? nullptr : it->second;
}

} // namespace brwsr
