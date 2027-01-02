// Shorthands of CSS and their longhands as texts, for scripts (CSSOM 6.7.2)
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "css/shorthands.h"

#include "core/str.h"
#include "css/declaration_text.h"

#include <algorithm>
#include <initializer_list>
#include <span>
#include <unordered_map>

namespace brwsr {

namespace {

using Kind = Shorthand::Kind;
using Words = std::vector<std::string_view>;
using Values = std::vector<std::string>;

struct Row {
    std::string_view name;
    Kind kind;
    bool complete;
    std::string_view longhands; // `name` or `name=default`, those of a line once for all sides: `border-{top right}-{width style}`
};

#define SIDES(before, after) before "top" after " " before "right" after " " before "bottom" after " " before "left" after
#define ENDS(before, after) before "start" after " " before "end" after
#define IMAGE "border-image-source=none border-image-slice=100% border-image-width=1 border-image-outset=0 border-image-repeat=stretch"
#define GRID_TEMPLATE "grid-template-rows=none grid-template-columns=none grid-template-areas=none"

// Where a longhand belongs to several, the first one that fits makes the text of a block
constexpr Row kRows[] = {
    {"margin", Kind::Sides, true, SIDES("margin-", "")}, {"padding", Kind::Sides, true, SIDES("padding-", "")}, {"inset", Kind::Sides, true, SIDES("", "")},
    {"scroll-margin", Kind::Sides, true, SIDES("scroll-margin-", "")}, {"scroll-padding", Kind::Sides, true, SIDES("scroll-padding-", "")},
    {"border", Kind::Line, false, SIDES("border-", "-width") " " SIDES("border-", "-style") " " SIDES("border-", "-color") " " IMAGE},
    {"border-width", Kind::Sides, true, SIDES("border-", "-width")}, {"border-style", Kind::Sides, true, SIDES("border-", "-style")},
    {"border-color", Kind::Sides, true, SIDES("border-", "-color")},
    {"border-top", Kind::Line, false, "border-top-width border-top-style border-top-color"}, {"border-right", Kind::Line, false, "border-right-width border-right-style border-right-color"},
    {"border-bottom", Kind::Line, false, "border-bottom-width border-bottom-style border-bottom-color"}, {"border-left", Kind::Line, false, "border-left-width border-left-style border-left-color"},
    {"border-image", Kind::BorderImage, true, IMAGE},
    {"border-radius", Kind::Radius, true, "border-top-left-radius border-top-right-radius border-bottom-right-radius border-bottom-left-radius"},
    {"border-block", Kind::Line, false, ENDS("border-block-", "-width") " " ENDS("border-block-", "-style") " " ENDS("border-block-", "-color")},
    {"border-inline", Kind::Line, false, ENDS("border-inline-", "-width") " " ENDS("border-inline-", "-style") " " ENDS("border-inline-", "-color")},
    {"border-block-width", Kind::Pair, true, ENDS("border-block-", "-width")}, {"border-block-style", Kind::Pair, true, ENDS("border-block-", "-style")},
    {"border-block-color", Kind::Pair, true, ENDS("border-block-", "-color")}, {"border-inline-width", Kind::Pair, true, ENDS("border-inline-", "-width")},
    {"border-inline-style", Kind::Pair, true, ENDS("border-inline-", "-style")}, {"border-inline-color", Kind::Pair, true, ENDS("border-inline-", "-color")},
    {"border-block-start", Kind::Line, false, "border-block-start-width border-block-start-style border-block-start-color"},
    {"border-block-end", Kind::Line, false, "border-block-end-width border-block-end-style border-block-end-color"},
    {"border-inline-start", Kind::Line, false, "border-inline-start-width border-inline-start-style border-inline-start-color"},
    {"border-inline-end", Kind::Line, false, "border-inline-end-width border-inline-end-style border-inline-end-color"},
    {"margin-block", Kind::Pair, true, ENDS("margin-block-", "")}, {"margin-inline", Kind::Pair, true, ENDS("margin-inline-", "")},
    {"padding-block", Kind::Pair, true, ENDS("padding-block-", "")}, {"padding-inline", Kind::Pair, true, ENDS("padding-inline-", "")},
    {"inset-block", Kind::Pair, true, ENDS("inset-block-", "")}, {"inset-inline", Kind::Pair, true, ENDS("inset-inline-", "")},
    {"scroll-margin-block", Kind::Pair, true, ENDS("scroll-margin-block-", "")}, {"scroll-margin-inline", Kind::Pair, true, ENDS("scroll-margin-inline-", "")},
    {"scroll-padding-block", Kind::Pair, true, ENDS("scroll-padding-block-", "")}, {"scroll-padding-inline", Kind::Pair, true, ENDS("scroll-padding-inline-", "")},
    {"background", Kind::Layers, false, "background-image=none background-position-x=0% background-position-y=0% background-size=auto background-repeat=repeat"
     " background-attachment=scroll background-origin=padding-box background-clip=border-box background-color"},
    {"background-position", Kind::Position, true, "background-position-x background-position-y"},
    {"mask", Kind::Layers, true, "mask-image=none mask-position=0%_0% mask-size=auto mask-repeat=repeat mask-origin=border-box mask-clip=border-box mask-composite=add mask-mode=match-source"},
    {"font", Kind::Font, true, "font-style=normal font-variant=normal font-kerning=auto font-optical-sizing=auto font-feature-settings=normal font-variation-settings=normal"
     " font-weight=normal font-stretch=normal font-size line-height=normal font-family"},
    {"font-synthesis", Kind::FontSynthesis, true, "font-synthesis-weight font-synthesis-style font-synthesis-small-caps"},
    {"outline", Kind::Line, false, "outline-color outline-style outline-width"}, {"column-rule", Kind::Line, false, "column-rule-width column-rule-style column-rule-color"},
    {"-webkit-text-stroke", Kind::Line, false, "-webkit-text-stroke-width -webkit-text-stroke-color"},
    {"list-style", Kind::Line, false, "list-style-position list-style-image list-style-type"},
    {"text-decoration", Kind::Parts, false, "text-decoration-line=none text-decoration-thickness=auto text-decoration-style=solid text-decoration-color=currentcolor"},
    {"flex", Kind::Flex, true, "flex-grow flex-shrink flex-basis"}, {"flex-flow", Kind::Parts, true, "flex-direction=row flex-wrap=nowrap"},
    {"columns", Kind::Parts, true, "column-width=auto column-count=auto"}, {"gap", Kind::Pair, true, "row-gap column-gap"}, {"overflow", Kind::Pair, true, "overflow-x overflow-y"},
    {"overscroll-behavior", Kind::Pair, true, "overscroll-behavior-x overscroll-behavior-y"},
    {"contain-intrinsic-size", Kind::Pair, true, "contain-intrinsic-width contain-intrinsic-height"},
    {"place-content", Kind::Pair, true, "align-content justify-content"}, {"place-items", Kind::Pair, true, "align-items justify-items"},
    {"place-self", Kind::Pair, true, "align-self justify-self"},
    {"grid-area", Kind::GridLine, true, "grid-row-start grid-column-start grid-row-end grid-column-end"},
    {"grid-row", Kind::GridLine, true, "grid-row-start grid-row-end"}, {"grid-column", Kind::GridLine, true, "grid-column-start grid-column-end"},
    {"grid", Kind::Grid, true, GRID_TEMPLATE " grid-auto-flow=row grid-auto-columns=auto grid-auto-rows=auto"}, {"grid-template", Kind::GridTemplate, true, GRID_TEMPLATE},
    {"animation", Kind::Animation, true, "animation-duration=auto animation-timing-function=ease animation-delay=0s animation-iteration-count=1 animation-direction=normal"
     " animation-fill-mode=none animation-play-state=running animation-name=none animation-timeline=auto animation-range-start=normal animation-range-end=normal"},
    {"animation-range", Kind::Range, true, "animation-range-start animation-range-end"},
    {"transition", Kind::Transition, true, "transition-duration=0s transition-timing-function=ease transition-delay=0s transition-property=all"},
    {"container", Kind::Container, true, "container-name container-type=normal"},
    {"text-wrap", Kind::Parts, false, "text-wrap-mode=wrap text-wrap-style=auto"}, {"white-space", Kind::WhiteSpace, false, "white-space-collapse=collapse text-wrap-mode=wrap"},
    {"text-box", Kind::TextBox, true, "text-box-trim=none text-box-edge=auto"}, {"marker", Kind::Same, true, "marker-start marker-mid marker-end"},
    {"scroll-timeline", Kind::ScrollTimeline, true, "scroll-timeline-name=none scroll-timeline-axis=block"},
    {"view-timeline", Kind::ViewTimeline, true, "view-timeline-name=none view-timeline-axis=block view-timeline-inset=auto"},
    {"position-try", Kind::PositionTry, true, "position-try-order=normal position-try-fallbacks=none"},
};

struct Tables {
    std::vector<Shorthand> all;
    std::unordered_map<std::string_view, const Shorthand*> by_name;
    std::unordered_map<std::string_view, std::vector<const Shorthand*>> by_longhand;
    Tables() {
        all.reserve(std::size(kRows));
        for (const Row& row : kRows) {
            Shorthand& s = all.emplace_back(Shorthand{row.name, row.kind, row.complete, {}, {}});
            by_name[s.name] = &s;
            for (std::string_view word : split_ws(row.longhands)) {
                const size_t eq = word.find('=');
                const std::string_view value = eq == std::string_view::npos ? std::string_view() : word.substr(eq + 1);
                s.longhands.push_back(word.substr(0, eq));
                s.defaults.push_back(value == "0%_0%" ? "0% 0%" : value);
                by_longhand[s.longhands.back()].push_back(&s);
            }
        }
    }
};
const Tables& tables() {
    static const Tables t;
    return t;
}

// Parts at the top level, without spaces around them; a slash between words is one of its own
Words split_value(std::string_view v, char sep) {
    Words out;
    size_t start = 0;
    int depth = 0;
    char quote = 0;
    const auto add = [&](size_t end) {
        const std::string_view part = trim_view(v.substr(start, end - start));
        if (!part.empty() || sep != ' ') out.push_back(part);
        start = end + 1;
    };
    for (size_t i = 0; i < v.size(); ++i) {
        const char c = v[i];
        if (c == '\\') ++i;
        else if (quote) { if (c == quote) quote = 0; }
        else if (c == '"' || c == '\'') quote = c;
        else if (c == '(' || c == '[') ++depth;
        else if (c == ')' || c == ']') depth -= depth > 0;
        else if (c == sep && depth == 0) add(i);
    }
    add(v.size());
    return out;
}

// The text from the first to the last of some words that follow each other
std::string_view joined(std::span<const std::string_view> words) {
    return words.empty() ? std::string_view() : std::string_view(words.front().data(), static_cast<size_t>(words.back().data() + words.back().size() - words.front().data()));
}

bool fits(std::string_view longhand, std::string_view value) { return is_valid_declaration(longhand, value, false); }

// Gives each run of words to the first longhand that is still free and takes it
bool match_words(std::span<const std::string_view> words, std::span<const std::string_view> longhands, Values& values) {
    for (size_t i = 0; i < words.size();) {
        size_t taken = 0;
        for (size_t run = std::min<size_t>(words.size() - i, 4); run && !taken; --run)
            for (size_t k = 0; k < longhands.size() && !taken; ++k) {
                const std::string_view text = joined(words.subspan(i, run));
                if (!values[k].empty() || is_css_wide(text) || !fits(longhands[k], text)) continue;
                values[k] = css_value_text(longhands[k], text);
                taken = run;
            }
        if (!taken) return false;
        i += taken;
    }
    return true;
}

void fill(const Shorthand& s, Values& values) {
    for (size_t i = 0; i < values.size(); ++i)
        if (values[i].empty()) values[i] = s.complete ? s.defaults[i] : std::string_view("initial");
}

bool is_horizontal(std::string_view w) { return w == "left" || w == "right"; }
bool is_vertical(std::string_view w) { return w == "top" || w == "bottom"; }

// One <position>; the words are lower case
bool split_position(std::span<const std::string_view> w, std::string& x, std::string& y) {
    std::string axis[2];
    size_t n = 0;
    bool first_is_y = false, second_is_x = false;
    for (size_t i = 0; i < w.size(); ++n) {
        if (n == 2) return false;
        (n ? second_is_x : first_is_y) = n ? is_horizontal(w[i]) : is_vertical(w[i]);
        const bool side = is_horizontal(w[i]) || is_vertical(w[i]);
        const bool offset = w.size() > 2 && side && i + 1 < w.size() && !is_horizontal(w[i + 1]) && !is_vertical(w[i + 1]) && w[i + 1] != "center";
        axis[n] = css_value_text("background-position-x", w[i]);
        if (offset) axis[n] += ' ' + css_value_text("background-position-x", w[i + 1]);
        i += 1 + offset;
    }
    if (n == 0) return false;
    if (n == 1) axis[1] = "center";
    const bool turned = first_is_y || second_is_x;
    x = std::move(axis[turned]);
    y = std::move(axis[!turned]);
    return true;
}

std::string position_text(std::string_view x, std::string_view y) {
    // An offset from a side needs one for the other axis, too
    const auto with_side = [](std::string_view v, std::string_view side) { return v == "center" || is_horizontal(v) || is_vertical(v) || v.find(' ') != std::string_view::npos ? std::string(v) : std::string(side) + ' ' + std::string(v); };
    const auto offset = [](std::string_view v) { return v.starts_with("left ") || v.starts_with("right ") || v.starts_with("top ") || v.starts_with("bottom "); };
    return offset(x) || offset(y) ? with_side(x, "left") + ' ' + with_side(y, "top") : std::string(x) + ' ' + std::string(y);
}

void append(std::string& out, std::string_view part, std::string_view between = ", ") {
    if (!out.empty()) out += between;
    out += part;
}

// A background or a mask
bool expand_layer(const Shorthand& s, const Words& words, Values& values) {
    const bool mask = s.name == "mask";
    const size_t size = mask ? 2 : 3, repeat = size + 1, origin = mask ? 4 : 6, clip = origin + 1;
    const auto span = std::span(words);
    for (size_t i = 0; i < words.size();) {
        const size_t rest = words.size() - i;
        size_t taken = 0;
        const auto take = [&](size_t at, size_t most) {
            for (size_t run = std::min(rest, most); run && !taken && values[at].empty(); --run)
                if (const std::string_view text = joined(span.subspan(i, run)); !is_css_wide(text) && fits(s.longhands[at], text)) values[at] = css_value_text(s.longhands[at], text), taken = run;
        };
        if (words[i] == "/") {
            ++i;
            if (values[1].empty()) return false;
            for (size_t run = std::min<size_t>(rest - 1, 2); run && !taken; --run)
                if (const std::string_view text = joined(span.subspan(i, run)); fits(s.longhands[size], text)) values[size] = css_value_text(s.longhands[size], text), taken = run;
            if (!taken) return false;
            i += taken;
            continue;
        }
        for (size_t run = std::min<size_t>(rest, 4); run && !taken && values[1].empty(); --run) {
            if (!fits("background-position", joined(span.subspan(i, run)))) continue;
            std::string x, y;
            if (!split_position(span.subspan(i, run), x, y)) return false;
            if (mask) values[1] = position_text(x, y);
            else values[1] = std::move(x), values[2] = std::move(y);
            taken = run;
        }
        take(0, 1);
        take(repeat, 2);
        take(origin, 1);
        take(clip, 1);
        if (!mask) take(5, 1);
        for (size_t k = clip + 1; k < values.size(); ++k) take(k, 1);
        if (!taken) return false;
        i += taken;
    }
    if (!values[origin].empty() && values[clip].empty()) values[clip] = values[origin];
    return true;
}

// Values of several layers; what no layer names is `initial` in a background
bool expand_layers(const Shorthand& s, std::string_view value, Values& values) {
    const Words layers = split_value(value, ',');
    std::vector<Values> parts;
    for (std::string_view layer : layers)
        if (!expand_layer(s, split_value(layer, ' '), parts.emplace_back(values.size()))) return false;
    for (size_t k = 0; k < values.size(); ++k) {
        if (s.longhands[k] == "background-color") {
            values[k] = parts.back()[k];
            for (size_t i = 0; i + 1 < parts.size(); ++i) if (!parts[i][k].empty()) return false;
            continue;
        }
        if (!s.complete && std::all_of(parts.begin(), parts.end(), [&](const Values& p) { return p[k].empty(); })) continue;
        for (const Values& p : parts) append(values[k], p[k].empty() ? s.defaults[k] : std::string_view(p[k]));
    }
    return true;
}

// Lists that have one entry for each comma: false if the lengths differ
bool split_lists(const std::vector<std::string_view>& values, size_t count, std::vector<Words>& lists, size_t& n) {
    n = 1;
    for (size_t k = 0; k < count; ++k) {
        lists.push_back(values[k] == "initial" ? Words{} : split_value(values[k], ','));
        if (lists[k].empty()) continue;
        if (n != 1 && lists[k].size() != n) return false;
        n = lists[k].size();
    }
    return std::all_of(lists.begin(), lists.end(), [&](const Words& l) { return l.empty() || l.size() == n; });
}

std::string layers_text(const Shorthand& s, const std::vector<std::string_view>& values) {
    const bool mask = s.name == "mask";
    const size_t size = mask ? 2 : 3, repeat = size + 1, origin = mask ? 4 : 6, clip = origin + 1, listed = mask ? values.size() : values.size() - 1;
    std::vector<Words> lists;
    size_t n = 1;
    if (!split_lists(values, listed, lists, n)) return {};
    std::string out;
    for (size_t i = 0; i < n; ++i) {
        const auto value = [&](size_t k) { return lists[k].empty() ? s.defaults[k] : lists[k][i]; };
        const auto shown = [&](size_t k) { return !lists[k].empty() && ((!mask && n == 1) || value(k) != s.defaults[k]); };
        std::string layer;
        const auto add = [&](std::string_view text) { append(layer, text, " "); };
        if (shown(0)) add(value(0));
        if (shown(1) || (!mask && shown(2)) || shown(size)) add(mask ? std::string(value(1)) : position_text(value(1), value(2)));
        if (shown(size)) (layer += " / ") += value(size);
        if (shown(repeat)) add(value(repeat));
        if (!mask && shown(5)) add(value(5));
        if (shown(origin) || shown(clip)) {
            const bool box = value(clip).ends_with("-box");
            if (box || shown(origin)) add(value(origin));
            if (!box || !mask || value(origin) != value(clip)) add(value(clip));
        }
        for (size_t k = clip + 1; k < listed; ++k) if (shown(k)) add(value(k));
        if (!mask && i + 1 == n && values[listed] != "initial") add(values[listed]);
        append(out, layer.empty() ? std::string_view("none") : std::string_view(layer));
    }
    return out;
}

bool is_ident(std::string_view w) { return !w.empty() && !is_ascii_digit(w[0]) && w[0] != '+' && (w[0] != '-' || (w.size() > 1 && !is_ascii_digit(w[1]))) && w.find(' ') == std::string_view::npos && w != "auto" && w != "span"; }
// What a line of a grid area is that was not named
std::string_view implied_line(std::span<const std::string> v, size_t i) {
    const std::string_view from = v.size() == 2 ? v[0] : v[i == 3 ? 1 : 0];
    return is_ident(from) ? from : "auto";
}

bool expand_grid_template(std::string_view value, Values& v) {
    const Words halves = split_value(value, '/');
    if (halves.size() > 2) return false;
    if (halves.size() == 2) v[1] = halves[1];
    if (halves[0].find_first_of("\"'") == std::string_view::npos) {
        v[0] = halves[0];
        return halves.size() == 2 || value == "none";
    }
    bool sized = true;
    for (std::string_view w : split_value(halves[0], ' ')) {
        if (w[0] == '"') {
            if (!sized) append(v[0], "auto", " ");
            append(v[2], w, " ");
            sized = false;
        } else if (w[0] == '[' ) {
            if (!sized) append(v[0], "auto", " "), sized = true;
            if (v[0].ends_with("]")) v[0].back() = ' ', v[0] += w.substr(1);
            else append(v[0], w, " ");
        } else {
            append(v[0], w, " ");
            sized = true;
        }
    }
    if (!sized) append(v[0], "auto", " ");
    return true;
}

std::string grid_template_text(std::string_view rows, std::string_view columns, std::string_view areas) {
    if (areas == "none") return rows == "none" && columns == "none" ? "none" : std::string(rows) + " / " + std::string(columns);
    const Words names = split_value(areas, ' ');
    std::string out;
    size_t row = 0;
    for (std::string_view w : split_value(rows, ' ')) {
        if (w.find('(') != std::string_view::npos && w.starts_with("repeat(")) return {};
        if (w[0] == '[') {
            append(out, w, " ");
            continue;
        }
        if (row >= names.size()) return {};
        append(out, names[row++], " ");
        if (w != "auto") append(out, w, " ");
    }
    if (row != names.size()) return {};
    return columns == "none" ? out : out + " / " + std::string(columns);
}

bool expand_grid(std::string_view value, Values& v) {
    const Words halves = split_value(value, '/');
    for (size_t i = 0; i < halves.size() && i < 2; ++i) {
        const Words words = split_value(halves[i], ' ');
        const auto is = [&](std::string_view w) { return std::find(words.begin(), words.end(), w) != words.end(); };
        if (!is("auto-flow")) continue;
        if (halves.size() != 2) return false;
        const bool dense = is("dense");
        v[3] = i ? (dense ? "column dense" : "column") : dense ? "dense" : "row";
        std::string tracks;
        for (std::string_view w : words) if (w != "auto-flow" && w != "dense") append(tracks, w, " ");
        v[i ? 0 : 1] = halves[1 - i];
        v[i ? 4 : 5] = std::move(tracks);
        return true;
    }
    return expand_grid_template(value, v);
}

std::string grid_text(const std::vector<std::string_view>& v) {
    const bool dense = v[3] == "dense" || v[3].ends_with(" dense");
    const auto flow = [&](std::string_view tracks) { return std::string("auto-flow") + (dense ? " dense" : "") + (tracks == "auto" ? "" : " " + std::string(tracks)); };
    if (v[3] == "row" && v[4] == "auto" && v[5] == "auto") return grid_template_text(v[0], v[1], v[2]);
    if (v[2] != "none") return {};
    if (v[3].starts_with("column")) return v[1] == "none" && v[5] == "auto" ? std::string(v[0]) + " / " + flow(v[4]) : std::string();
    return v[0] == "none" && v[4] == "auto" ? flow(v[5]) + " / " + std::string(v[1]) : std::string();
}

bool expand_font(const Shorthand& s, const Words& words, Values& v) {
    constexpr size_t kSize = 8;
    const size_t of[] = {0, 1, 6, 7};
    const auto span = std::span(words);
    size_t i = 0;
    while (i < words.size()) {
        size_t taken = words[i] == "normal";
        for (size_t run = std::min<size_t>(words.size() - i, 2); run && !taken; --run)
            for (const size_t k : of)
                if (const std::string_view text = joined(span.subspan(i, run)); !taken && v[k].empty() && !is_css_wide(text) && !text.ends_with('%') && fits(s.longhands[k], text)) v[k] = css_value_text(s.longhands[k], text), taken = run;
        if (!taken) break;
        i += taken;
    }
    if (i + 1 >= words.size() || !fits("font-size", words[i])) return false; // a font of the system
    v[kSize] = css_value_text("font-size", words[i++]);
    if (words[i] == "/") {
        if (i + 2 >= words.size()) return false;
        v[kSize + 1] = css_value_text("line-height", words[i + 1]);
        i += 2;
    }
    v[kSize + 2] = css_value_text("font-family", joined(span.subspan(i)));
    return true;
}

std::string font_text(const Shorthand& s, const std::vector<std::string_view>& v) {
    for (size_t i = 2; i < 6; ++i) if (v[i] != s.defaults[i]) return {};
    if (v[7].ends_with('%') || (v[1] != "normal" && v[1] != "small-caps")) return {};
    std::string out;
    for (const size_t i : {0, 1, 6, 7}) if (v[i] != "normal") append(out, v[i], " ");
    append(out, v[8], " ");
    if (v[9] != "normal") (out += " / ") += v[9];
    return (out += ' ') += v[10];
}

constexpr std::string_view kWhiteSpace[][3] = {{"normal", "collapse", "wrap"}, {"pre", "preserve", "nowrap"}, {"pre-wrap", "preserve", "wrap"},
    {"pre-line", "preserve-breaks", "wrap"}, {"break-spaces", "break-spaces", "wrap"}, {"nowrap", "collapse", "nowrap"}};

// The words of one place of an animation range, its offset left out if it is that of a name alone
std::string range_place(std::span<const std::string_view> w, std::string_view implied) {
    return w.size() == 2 && w[1] == implied ? std::string(w[0]) : std::string(joined(w));
}

template <class F> bool expand_list(std::string_view value, Values& values, F&& one) {
    for (std::string_view item : split_value(value, ',')) {
        Values v(values.size());
        if (!one(split_value(item, ' '), v)) return false;
        for (size_t k = 0; k < values.size(); ++k) append(values[k], v[k]);
    }
    return true;
}

bool expand(const Shorthand& s, std::string_view value, Values& v) {
    const auto words = [&] { return split_value(value, ' '); };
    const auto text_of = [&](size_t i, std::string_view text) { return css_value_text(s.longhands[i], text); };
    switch (s.kind) {
    case Kind::Sides: {
        const Words w = words();
        static constexpr size_t kFrom[4][4] = {{0, 0, 0, 0}, {0, 1, 0, 1}, {0, 1, 2, 1}, {0, 1, 2, 3}};
        if (w.empty() || w.size() > 4) return false;
        for (size_t i = 0; i < 4; ++i) v[i] = text_of(i, w[kFrom[w.size() - 1][i]]);
        return true;
    }
    case Kind::Pair: {
        Words w = words(), pair;
        for (size_t i = 0; i < w.size(); ++i) { // words that belong to the next one
            const bool two = i + 1 < w.size() && ((w[i] == "auto" && s.name == "contain-intrinsic-size") || w[i] == "first" || w[i] == "last" || w[i] == "safe" || w[i] == "unsafe" || w[i] == "legacy" || w[i + 1] == "legacy");
            pair.push_back(two ? joined(std::span(w).subspan(i, 2)) : w[i]);
            i += two;
        }
        if (pair.size() == 1 && !fits(s.longhands[0], pair[0]) && w.size() == 2) pair = w;
        if (pair.empty() || pair.size() > 2) return false;
        v[0] = text_of(0, pair[0]);
        v[1] = text_of(1, pair.back());
        if (pair.size() == 1 && s.name == "place-content" && v[0].ends_with("baseline")) v[1] = "start";
        return true;
    }
    case Kind::Line: {
        // Sides have the same width, style and color
        const size_t sides = s.name == "border" ? 4 : s.longhands.size() == 6 ? 2 : 1, parts = s.name == "border" ? 3 : s.longhands.size() / sides;
        Words of;
        for (size_t i = 0; i < parts; ++i) of.push_back(s.longhands[i * sides]);
        Values one(parts);
        const bool list = s.name == "list-style";
        if (list) std::swap(of[1], of[2]); // `none` is the type first, and then the image
        if (!match_words(words(), of, one)) return false;
        if (list) std::swap(one[1], one[2]);
        for (size_t i = 0; i < parts * sides; ++i) v[i] = one[i / sides];
        return true;
    }
    case Kind::Parts: return match_words(words(), s.longhands, v);
    case Kind::Radius: {
        const Words halves = split_value(value, '/');
        if (halves.size() > 2) return false;
        static const Shorthand& margin = *find_shorthand("margin");
        Values h(4), w(4);
        if (!expand(margin, halves[0], h) || !expand(margin, halves.back(), w)) return false;
        for (size_t i = 0; i < 4; ++i) v[i] = h[i] == w[i] ? h[i] : h[i] + ' ' + w[i];
        return true;
    }
    case Kind::BorderImage: {
        size_t at = 1;
        for (std::string_view w : words()) {
            if (w == "/") { if (++at > 3) return false; continue; }
            const bool number = is_ascii_digit(w[0]) || w[0] == '.' || w[0] == '+' || w == "fill" || (at > 1 && (w == "auto" || w.ends_with(")")));
            const size_t k = number ? at : fits("border-image-repeat", w) ? 4 : 0;
            if (k == 0 && !v[0].empty()) return false;
            append(v[k], text_of(k, w), " ");
        }
        return true;
    }
    case Kind::Layers: return expand_layers(s, value, v);
    case Kind::Position:
        return expand_list(value, v, [](const Words& w, Values& one) { return split_position(w, one[0], one[1]); });
    case Kind::Transition:
    case Kind::Animation: {
        const size_t listed = s.kind == Kind::Animation ? 8 : 4;
        Values lists(listed);
        const bool ok = expand_list(value, lists, [&](const Words& w, Values& one) {
            if (!match_words(w, std::span(s.longhands).first(listed), one)) return false;
            for (size_t k = 0; k < listed; ++k) if (one[k].empty()) one[k] = s.defaults[k];
            return true;
        });
        std::move(lists.begin(), lists.end(), v.begin());
        return ok;
    }
    case Kind::Font: return expand_font(s, words(), v);
    case Kind::Flex: {
        if (value == "none" || value == "auto") {
            v = {value == "none" ? "0" : "1", value == "none" ? "0" : "1", "auto"};
            return true;
        }
        size_t numbers = 0;
        for (std::string_view w : words()) {
            const bool number = fits("flex-grow", w) && numbers < 2;
            if (!number && !v[2].empty()) return false;
            v[number ? numbers++ : 2] = text_of(number ? 0 : 2, w);
        }
        for (std::string& one : v) if (one.empty()) one = &one == &v[2] ? "0%" : "1";
        return true;
    }
    case Kind::GridLine: {
        const Words lines = split_value(value, '/');
        if (lines.size() > v.size()) return false;
        for (size_t i = 0; i < v.size(); ++i) v[i] = i < lines.size() ? lines[i] : implied_line(v, i);
        return true;
    }
    case Kind::GridTemplate: return expand_grid_template(value, v);
    case Kind::Grid: return expand_grid(value, v);
    case Kind::Container: {
        const Words halves = split_value(value, '/');
        if (halves.size() > 2) return false;
        for (size_t i = 0; i < halves.size(); ++i) v[i] = text_of(i, halves[i]);
        return true;
    }
    case Kind::WhiteSpace:
        for (const auto& [name, collapse, mode] : kWhiteSpace) if (value == name) { v = {std::string(collapse), std::string(mode)}; return true; }
        return match_words(words(), s.longhands, v);
    case Kind::TextBox:
        if (value == "normal") return true;
        if (!match_words(words(), s.longhands, v)) return false;
        if (v[0].empty()) v[0] = "trim-both";
        return true;
    case Kind::FontSynthesis:
        v.assign(3, "none");
        if (value == "none") return true;
        for (std::string_view w : words()) v[w == "weight" ? 0 : w == "style" ? 1 : 2] = "auto";
        return true;
    case Kind::Range:
        return expand_list(value, v, [](const Words& w, Values& one) {
            const auto is_name = [](std::string_view word) { return is_ascii_alpha(word[0]) && word.find('(') == std::string_view::npos && word != "normal"; };
            const size_t first = is_name(w[0]) && w.size() > 1 && !is_name(w[1]) && w[1] != "normal" ? 2 : 1;
            one[0] = range_place(std::span(w).first(first), "0%");
            one[1] = w.size() > first ? range_place(std::span(w).subspan(first), "100%") : is_name(w[0]) ? std::string(w[0]) : "normal";
            return w.size() <= first + 2;
        });
    case Kind::ScrollTimeline:
    case Kind::ViewTimeline:
        return expand_list(value, v, [&](const Words& w, Values& one) {
            one[0] = w[0];
            if (!match_words(std::span(w).subspan(1), s.longhands, one)) return false;
            for (size_t k = 0; k < one.size(); ++k) if (one[k].empty()) one[k] = s.defaults[k];
            return true;
        });
    case Kind::PositionTry: {
        const size_t space = value.find(' ');
        const bool order = fits(s.longhands[0], value.substr(0, space)) && value != "none";
        if (order) v[0] = value.substr(0, space);
        if (!order || space != std::string_view::npos) v[1] = order ? value.substr(space + 1) : value;
        return true;
    }
    case Kind::Same: std::fill(v.begin(), v.end(), value); return true;
    }
    return false;
}

std::string sides_text(const Values& v) {
    const size_t n = v[3] != v[1] ? 4 : v[2] != v[0] ? 3 : v[1] != v[0] ? 2 : 1;
    std::string out;
    for (size_t i = 0; i < n; ++i) append(out, v[i], " ");
    return out;
}

} // namespace

bool is_css_wide(std::string_view v) {
    for (std::string_view w : {"inherit", "initial", "unset", "revert", "revert-layer"}) if (ascii_ieq(v, w)) return true;
    return false;
}

const Shorthand* find_shorthand(std::string_view name) {
    const auto& names = tables().by_name;
    const auto it = names.find(name);
    return it == names.end() ? nullptr : it->second;
}

const std::vector<const Shorthand*>& shorthands_of(std::string_view longhand) {
    static const std::vector<const Shorthand*> none;
    const auto& names = tables().by_longhand;
    const auto it = names.find(longhand);
    return it == names.end() ? none : it->second;
}

bool expand_shorthand(const Shorthand& s, std::string_view value, Values& values) {
    values.assign(s.longhands.size(), {});
    if (is_css_wide(value)) {
        values.assign(s.longhands.size(), ascii_lower(value));
        return true;
    }
    if (!expand(s, value, values)) return false;
    fill(s, values);
    return std::none_of(values.begin(), values.end(), [](const std::string& v) { return v.empty(); });
}

std::string shorthand_text(const Shorthand& s, const std::vector<std::string_view>& v) {
    if (is_css_wide(v[0]) && std::all_of(v.begin(), v.end(), [&](std::string_view one) { return one == v[0]; })) return std::string(v[0]);
    for (std::string_view one : v) if (is_css_wide(one) && (s.complete || one != "initial")) return {};
    const auto same = [&](size_t from, size_t n) { return std::all_of(v.begin() + static_cast<std::ptrdiff_t>(from), v.begin() + static_cast<std::ptrdiff_t>(from + n), [&](std::string_view one) { return one == v[from]; }); };
    std::string out;
    switch (s.kind) {
    case Kind::Sides: return sides_text(Values(v.begin(), v.end()));
    case Kind::Pair:
        if (s.name == "place-content" && v[0].ends_with("baseline")) return v[1] == "start" ? std::string(v[0]) : std::string(v[0]) + ' ' + std::string(v[1]);
        return v[0] == v[1] ? std::string(v[0]) : std::string(v[0]) + ' ' + std::string(v[1]);
    case Kind::Line: {
        const bool border = s.name == "border";
        const size_t sides = border ? 4 : v.size() == 6 ? 2 : 1, parts = border ? 3 : v.size() / sides;
        for (size_t i = parts * sides; i < v.size(); ++i) if (v[i] != "initial" && v[i] != s.defaults[i]) return {};
        for (size_t i = 0; i < parts; ++i) {
            if (!same(i * sides, sides)) return {};
            if (v[i * sides] != "initial") append(out, v[i * sides], " ");
        }
        return out;
    }
    case Kind::Parts:
        for (size_t i = 0; i < v.size(); ++i) if (v[i] != "initial" && v[i] != s.defaults[i]) append(out, v[i], " ");
        return out.empty() ? std::string(s.defaults[0]) : out;
    case Kind::Radius: {
        Values h(4), w(4);
        for (size_t i = 0; i < 4; ++i) {
            const Words both = split_value(v[i], ' ');
            h[i] = both.front();
            w[i] = both.back();
        }
        return h == w ? sides_text(h) : sides_text(h) + " / " + sides_text(w);
    }
    case Kind::BorderImage:
        for (size_t i = 0; i < v.size(); ++i) append(out, v[i], i == 2 || i == 3 ? " / " : " ");
        return out;
    case Kind::Layers: return layers_text(s, v);
    case Kind::Position:
    case Kind::Transition:
    case Kind::Animation:
    case Kind::Range:
    case Kind::ScrollTimeline:
    case Kind::ViewTimeline: {
        const size_t listed = s.kind == Kind::Animation ? 8 : v.size();
        for (size_t i = listed; i < v.size(); ++i) if (v[i] != s.defaults[i]) return {};
        std::vector<Words> lists;
        size_t n = 1;
        if (!split_lists(v, listed, lists, n)) return {};
        for (size_t i = 0; i < n; ++i) {
            std::string one;
            const auto add = [&](size_t k) { append(one, lists[k][i], " "); };
            const auto differs = [&](size_t k) { return lists[k][i] != s.defaults[k]; };
            if (s.kind == Kind::Position) {
                one = position_text(lists[0][i], lists[1][i]);
            } else if (s.kind == Kind::Animation) {
                for (size_t k = 0; k < listed; ++k) add(k);
            } else if (s.kind == Kind::Transition) {
                if (differs(3)) add(3);
                if (differs(0) || differs(2)) add(0);
                if (differs(1)) add(1);
                if (differs(2)) add(2);
                if (one.empty()) one = "all";
            } else if (s.kind == Kind::Range) {
                const std::string_view start = lists[0][i], end = lists[1][i], name = start.substr(0, start.find(' '));
                one = start;
                if (end != (is_ascii_alpha(name[0]) && name != "normal" && name.find('(') == std::string_view::npos ? name : "normal")) add(1);
            } else {
                add(0);
                for (size_t k = 1; k < listed; ++k) if (differs(k)) add(k);
            }
            append(out, one);
        }
        return out;
    }
    case Kind::Font: return font_text(s, v);
    case Kind::Flex: return std::string(v[0]) + ' ' + std::string(v[1]) + ' ' + std::string(v[2]);
    case Kind::GridLine: {
        const Values lines(v.begin(), v.end());
        size_t n = lines.size();
        while (n > 1 && lines[n - 1] == implied_line(lines, n - 1)) --n;
        for (size_t i = 0; i < n; ++i) append(out, lines[i], " / ");
        return out;
    }
    case Kind::GridTemplate: return grid_template_text(v[0], v[1], v[2]);
    case Kind::Grid: return grid_text(v);
    case Kind::Container: return v[1] == "normal" ? std::string(v[0]) : std::string(v[0]) + " / " + std::string(v[1]);
    case Kind::WhiteSpace: {
        const std::string_view collapse = v[0] == "initial" ? s.defaults[0] : v[0], mode = v[1] == "initial" ? s.defaults[1] : v[1];
        for (const auto& row : kWhiteSpace) if (row[1] == collapse && row[2] == mode) return std::string(row[0]);
        return std::string(collapse) + ' ' + std::string(mode);
    }
    case Kind::TextBox:
        if (v[1] == "auto") return v[0] == "none" ? "normal" : std::string(v[0]);
        return v[0] == "trim-both" ? std::string(v[1]) : std::string(v[0]) + ' ' + std::string(v[1]);
    case Kind::FontSynthesis:
        for (size_t i = 0; i < 3; ++i) if (v[i] == "auto") append(out, i == 0 ? "weight" : i == 1 ? "style" : "small-caps", " ");
        return out.empty() ? "none" : out;
    case Kind::PositionTry:
        return v[0] == s.defaults[0] ? std::string(v[1]) : std::string(v[0]) + ' ' + std::string(v[1]);
    case Kind::Same: return same(0, v.size()) ? std::string(v[0]) : std::string();
    }
    return {};
}

} // namespace brwsr
