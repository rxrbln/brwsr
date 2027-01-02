// CSS3/4 cascade, inheritance, calc(), logical properties, floats, and UA stylesheet
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "css/style.h"
#include "core/text.h"
#include "css/grammar.h"
#include "css/invalidation.h"
#include "css/rule_text.h"
#include "core/css_math.h"
#include "core/str.h"
#include "core/url.h"
#include "gfx/path_raster.h"

#include <algorithm>
#include <array>
#include <limits>
#include <cmath>
#include <deque>
#ifndef BRWSR_KRNL
#include <mutex>
#endif

namespace brwsr {

static bool is_value_of(const GrammarType& type, std::string_view s);

namespace {

// Zero-allocation ASCII case-insensitive substring check
bool ascii_icontains(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) return true;
    if (haystack.size() < needle.size()) return false;
    const char first_lo = ascii_lower_char(needle[0]);
    const size_t limit = haystack.size() - needle.size();
    for (size_t i = 0; i <= limit; ++i) {
        if (ascii_lower_char(haystack[i]) == first_lo) {
            bool ok = true;
            for (size_t j = 1; j < needle.size(); ++j) {
                if (ascii_lower_char(haystack[i + j]) != ascii_lower_char(needle[j])) {
                    ok = false;
                    break;
                }
            }
            if (ok) return true;
        }
    }
    return false;
}

// Stack-backed small token container (avoids heap allocations for declarations with <= N tokens)
template <size_t N = 8>
struct SmallTokens {
    std::string_view inline_buf[N];
    size_t count = 0;
    std::vector<std::string_view> overflow;

    void push_back(std::string_view sv) {
        if (overflow.empty()) {
            if (count < N) {
                inline_buf[count++] = sv;
                return;
            }
            overflow.reserve(N * 2);
            overflow.insert(overflow.end(), inline_buf, inline_buf + N);
        }
        overflow.push_back(sv);
    }
    bool empty() const { return overflow.empty() ? (count == 0) : overflow.empty(); }
    size_t size() const { return overflow.empty() ? count : overflow.size(); }
    std::string_view operator[](size_t idx) const { return overflow.empty() ? inline_buf[idx] : overflow[idx]; }
    const std::string_view* begin() const { return overflow.empty() ? inline_buf : overflow.data(); }
    const std::string_view* end() const { return overflow.empty() ? (inline_buf + count) : (overflow.data() + overflow.size()); }
};

std::string_view background_part(PropId pid);
std::vector<std::string_view> split_top_level(std::string_view s, char sep);
void copy_mask_property(FillStyle& to, const FillStyle& from, std::string_view name);
bool parse_length(std::string_view raw, Length& out, float font_px = 16.0f, float root_px = 16.0f, float vw = 1280.0f, float vh = 800.0f);

// What cqw and cqh refer to while the styles of an element are computed
struct MatchedDecl;
struct ContainerUnits {
    const void* walker;
    const Node* node;
    const ComputedStyle* own;
    void (*sizes)(const ContainerUnits& u, float& w, float& h);
    // For lh: the style that is being computed, and its declarations except while they set the line height
    const ComputedStyle* style = nullptr;
    const ComputedStyle* parent = nullptr;
    const std::vector<MatchedDecl>* rules = nullptr;
};
#ifndef BRWSR_KRNL
thread_local const ContainerUnits* g_container_units = nullptr;
#else
const ContainerUnits* g_container_units = nullptr;
#endif

struct ContainerUnitsScope {
    const ContainerUnits* outer;
    explicit ContainerUnitsScope(const ContainerUnits* u) : outer(std::exchange(g_container_units, u)) {}
    ~ContainerUnitsScope() { g_container_units = outer; }
    ContainerUnitsScope(const ContainerUnitsScope&) = delete;
    ContainerUnitsScope& operator=(const ContainerUnitsScope&) = delete;
};

// Whether a property takes lengths and no numbers, and is on the list of the unitless length quirk (Quirks Mode 3.2)
enum class LengthUse : uint8_t { Other, Length, Quirky };
LengthUse length_use(PropId id) {
    using P = PropId;
    switch (id) {
    case P::Width: case P::Height: case P::MinWidth: case P::MaxWidth: case P::MinHeight: case P::MaxHeight:
    case P::Top: case P::Right: case P::Bottom: case P::Left:
    case P::Margin: case P::MarginTop: case P::MarginRight: case P::MarginBottom: case P::MarginLeft:
    case P::Padding: case P::PaddingTop: case P::PaddingRight: case P::PaddingBottom: case P::PaddingLeft:
    case P::BorderWidth: case P::BorderTopWidth: case P::BorderRightWidth: case P::BorderBottomWidth: case P::BorderLeftWidth:
    case P::BorderSpacing: case P::BackgroundPosition: case P::FontSize: case P::LetterSpacing: case P::WordSpacing: case P::TextIndent: case P::VerticalAlign:
        return LengthUse::Quirky;
    case P::InlineSize: case P::BlockSize: case P::MinInlineSize: case P::MaxInlineSize: case P::MinBlockSize: case P::MaxBlockSize:
    case P::Inset: case P::InsetInline: case P::InsetBlock: case P::InsetBlockStart: case P::InsetInlineEnd: case P::InsetBlockEnd: case P::InsetInlineStart:
    case P::MarginInline: case P::MarginBlock: case P::MarginBlockStart: case P::MarginInlineEnd: case P::MarginBlockEnd: case P::MarginInlineStart:
    case P::PaddingInline: case P::PaddingBlock: case P::PaddingBlockStart: case P::PaddingInlineEnd: case P::PaddingBlockEnd: case P::PaddingInlineStart:
    case P::Border: case P::BorderTop: case P::BorderRight: case P::BorderBottom: case P::BorderLeft:
    case P::BorderBlock: case P::BorderInline: case P::BorderBlockStart: case P::BorderInlineEnd: case P::BorderBlockEnd: case P::BorderInlineStart:
    case P::BorderBlockWidth: case P::BorderBlockStartWidth: case P::BorderBlockEndWidth: case P::BorderInlineWidth: case P::BorderInlineStartWidth: case P::BorderInlineEndWidth:
    case P::BorderStartStartRadius: case P::BorderStartEndRadius: case P::BorderEndStartRadius: case P::BorderEndEndRadius:
    case P::BorderRadius: case P::BorderTopLeftRadius: case P::BorderTopRightRadius: case P::BorderBottomLeftRadius: case P::BorderBottomRightRadius:
    case P::Outline: case P::OutlineWidth: case P::OutlineOffset: case P::TransformOrigin: case P::ObjectPosition:
    case P::BackgroundSize: case P::BackgroundPositionX: case P::BackgroundPositionY: case P::TextDecorationThickness: case P::TextUnderlineOffset:
    case P::WebkitTextStroke: case P::WebkitTextStrokeWidth:
    case P::Gap: case P::RowGap: case P::ColumnGap: case P::ColumnWidth: case P::ColumnRule: case P::ColumnRuleWidth:
    case P::ScrollPadding: case P::ScrollPaddingTop: case P::ScrollPaddingRight: case P::ScrollPaddingBottom: case P::ScrollPaddingLeft: case P::ScrollPaddingBlock: case P::ScrollPaddingInline:
    case P::ScrollMargin: case P::ScrollMarginTop: case P::ScrollMarginRight: case P::ScrollMarginBottom: case P::ScrollMarginLeft: case P::ScrollMarginBlock: case P::ScrollMarginInline:
        return LengthUse::Length;
    default: return LengthUse::Other;
    }
}

// Whether a number other than 0 stands in the value without a unit, outside of functions
bool has_plain_number(std::string_view v) {
    int depth = 0;
    for (size_t i = 0; i < v.size();) {
        const char c = v[i];
        float n = 0.0f;
        const size_t len = depth == 0 && (is_ascii_digit(c) || c == '.' || c == '-' || c == '+') ? scan_css_number(v.substr(i), n) : 0;
        if (len > 0 && n != 0.0f && (i + len == v.size() || is_ascii_space(v[i + len]) || v[i + len] == ',' || v[i + len] == '/')) return true;
        if (len > 0) i += len;
        while (i < v.size() && !is_ascii_space(v[i]) && v[i] != ',' && v[i] != '/' && v[i] != '(' && v[i] != ')') ++i;
        if (i < v.size()) depth += v[i] == '(' ? 1 : v[i] == ')' ? -1 : 0;
        ++i;
    }
    return false;
}

#ifndef BRWSR_KRNL
thread_local bool g_unitless_px = false;
thread_local float g_final_font_px = -1.0f; // of the element, when `font` runs again for its other parts
#else
bool g_unitless_px = false;
float g_final_font_px = -1.0f;
#endif

// CSS Viewport 1: what lengths are multiplied with that do not come from the font of the element
#ifndef BRWSR_KRNL
thread_local float g_length_scale = 1.0f;
#else
float g_length_scale = 1.0f;
#endif

// The fonts that ch, ex, cap and ic are measured in, and the style with them; null: the one that is being computed
struct UnitFont {
    const MediaEnv* env;
    const ComputedStyle* style;
};
#ifndef BRWSR_KRNL
thread_local const UnitFont* g_unit_font = nullptr;
#else
const UnitFont* g_unit_font = nullptr;
#endif

struct UnitFontScope {
    const UnitFont* outer;
    explicit UnitFontScope(const UnitFont* f) : outer(std::exchange(g_unit_font, f)) {}
    ~UnitFontScope() { g_unit_font = outer; }
    UnitFontScope(const UnitFontScope&) = delete;
    UnitFontScope& operator=(const UnitFontScope&) = delete;
};

struct LengthScale {
    float outer;
    explicit LengthScale(float zoom) : outer(std::exchange(g_length_scale, zoom)) {}
    ~LengthScale() { g_length_scale = outer; }
    LengthScale(const LengthScale&) = delete;
    LengthScale& operator=(const LengthScale&) = delete;
};

// While it exists a number without a unit is a length in px
struct UnitlessScope {
    bool outer;
    explicit UnitlessScope(bool on) : outer(std::exchange(g_unitless_px, on)) {}
    ~UnitlessScope() { g_unitless_px = outer; }
    UnitlessScope(const UnitlessScope&) = delete;
    UnitlessScope& operator=(const UnitlessScope&) = delete;
};

// A length in cqw, cqh, cqi, cqb, cqmin or cqmax; of the window outside of a container
bool container_length(std::string_view unit, float v, float vw, float vh, float& px) {
    if (!ascii_istarts_with(unit, "cq")) return false;
    unit.remove_prefix(2);
    if (g_container_units) g_container_units->sizes(*g_container_units, vw, vh);
    if (ascii_ieq(unit, "w") || ascii_ieq(unit, "i")) px = vw;
    else if (ascii_ieq(unit, "h") || ascii_ieq(unit, "b")) px = vh;
    else if (ascii_ieq(unit, "min")) px = std::min(vw, vh);
    else if (ascii_ieq(unit, "max")) px = std::max(vw, vh);
    else return false;
    px *= v * 0.01f;
    return true;
}

constexpr float kLineHeightGuess = 1.15f; // of `normal`, as the cascade has no fonts
float line_unit(float font_px, float root_px, float vw, float vh);
bool glyph_units(float font_px, float root_px, float vw, float vh, GlyphUnits& out);

// Multiplies the value to get px. False if it is no unit of a length
bool length_unit(std::string_view unit, float font_px, float root_px, float vw, float vh, double& value) {
    const auto by_font = [&](double px) { value *= px; return true; };
    const auto times = [&](double px) { return by_font(px * g_length_scale); };
    const auto is = [&](std::string_view u) { return ascii_ieq(unit, u); };
    if (is("px")) return times(1.0);
    if (is("em")) return by_font(font_px);
    if (is("rem")) return times(root_px);
    if (float px = 0.0f; container_length(unit, 1.0f, vw, vh, px)) return times(px);
    std::string_view view = unit; // small, large and dynamic ones are the same here
    if (view.size() > 2 && ascii_ieq(view.substr(1, 1), "v") && (ascii_ieq(view.substr(0, 1), "s") || ascii_ieq(view.substr(0, 1), "l") || ascii_ieq(view.substr(0, 1), "d"))) view.remove_prefix(1);
    if (ascii_ieq(view, "vw") || ascii_ieq(view, "vi")) return times(vw * 0.01);
    if (ascii_ieq(view, "vh") || ascii_ieq(view, "vb")) return times(vh * 0.01);
    if (ascii_ieq(view, "vmin")) return times(std::min(vw, vh) * 0.01);
    if (ascii_ieq(view, "vmax")) return times(std::max(vw, vh) * 0.01);
    if (is("pt")) return times(96.0 / 72.0);
    if (is("pc")) return times(16.0);
    if (is("in")) return times(96.0);
    if (is("cm")) return times(96.0 / 2.54);
    if (is("mm")) return times(96.0 / 25.4);
    if (is("q")) return times(96.0 / 101.6);
    if (is("lh")) return by_font(line_unit(font_px, root_px, vw, vh));
    if (is("rlh")) return times(root_px * kLineHeightGuess);
    struct GlyphUnit { std::string_view name; double part; float GlyphUnits::*size; }; // `part` is that of an ordinary font
    static constexpr GlyphUnit kGlyphUnits[] = {{"ch", 0.556, &GlyphUnits::ch}, {"ex", 0.52, &GlyphUnits::ex}, {"cap", 0.7, &GlyphUnits::cap}, {"ic", 1.0, &GlyphUnits::ic}};
    for (const auto& [name, part, size] : kGlyphUnits) {
        if (is(name)) {
            GlyphUnits units;
            return by_font(glyph_units(font_px, root_px, vw, vh, units) ? units.*size : font_px * part);
        }
        if (unit.size() == name.size() + 1 && ascii_ieq(unit.substr(0, 1), "r") && ascii_ieq(unit.substr(1), name)) return times(root_px * part);
    }
    return false;
}

// While it exists the lengths within numbers are those of an element
struct NumberUnits : CssNumberUnits {
    float font_px, root_px, vw, vh;
    const CssNumberUnits* const outer;
    NumberUnits(float font, float root, float w, float h)
        : CssNumberUnits{[](const CssNumberUnits& u, std::string_view unit, double& value) {
              const NumberUnits& n = static_cast<const NumberUnits&>(u);
              return length_unit(unit, n.font_px, n.root_px, n.vw, n.vh, value);
          }}, font_px(font), root_px(root), vw(w), vh(h), outer(std::exchange(g_css_number_units, this)) {}
    ~NumberUnits() { g_css_number_units = outer; }
    NumberUnits(const NumberUnits&) = delete;
    NumberUnits& operator=(const NumberUnits&) = delete;
};

bool has_matching_outer_paren(std::string_view s, size_t open_pos) {
    if (open_pos >= s.size() || s[open_pos] != '(' || s.back() != ')') return false;
    int d = 0;
    for (size_t i = open_pos; i < s.size(); ++i) {
        if (s[i] == '(') ++d;
        else if (s[i] == ')') {
            --d;
            if (d == 0) return i + 1 == s.size();
        }
    }
    return false;
}

bool parse_length(std::string_view raw, Length& out, float font_px, float root_px, float vw, float vh) {
    std::string_view s = trim_view(raw);
    if (s.empty()) return false;
    if (ascii_istarts_with(s, "-webkit-") && (s.ends_with("-content") || ascii_istarts_with(s.substr(8), "calc("))) s.remove_prefix(8);
    if (ascii_ieq(s, "auto") || ascii_ieq(s, "none") || ascii_ieq(s, "initial") ||
        ascii_ieq(s, "unset") || ascii_ieq(s, "revert") || ascii_ieq(s, "revert-layer")) {
        out = Length::auto_len();
        return true;
    }
    if (ascii_ieq(s, "max-content")) {
        out = Length::max_content();
        return true;
    }
    if (ascii_ieq(s, "min-content")) {
        out = Length::min_content();
        return true;
    }
    if (ascii_ieq(s, "fit-content") || (ascii_istarts_with(s, "fit-content(") && s.back() == ')')) {
        out = Length::fit_content();
        return true;
    }
    if (s == "0") {
        out = Length::px(0.0f);
        return true;
    }
    const CssLengthUnit to_px = [&](std::string_view unit, double& value) { return length_unit(unit, font_px, root_px, vw, vh, value); };
    if (is_math_function(s) && has_matching_outer_paren(s, s.find('('))) {
        CssLength l;
        if (!parse_css_length(s, to_px, l) || (l.number && !g_unitless_px)) return false;
        if (!l.ops.empty()) out = Length::math_expr(std::move(l.ops));
        else out = l.percent == 0.0 ? Length::px(limit_length(static_cast<float>(l.px))) : Length::calc(limit_length(static_cast<float>(l.percent)), limit_length(static_cast<float>(l.px)));
        return true;
    }

    float v = 0.0f;
    const size_t u = scan_css_number(s, v);
    if (u == 0) return false;
    v = limit_length(v);
    const std::string_view unit = s.substr(u);
    if (unit.empty() && v != 0.0f && !g_unitless_px) return false;
    if (unit.empty()) out = Length::px(v * g_length_scale);
    else if (unit == "%") out = Length::pct(v);
    else if (ascii_ieq(unit, "em")) out = {v, 0, Length::Unit::Em};
    else if (ascii_ieq(unit, "rem")) out = {v * g_length_scale, 0, Length::Unit::Rem};
    else if (ascii_ieq(unit, "vw")) out = {v * g_length_scale, 0, Length::Unit::Vw};
    else if (ascii_ieq(unit, "vh")) out = {v * g_length_scale, 0, Length::Unit::Vh};
    else if (ascii_ieq(unit, "fr")) out = {v, 0, Length::Unit::Fr};
    else {
        double px = v;
        if (!to_px(unit, px)) return false;
        out = Length::px(limit_length(static_cast<float>(px)));
    }
    return true;
}

SmallTokens<8> split_css_tokens(std::string_view val) {
    SmallTokens<8> out;
    size_t i = 0, n = val.size();
    while (i < n) {
        while (i < n && is_ascii_space(val[i])) ++i;
        if (i >= n) break;
        size_t start = i;
        int p = 0;
        char q = 0;
        while (i < n && (!is_ascii_space(val[i]) || p > 0 || q)) {
            char c = val[i++];
            if (q) { if (c == '\\' && i < n) ++i; else if (c == q) q = 0; }
            else if (c == '"' || c == '\'') q = c;
            else if (c == '\\' && i < n) ++i;
            else if (c == '(') ++p;
            // A function ends its token, also without a space: url(a)no-repeat
            else if (c == ')' && p > 0 && --p == 0 && i < n && (is_ascii_alpha(val[i]) || is_ascii_digit(val[i]) || val[i] == '-' || val[i] == '#' || val[i] == '"' || val[i] == '\'')) break;
        }
        out.push_back(val.substr(start, i - start));
    }
    return out;
}

float parse_px_val(std::string_view raw, float font_px, float root_px, float vw, float vh, float fallback = 0.0f) {
    Length l;
    if (!parse_length(raw, l, font_px, root_px, vw, vh) || l.is_auto()) return fallback;
    return l.resolve(0.0f, font_px, root_px, vw, vh);
}

void parse_edges(std::string_view val, Edges& e, float font_px, float root_px, float vw, float vh) {
    auto toks = split_css_tokens(val);
    Length v[4];
    int cnt = 0;
    for (auto t : toks)
        if (cnt == 4 || !parse_length(t, v[cnt++], font_px, root_px, vw, vh)) return;
    if (cnt == 1) e.top = e.right = e.bottom = e.left = v[0];
    else if (cnt == 2) { e.top = e.bottom = v[0]; e.right = e.left = v[1]; }
    else if (cnt == 3) { e.top = v[0]; e.right = e.left = v[1]; e.bottom = v[2]; }
    else if (cnt == 4) { e.top = v[0]; e.right = v[1]; e.bottom = v[2]; e.left = v[3]; }
}

bool parse_color_or_current(std::string_view tok, const CssColor& current_color, CssColor& out) {
    return parse_css_color_with_current(tok, current_color, out);
}

void set_container_type(ComputedStyle& st, std::string_view val) {
    st.container_type = ContainerType::Normal;
    for (std::string_view tok : split_css_tokens(val)) {
        if (ascii_ieq(tok, "size")) st.container_type = ContainerType::Size;
        else if (ascii_ieq(tok, "inline-size")) st.container_type = ContainerType::InlineSize;
    }
}

void set_transition_name(ComputedStyle& st, std::string_view val, PropId pid) {
    TransitionName t = st.transition_name ? *st.transition_name : TransitionName{};
    if (ascii_ieq(val, "none")) val = {};
    if (pid == PropId::ViewTransitionClass) {
        t.classes.clear();
        for (const std::string_view c : split_css_tokens(val)) t.classes.push_back(unescape_css_string(c));
    } else {
        t.name = ascii_ieq(val, TransitionName::kMatchElement) ? std::string(TransitionName::kMatchElement) : unescape_css_string(val);
    }
    st.transition_name = t == TransitionName{} ? nullptr : std::make_shared<const TransitionName>(std::move(t));
}

void set_container_names(ComputedStyle& st, std::string_view val) {
    std::vector<std::string> names;
    if (!ascii_ieq(val, "none")) for (std::string_view tok : split_css_tokens(val)) names.emplace_back(tok);
    st.container_names = names.empty() ? nullptr : std::make_shared<const std::vector<std::string>>(std::move(names));
}

// scroll-snap-* and overscroll-behavior; an unknown value is the initial one
void set_scroll_words(ComputedStyle& st, PropId pid, std::string_view val) {
    ScrollStyle s = st.scroll ? *st.scroll : ScrollStyle{};
    const auto toks = split_css_tokens(val);
    const auto is = [&](size_t i, std::string_view word) { return !toks.empty() && ascii_ieq(toks[std::min(i, toks.size() - 1)], word); };
    const auto align = [&](size_t i) { return is(i, "start") ? SnapAlign::Start : is(i, "end") ? SnapAlign::End : is(i, "center") ? SnapAlign::Center : SnapAlign::None; };
    const auto over = [&](size_t i) { return is(i, "contain") ? Overscroll::Contain : is(i, "none") ? Overscroll::None : Overscroll::Auto; };
    switch (pid) {
    case PropId::ScrollSnapType:
        s.snap_x = is(0, "x") || is(0, "inline") || is(0, "both");
        s.snap_y = is(0, "y") || is(0, "block") || is(0, "both");
        s.snap_always = toks.size() > 1 && is(1, "mandatory");
        break;
    case PropId::ScrollSnapAlign: s.snap_block = align(0), s.snap_inline = align(1); break;
    case PropId::ScrollSnapStop: s.snap_stop = is(0, "always"); break;
    case PropId::OverscrollBehaviorX: s.over_x = over(0); break;
    case PropId::OverscrollBehaviorY: s.over_y = over(0); break;
    default: s.over_x = over(0), s.over_y = over(1); break;
    }
    st.scroll = std::make_shared<const ScrollStyle>(std::move(s));
}

// Sets those sides of scroll-padding or scroll-margin that the property is for
void set_scroll_edges(ComputedStyle& st, PropId pid, const Edges& to) {
    static constexpr uint8_t kSides[] = {15, 1, 2, 4, 8, 5, 10};
    ScrollStyle s = st.scroll ? *st.scroll : ScrollStyle{};
    const bool margin = pid >= PropId::ScrollMargin;
    const int sides = kSides[static_cast<int>(pid) - static_cast<int>(margin ? PropId::ScrollMargin : PropId::ScrollPadding)];
    Edges& e = margin ? s.margin : s.padding;
    if (sides & 1) e.top = to.top;
    if (sides & 2) e.right = to.right;
    if (sides & 4) e.bottom = to.bottom;
    if (sides & 8) e.left = to.left;
    st.scroll = std::make_shared<const ScrollStyle>(std::move(s));
}

bool parse_scroll_edges(PropId pid, std::string_view val, Edges& out, float font_px, float root_px, float vw, float vh) {
    const bool margin = pid >= PropId::ScrollMargin;
    const int kind = static_cast<int>(pid) - static_cast<int>(margin ? PropId::ScrollMargin : PropId::ScrollPadding);
    const auto toks = split_css_tokens(val);
    if (toks.empty() || toks.size() > (kind == 0 ? 4u : kind > 4 ? 2u : 1u)) return false;
    Length v[4];
    for (size_t i = 0; i < toks.size(); ++i) {
        if (!parse_length(toks[i], v[i], font_px, root_px, vw, vh) || v[i].is_intrinsic() || v[i].unit == Length::Unit::Fr) return false;
        if (margin ? v[i].is_auto() || v[i].unit == Length::Unit::Percent || v[i].calc_pct != 0.0f : v[i].unit != Length::Unit::Calc && v[i].value < 0.0f) return false;
    }
    const size_t n = toks.size();
    if (kind > 4) { // start and end
        out.top = out.left = v[0];
        out.bottom = out.right = v[n > 1 ? 1 : 0];
    } else {
        out = {v[0], v[n > 1 ? 1 : 0], v[n > 2 ? 2 : 0], v[n > 3 ? 3 : n > 1 ? 1 : 0]};
    }
    return true;
}

// What is between the brackets of url()
std::string url_argument(std::string_view in) {
    if (in.size() > 1 && (in.front() == '"' || in.front() == '\'')) in = in.substr(1, in.size() - 2);
    return unescape_css_string(in);
}

// Parses `none` or a list of filter functions. Returns false for invalid or unsupported values.
bool parse_filter_list(std::string_view val, FilterList& out, const CssColor& current_color,
                       float font_px, float root_px, float vw, float vh) {
    val = trim_view(val);
    if (ascii_ieq(val, "none")) return true;
    struct Func { const char* name; FilterOp::Kind kind; bool capped; };
    static constexpr Func kFuncs[] = {
        {"brightness", FilterOp::Kind::Brightness, false}, {"contrast", FilterOp::Kind::Contrast, false},
        {"saturate", FilterOp::Kind::Saturate, false},     {"grayscale", FilterOp::Kind::Grayscale, true},
        {"invert", FilterOp::Kind::Invert, true},          {"opacity", FilterOp::Kind::Opacity, true},
        {"sepia", FilterOp::Kind::Sepia, true},
    };
    while (!(val = trim_view(val)).empty()) {
        const size_t open = val.find('(');
        if (open == std::string_view::npos) return false;
        size_t close = open + 1;
        char quote = 0;
        for (int depth = 1; close < val.size(); ++close) {
            const char c = val[close];
            if (c == '\\') ++close;
            else if (quote) quote = c == quote ? '\0' : quote;
            else if (c == '"' || c == '\'') quote = c;
            else if (c == '(') ++depth;
            else if (c == ')' && --depth == 0) break;
        }
        if (close >= val.size()) return false;
        const std::string_view name = trim_view(val.substr(0, open));
        const std::string_view arg = trim_view(val.substr(open + 1, close - open - 1));
        val.remove_prefix(close + 1);
        FilterOp op;
        if (ascii_ieq(name, "url")) {
            op.kind = FilterOp::Kind::Url;
            op.url = url_argument(arg);
        } else if (ascii_ieq(name, "blur")) {
            op.kind = FilterOp::Kind::Blur;
            op.amount = arg.empty() ? 0.0f : parse_px_val(arg, font_px, root_px, vw, vh, -1.0f);
            if (!(op.amount >= 0.0f)) return false;
        } else if (ascii_ieq(name, "hue-rotate")) {
            op.kind = FilterOp::Kind::HueRotate;
            if (!arg.empty() && !parse_degrees(arg, op.amount)) return false;
        } else if (ascii_ieq(name, "drop-shadow")) {
            op.kind = FilterOp::Kind::DropShadow;
            op.color = current_color;
            op.current_color = true;
            float len[3] = {0.0f, 0.0f, 0.0f};
            int n = 0;
            for (auto tok : split_css_tokens(arg)) {
                Length l;
                if (parse_length(tok, l, font_px, root_px, vw, vh) && !l.is_auto()) {
                    if (n == 3) return false;
                    len[n++] = l.resolve(0.0f, font_px, root_px, vw, vh);
                } else if (ascii_ieq(tok, "currentcolor")) {
                    op.current_color = true;
                } else if (parse_color_or_current(tok, current_color, op.color)) {
                    op.current_color = false;
                } else {
                    return false;
                }
            }
            if (n < 2 || len[2] < 0.0f) return false;
            op.dx = len[0];
            op.dy = len[1];
            op.amount = len[2]; // other than for box-shadow the sigma itself, Filter Effects 5
        } else {
            const Func* f = nullptr;
            for (const Func& k : kFuncs) if (ascii_ieq(name, k.name)) f = &k;
            if (!f) return false;
            op.kind = f->kind;
            op.amount = 1.0f;
            if (!arg.empty() && (!parse_number_or_percent(arg, op.amount) || op.amount < 0.0f)) return false;
            if (f->capped) op.amount = std::min(op.amount, 1.0f);
        }
        out.push_back(op);
    }
    return true;
}

bool is_fixed_size(const Length& l) { return !l.is_auto() && !l.is_intrinsic() && l.unit != Length::Unit::Fr; }

// CSS Backgrounds 3: a width, a style and a color of a border, an outline or a column rule
constexpr float kMediumLine = 3.0f;
struct LineParts {
    float width = kMediumLine;
    CssColor color;
    BorderStyle style = BorderStyle::None;
    bool has_width = false, has_color = false, has_style = false;
};

bool parse_line_style(std::string_view t, BorderStyle& out, bool outline = false) {
    static constexpr std::pair<std::string_view, BorderStyle> kNames[] = {
        {"none", BorderStyle::None}, {"solid", BorderStyle::Solid}, {"dashed", BorderStyle::Dashed}, {"dotted", BorderStyle::Dotted}, {"double", BorderStyle::Double},
        {"groove", BorderStyle::Groove}, {"ridge", BorderStyle::Ridge}, {"inset", BorderStyle::Inset}, {"outset", BorderStyle::Outset}};
    for (const auto& [name, style] : kNames) if (ascii_ieq(t, name)) { out = style; return true; }
    if (!ascii_ieq(t, outline ? "auto" : "hidden")) return false;
    out = outline ? BorderStyle::Auto : BorderStyle::Hidden;
    return true;
}

// Nothing for currentcolor, which stays the color of each element that inherits it
bool parse_ink_color(std::string_view val, std::optional<CssColor>& out) {
    CssColor c;
    if (!parse_color_or_current(val, Color::black(), c)) return false;
    if (ascii_ieq(val, "currentcolor")) out.reset();
    else out = c;
    return true;
}

bool parse_line_width(std::string_view t, float& out, float font_px, float root_px, float vw, float vh) {
    static constexpr std::pair<std::string_view, float> kNames[] = {{"thin", 1.0f}, {"medium", kMediumLine}, {"thick", 5.0f}};
    for (const auto& [name, width] : kNames) if (ascii_ieq(t, name)) { out = width * g_length_scale; return true; }
    Length l;
    if (!parse_length(t, l, font_px, root_px, vw, vh) || !is_fixed_size(l) || l.unit == Length::Unit::Percent) return false;
    const float w = l.resolve(0.0f, font_px, root_px, vw, vh);
    if (w < 0.0f && l.unit != Length::Unit::Calc) return false;
    out = std::max(0.0f, w);
    return true;
}

bool parse_line(std::string_view val, LineParts& out, float font_px, float root_px, float vw, float vh, const CssColor& current_color, bool outline = false) {
    const auto toks = split_css_tokens(val);
    if (toks.empty() || toks.size() > 3) return false;
    for (std::string_view t : toks) {
        if (!out.has_style && parse_line_style(t, out.style, outline)) out.has_style = true;
        else if (!out.has_width && parse_line_width(t, out.width, font_px, root_px, vw, vh)) out.has_width = true;
        else if (!out.has_color && parse_color_or_current(t, current_color, out.color)) out.has_color = true;
        else return false;
    }
    return true;
}

// Which side a property of a border is for, or -1 for all
int border_side(PropId pid) {
    switch (pid) {
    case PropId::BorderTop:
    case PropId::BorderTopWidth:
    case PropId::BorderTopStyle:
    case PropId::BorderTopColor: return 0;
    case PropId::BorderRight:
    case PropId::BorderRightWidth:
    case PropId::BorderRightStyle:
    case PropId::BorderRightColor: return 1;
    case PropId::BorderBottom:
    case PropId::BorderBottomWidth:
    case PropId::BorderBottomStyle:
    case PropId::BorderBottomColor: return 2;
    case PropId::BorderLeft:
    case PropId::BorderLeftWidth:
    case PropId::BorderLeftStyle:
    case PropId::BorderLeftColor: return 3;
    default: return -1;
    }
}

// Values for one side or, one to four of them, for all; `set` gets the side and the value
template <typename T, typename Parse, typename Set>
void set_border_sides(PropId pid, std::string_view val, Parse parse, Set set) {
    const auto toks = split_css_tokens(val);
    const int only = border_side(pid);
    T v[4]{};
    if (toks.empty() || toks.size() > (only < 0 ? 4u : 1u)) return;
    for (size_t i = 0; i < toks.size(); ++i) if (!parse(toks[i], v[i])) return;
    for (size_t i = 0; i < 4; ++i)
        if (only < 0 || static_cast<size_t>(only) == i) set(i, v[only >= 0 ? 0 : i < toks.size() ? i : i == 3 && toks.size() > 1 ? 1 : 0]);
}

// Elements that are drawn in the way of the system as long as the page leaves their frame alone
bool has_native_frame(const Node& n) {
    const std::string_view tag = n.tag;
    return tag == "button" || tag == "input" || tag == "select" || tag == "textarea" || tag == "hr" || tag == "iframe" || tag == "progress" || tag == "meter";
}

bool is_frame_prop(PropId pid, bool background) {
    if (pid >= PropId::Border && pid <= PropId::BorderBottomRightRadius) return true;
    return background && (pid == PropId::Background || pid == PropId::BackgroundColor || pid == PropId::BackgroundImage);
}

constexpr uint8_t kOutlineColorUnset = 16;

// What borders begin with in the cascade; computed widths without a style are 0
void begin_borders(ComputedStyle& st) {
    for (const BorderSide& side : kBorderSides) {
        st.*side.width = kMediumLine * st.zoom;
        st.*side.style = BorderStyle::None;
    }
    st.outline_width = st.column_rule_width = kMediumLine * st.zoom;
    st.border_color_unset = 15 | kOutlineColorUnset;
}

// Lines are whole pixels of the device, at least one
float line_width(float w, float dpr) {
    const float k = dpr > 0.0f ? dpr : 1.0f;
    return w <= 0.0f ? 0.0f : std::max(1.0f, std::floor(w * k + 1e-3f)) / k;
}

void finalize_borders(ComputedStyle& st, const MediaEnv& env) {
    for (size_t i = 0; i < 4; ++i) {
        const BorderSide& side = kBorderSides[i];
        if (st.border_color_unset & (1u << i)) st.*side.color = st.color;
        st.*side.width = st.*side.style <= BorderStyle::Hidden ? 0.0f : line_width(st.*side.width, env.dpr);
    }
    if (st.border_color_unset & kOutlineColorUnset) st.outline_color = st.color;
    st.border_color_unset = 0;
    st.outline_width = st.outline_style == BorderStyle::None ? 0.0f : line_width(st.outline_width, env.dpr);
    st.column_rule_width = st.column_rule_style <= BorderStyle::Hidden ? 0.0f : line_width(st.column_rule_width, env.dpr);
}

std::string extract_css_url(std::string_view val) {
    size_t p = val.find("url(");
    if (p == std::string_view::npos) p = val.find("URL(");
    if (p == std::string_view::npos) return {};
    size_t s = p + 4;
    while (s < val.size() && is_ascii_space(val[s])) ++s;
    if (s < val.size() && (val[s] == '"' || val[s] == '\'')) {
        char q = val[s++];
        const size_t e = find_unescaped(val, q, s);
        return unescape_css_string(val.substr(s, e - s));
    }
    const size_t e = find_unescaped(val, ')', s);
    if (e >= val.size()) return {};
    return unescape_css_string(trim_view(val.substr(s, e - s)));
}

bool parse_strict_int(std::string_view s, int& out) {
    s = trim_view(s);
    if (s.empty()) return false;
    char stack_buf[64];
    char* end = nullptr;
    long v = 0;
    if (s.size() < sizeof(stack_buf)) {
        std::memcpy(stack_buf, s.data(), s.size());
        stack_buf[s.size()] = '\0';
        v = std::strtol(stack_buf, &end, 10);
        if (end == stack_buf || *end != '\0') return false;
    } else {
        std::string tmp(s);
        v = std::strtol(tmp.c_str(), &end, 10);
        if (end == tmp.c_str() || *end != '\0') return false;
    }
    out = static_cast<int>(v);
    return true;
}

// Memory that expanding var() and repeat() may add during one restyle, beyond the size of the CSS itself.
struct ExpansionBudget {
    size_t bytes = 64u << 20;
    bool take(size_t n) {
        if (n > bytes) return false;
        bytes -= n;
        return true;
    }
};

// Tracks per declaration that repeat() may produce; the count is clamped (CSS Grid L1 §7.2.3.4).
constexpr size_t kMaxRepeatTracks = 10000;


// Returns false when the list is invalid, e.g. for a repeat() inside of repeat().
bool parse_grid_tracks(std::string_view raw, float font_px, float root_px, float vw, float vh,
                       ExpansionBudget* budget, std::vector<GridTrack>& tracks,
                       GridLineNameList* out_lines = nullptr, GridAutoRepeat* repeat = nullptr, bool in_repeat = false) {
    tracks.clear();
    if (out_lines) out_lines->clear();
    if (repeat) *repeat = {};
    GridLineNameList lines(1);
    bool has_names = false;
    bool has_auto_rep = false;
    size_t auto_rep_after_line = 0;
    size_t auto_rep_after_existing = 0;

    auto is_valid_line_name = [](std::string_view nm) {
        return !nm.empty() && !ascii_ieq(nm, "span") && !ascii_ieq(nm, "auto") &&
               !ascii_ieq(nm, "inherit") && !ascii_ieq(nm, "initial") && !ascii_ieq(nm, "unset");
    };

    size_t i = 0, n = raw.size();
    while (i < n) {
        while (i < n && is_ascii_space(raw[i])) ++i;
        if (i >= n) break;
        if (raw[i] == '[') {
            size_t close = raw.find(']', i + 1);
            if (close == std::string_view::npos) return false;
            std::string_view inner = raw.substr(i + 1, close - (i + 1));
            for (auto nm : split_ws(inner)) {
                if (!is_valid_line_name(nm)) return false;
                if (budget && !budget->take(sizeof(std::string) + nm.size())) return false;
                lines.back().emplace_back(nm);
                has_names = true;
            }
            i = close + 1;
            continue;
        }
        if (ascii_istarts_with(raw.substr(i), "repeat(")) {
            if (in_repeat) return false;
            size_t open = i + 7;
            int d = 1;
            size_t close = open;
            while (close < n && d > 0) {
                if (raw[close] == '(') ++d;
                else if (raw[close] == ')') --d;
                ++close;
            }
            std::string_view inner = raw.substr(open, close - open - 1);
            size_t comma = inner.find(',');
            if (comma != std::string_view::npos) {
                std::string_view cnt_s = trim_view(inner.substr(0, comma));
                std::string_view body = trim_view(inner.substr(comma + 1));
                int count = 0;
                const bool fit = ascii_ieq(cnt_s, "auto-fit");
                const bool automatic = fit || ascii_ieq(cnt_s, "auto-fill");
                if (automatic) {
                    if (!repeat || !repeat->tracks.empty()) return false; // only one per list
                    count = 1;
                } else if (!parse_strict_int(cnt_s, count) || count < 1) {
                    return false;
                }
                std::vector<GridTrack> sub;
                GridLineNameList sub_lines;
                if (!parse_grid_tracks(body, font_px, root_px, vw, vh, budget, sub, &sub_lines, nullptr, true)) return false;
                if (automatic) {
                    repeat->tracks = sub;
                    repeat->line_names = sub_lines;
                    repeat->before_names = lines.back();
                    repeat->at = tracks.size();
                    repeat->count = 1;
                    repeat->fit = fit;
                }
                if (!sub.empty()) {
                    const size_t room = tracks.size() < kMaxRepeatTracks ? kMaxRepeatTracks - tracks.size() : 0;
                    const size_t reps = std::min(static_cast<size_t>(count), std::max<size_t>(1, room / sub.size()));
                    size_t sub_line_bytes = 0;
                    for (const auto& bucket : sub_lines) {
                        sub_line_bytes += sizeof(std::vector<std::string>);
                        for (const auto& s : bucket) sub_line_bytes += sizeof(std::string) + s.size();
                    }
                    if (budget && !budget->take((reps - 1) * (sub.size() * sizeof(GridTrack) + sub_line_bytes))) return false;
                    if (repeat && !automatic) repeat->fixed.push_back({static_cast<uint32_t>(tracks.size()), static_cast<uint32_t>(sub.size()), static_cast<uint32_t>(reps)});
                    tracks.reserve(tracks.size() + reps * sub.size());
                    lines.reserve(lines.size() + reps * sub.size());
                    for (size_t k = 0; k < reps; ++k) {
                        if (!sub_lines.empty()) {
                            lines.back().insert(lines.back().end(), sub_lines[0].begin(), sub_lines[0].end());
                            has_names = true;
                        }
                        for (size_t j = 0; j < sub.size(); ++j) {
                            tracks.push_back(sub[j]);
                            if (!sub_lines.empty() && j + 1 < sub_lines.size()) {
                                lines.push_back(sub_lines[j + 1]);
                            } else {
                                lines.emplace_back();
                            }
                        }
                    }
                }
                if (automatic) {
                    has_auto_rep = true;
                    auto_rep_after_line = tracks.size();
                    auto_rep_after_existing = lines.back().size();
                }
            }
            i = close;
            continue;
        }
        size_t start = i;
        int paren = 0;
        while (i < n && (paren > 0 || (!is_ascii_space(raw[i]) && raw[i] != '['))) {
            if (raw[i] == '(') ++paren;
            else if (raw[i] == ')' && paren > 0) --paren;
            ++i;
        }
        std::string_view tok = raw.substr(start, i - start);
        if (tok.empty()) continue;
        if (ascii_istarts_with(tok, "minmax(") && tok.back() == ')') {
            std::string_view inner = tok.substr(7, tok.size() - 8);
            size_t comma = std::string_view::npos;
            int pd = 0;
            for (size_t k = 0; k < inner.size(); ++k) {
                if (inner[k] == '(') ++pd;
                else if (inner[k] == ')' && pd > 0) --pd;
                else if (inner[k] == ',' && pd == 0) { comma = k; break; }
            }
            if (comma != std::string_view::npos) {
                Length lo, hi;
                bool ok_lo = parse_length(inner.substr(0, comma), lo, font_px, root_px, vw, vh);
                bool ok_hi = parse_length(inner.substr(comma + 1), hi, font_px, root_px, vw, vh);
                if (!ok_lo || !ok_hi || lo.unit == Length::Unit::Fr || lo.unit == Length::Unit::FitContent || hi.unit == Length::Unit::FitContent) return false;
                tracks.push_back(GridTrack::minmax(lo, hi));
                lines.emplace_back();
                continue;
            }
        }
        Length l;
        const bool fit = ascii_istarts_with(tok, "fit-content(") && tok.back() == ')';
        if (!parse_length(fit ? tok.substr(12, tok.size() - 13) : tok, l, font_px, root_px, vw, vh)) return false;
        if (l.unit == Length::Unit::FitContent || (fit && (l.is_auto() || l.is_intrinsic() || l.unit == Length::Unit::Fr))) return false;
        tracks.push_back(fit ? GridTrack::fit_content(l) : GridTrack::single(l));
        lines.emplace_back();
    }
    if (has_auto_rep && repeat && auto_rep_after_line < lines.size()) {
        const auto& after_bucket = lines[auto_rep_after_line];
        if (auto_rep_after_existing < after_bucket.size()) {
            repeat->after_names.assign(after_bucket.begin() + static_cast<std::ptrdiff_t>(auto_rep_after_existing),
                                       after_bucket.end());
        }
    }
    // The number of repetitions follows from the track sizes, so each needs a fixed minimum or maximum
    const bool ok = !repeat || repeat->tracks.empty() || std::all_of(tracks.begin(), tracks.end(), [](const GridTrack& t) {
        return is_fixed_size(t.min_len) || is_fixed_size(t.max_len);
    });
    if (ok && out_lines && has_names) *out_lines = std::move(lines);
    return ok;
}

bool parse_single_grid_line(std::string_view raw, GridLine& out) {
    out = {};
    auto toks = split_ws(raw);
    if (toks.empty() || toks.size() > 3) return false;
    if (toks.size() == 1 && ascii_ieq(toks[0], "auto")) return true;
    bool has_span = false;
    int num = 0;
    bool has_num = false;
    std::string name;
    for (auto t : toks) {
        if (ascii_ieq(t, "span")) {
            if (has_span) return false;
            has_span = true;
        } else if (ascii_ieq(t, "auto")) {
            return false;
        } else {
            int n = 0;
            if (parse_strict_int(t, n)) {
                if (has_num || n == 0) return false;
                num = n;
                has_num = true;
            } else {
                if (!name.empty() || t.find('/') != std::string_view::npos ||
                    t.find('[') != std::string_view::npos || t.find(']') != std::string_view::npos) {
                    return false;
                }
                if (ascii_ieq(t, "inherit") || ascii_ieq(t, "initial") || ascii_ieq(t, "unset")) return false;
                name.assign(t);
            }
        }
    }
    constexpr int kMaxGridLine = 10000;
    if (has_span) {
        if (!has_num && name.empty()) return false;
        if (has_num && num <= 0) return false;
        out.span = has_num ? std::clamp(num, 1, kMaxGridLine) : 1;
        out.name = std::move(name);
        return true;
    }
    if (!has_num && name.empty()) return false;
    out.line = has_num ? std::clamp(num, -kMaxGridLine, kMaxGridLine) : 0;
    out.name = std::move(name);
    return true;
}

bool is_bare_grid_ident(const GridLine& g) {
    return !g.name.empty() && g.line == 0 && g.span == 0;
}

bool parse_grid_pair(std::string_view val, GridLine& start, GridLine& end) {
    GridLine s{}, e{};
    size_t slash = val.find('/');
    if (slash == std::string_view::npos) {
        if (!parse_single_grid_line(val, s)) return false;
        // CSS Grid L1 §8.4: if second value is omitted and first is a <custom-ident>, end mirrors start.
        if (is_bare_grid_ident(s)) e = s;
    } else {
        if (val.find('/', slash + 1) != std::string_view::npos) return false;
        if (!parse_single_grid_line(val.substr(0, slash), s)) return false;
        if (!parse_single_grid_line(val.substr(slash + 1), e)) return false;
    }
    start = std::move(s);
    end = std::move(e);
    return true;
}

// CSS Variables L1: one var() function inside a declaration value.
struct VarRef {
    size_t begin = 0, end = 0; // span of the whole function
    std::string_view name, fallback;
    bool has_fallback = false, env = false;
};

bool is_css_ident_char(char c) {
    return is_ascii_alpha(c) || is_ascii_digit(c) || c == '-' || c == '_' || static_cast<unsigned char>(c) >= 0x80;
}

// End of the block whose '(' precedes `pos` (index of its ')', or size); reports the first top-level comma.
size_t find_block_end(std::string_view s, size_t pos, size_t* comma) {
    int d = 1;
    char q = 0;
    for (; pos < s.size(); ++pos) {
        const char c = s[pos];
        if (c == '\\') { ++pos; continue; }
        if (q) { if (c == q) q = 0; }
        else if (c == '"' || c == '\'') q = c;
        else if (c == '(') ++d;
        else if (c == ')') { if (--d == 0) return pos; }
        else if (c == ',' && d == 1 && comma && *comma == std::string_view::npos) *comma = pos;
    }
    return s.size();
}

// Position after the '(' of the next `var(` or `env(` outside of strings at or after `pos`, or npos.
size_t find_var_open(std::string_view s, size_t pos) {
    if (s.find('(', pos) == std::string_view::npos) return std::string_view::npos;
    char q = 0;
    for (size_t i = pos; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '\\') { ++i; continue; }
        if (q) { if (c == q) q = 0; continue; }
        if (c == '"' || c == '\'') q = c;
        else if (c == '(' && i >= pos + 3 && (ascii_ieq(s.substr(i - 3, 3), "var") || ascii_ieq(s.substr(i - 3, 3), "env")) &&
                 (i == 3 || !is_css_ident_char(s[i - 4])))
            return i + 1;
    }
    return std::string_view::npos;
}

// CSS Environment Variables 1: nothing covers a part of the window. Null if there is no such variable
const std::string* env_variable(std::string_view name) {
    static const std::string zero = "0px", one = "1";
    if (name == "preferred-text-scale") return &one;
    for (const std::string_view group : {"safe-area-inset-", "safe-area-max-inset-", "keyboard-inset-"}) {
        if (!name.starts_with(group)) continue;
        const std::string_view side = name.substr(group.size());
        if (side == "top" || side == "right" || side == "bottom" || side == "left") return &zero;
        if (group[0] == 'k' && (side == "width" || side == "height")) return &zero;
    }
    return nullptr;
}

bool next_var_ref(std::string_view s, size_t pos, VarRef& out) {
    const size_t open = find_var_open(s, pos);
    if (open == std::string_view::npos) return false;
    size_t comma = std::string_view::npos;
    const size_t close = find_block_end(s, open, &comma);
    out.begin = open - 4;
    out.env = ascii_ieq(s.substr(open - 4, 3), "env");
    out.end = std::min(close + 1, s.size());
    out.has_fallback = comma != std::string_view::npos;
    out.name = trim_view(s.substr(open, (out.has_fallback ? comma : close) - open));
    out.fallback = out.has_fallback ? trim_view(s.substr(comma + 1, close - comma - 1)) : std::string_view{};
    return true;
}

// Largest value that substitution may produce, as in other engines; larger ones are invalid.
constexpr size_t kMaxSubstitutedBytes = 2u << 20;
// Nesting budget for var() inside of var() fallbacks.
constexpr int kMaxVarFallbackDepth = 64;

// Appends a part of a value. Parts stay tokens of their own: `0` before `calc(1px)`, or `5` before `px`.
void append_tokens(std::string& out, std::string_view part) {
    if (part.empty()) return;
    auto open_end = [](char c) { return is_css_ident_char(c) || c == ')' || c == '%' || c == '"' || c == '\'' || c == '#' || c == '.'; };
    auto open_start = [](char c) {
        return is_css_ident_char(c) || c == '(' || c == '%' || c == '"' || c == '\'' || c == '#' || c == '.' || c == '+' || c == '\\';
    };
    if (!out.empty() && open_end(out.back()) && open_start(part.front())) out += ' ';
    out += part;
}

// Appends `val` with every var() replaced. Custom properties are stored fully resolved, so only fallbacks
// recurse. Returns false when the declaration is invalid at computed-value time.
bool substitute_vars(std::string_view val, const CustomPropMap* props, std::string& out, int depth = 0) {
    if (depth > kMaxVarFallbackDepth) return false;
    size_t i = 0;
    VarRef ref;
    while (next_var_ref(val, i, ref)) {
        append_tokens(out, val.substr(i, ref.begin - i));
        const std::string* pv = ref.env ? env_variable(ref.name) : props ? props->lookup(ref.name) : nullptr;
        if (pv) append_tokens(out, *pv);
        else if (!ref.has_fallback || !substitute_vars(ref.fallback, props, out, depth + 1)) return false;
        if (out.size() > kMaxSubstitutedBytes) return false;
        i = ref.end;
    }
    append_tokens(out, val.substr(i));
    return out.size() <= kMaxSubstitutedBytes;
}

} // namespace

bool draws_svg(PropId id) {
    return id == PropId::Fill || id == PropId::Color || id == PropId::Opacity || id == PropId::Display || id == PropId::Visibility ||
           id == PropId::ClipPath || id == PropId::Filter || id == PropId::Custom || id == PropId::SvgStyle || id == PropId::Overflow || id == PropId::PointerEvents;
}

namespace {

void note_svg_mask(const Node& node, const ComputedStyle& st, bool inside) {
    std::vector<std::string> urls;
    if (inside && st.mask) for (const FillImage& i : st.mask->images) urls.push_back(i.url);
    if (std::all_of(urls.begin(), urls.end(), [](const std::string& u) { return u.empty(); })) { node.svg_mask.reset(); return; }
    if (node.svg_mask && node.svg_mask->urls == urls) return;
    node.svg_mask = std::make_shared<SvgMaskPictures>();
    node.svg_mask->images.resize(urls.size());
    node.svg_mask->urls = std::move(urls);
    if (node.owner_doc) node.owner_doc->_svg_masks.push_back(node.svg_mask);
}

// Notes on an element of an <svg> what the page's rules say about its drawing. Returns their hash.
template <class Matched>
uint64_t note_svg_rules(const Node* node, const Matched& matched, const CustomPropMap* props, bool inner) {
    const auto before = std::move(node->svg_css);
    uint64_t h = 0;
    std::string value;
    // The attributes alone are read from the element
    const bool rules = std::any_of(matched.begin(), matched.end(), [](const auto& m) { return m.origin != 0 && !m.is_attribute(); });
    if (rules) for (const auto& m : matched) {
        const PropId id = m.decl->prop_id;
        const bool drawing = draws_svg(id);
        // The box of the outermost <svg> has its transform
        const bool transform = inner && (id == PropId::Transform || id == PropId::TransformOrigin || id == PropId::Translate || id == PropId::Rotate || id == PropId::Scale);
        if (m.origin == 0 || (!drawing && !(transform && !m.is_attribute()))) continue;
        if (!node->svg_css) node->svg_css = std::make_unique<std::vector<std::pair<std::string, std::string>>>();
        value.clear();
        substitute_vars(m.decl->value, props, value);
        node->svg_css->emplace_back(m.decl->property, transform ? value : m.decl->value);
        h = (h ^ std::hash<std::string_view>{}(m.decl->property)) * 1099511628211ull;
        h = (h ^ std::hash<std::string_view>{}(value)) * 1099511628211ull;
    }
    const auto& now = node->svg_css;
    if (node->owner_doc && (before && now ? *before != *now : before != now)) node->owner_doc->svg_changed(node);
    return h;
}

std::shared_ptr<CustomPropMap> make_child_custom_layer(const std::shared_ptr<const CustomPropMap>& base) {
    auto m = std::make_shared<CustomPropMap>();
    if (!base) return m;
    m->non_inheriting_defaults = base->non_inheriting_defaults;
    if (base->depth < 32) {
        m->parent = base;
        m->depth = static_cast<uint16_t>(base->depth + 1);
        return m;
    }
    // Compact very deep chains (>= 32 layers) into a single flat layer to bound lookup depth
    std::vector<const CustomPropMap*> chain;
    for (const CustomPropMap* cur = base.get(); cur; cur = cur->parent.get()) chain.push_back(cur);
    for (size_t i = chain.size(); i-- > 0;) {
        const CustomPropMap* layer = chain[i];
        auto apply_entry = [&](const CustomPropMap::Entry& e) {
            // Skip non-inheriting @property entries
            if (m->non_inheriting_defaults &&
                m->non_inheriting_defaults->find(e.kv.first) != m->non_inheriting_defaults->end()) {
                return;
            }
            if (e.removed) m->erase_local(e.kv.first);
            else m->set_local(e.kv.first, e.kv.second);
        };
        if (layer->large) {
            for (const auto& kv : *layer->large) apply_entry(kv.second);
        } else {
            for (const auto& e : layer->local) apply_entry(e);
        }
    }
    m->depth = 0;
    return m;
}

// What the children of an element with these inherit: without the values that do not inherit it is often what the element inherited
const std::shared_ptr<const CustomPropMap>& passed_on(const std::shared_ptr<const CustomPropMap>& m) {
    if (!m || !m->has_non_inheriting_local || m->passes) return m && m->has_non_inheriting_local ? m->passes : m;
    std::shared_ptr<const CustomPropMap> base = passed_on(m->parent);
    std::shared_ptr<CustomPropMap> layer;
    if (!base) {
        layer = std::make_shared<CustomPropMap>();
        layer->non_inheriting_defaults = m->non_inheriting_defaults;
        base = layer;
    }
    const auto add = [&](const CustomPropMap::Entry& e) {
        if (m->non_inheriting_defaults->count(e.kv.first)) return;
        if (!layer) base = layer = make_child_custom_layer(base);
        if (e.removed) layer->erase_local(e.kv.first);
        else layer->set_local(e.kv.first, e.kv.second);
    };
    for (const auto& e : m->local) add(e);
    if (m->large) for (const auto& kv : *m->large) add(kv.second);
    m->passes = std::move(base);
    return m->passes;
}

// For more values of an element whose map others share. One with values that do not inherit is its own: they stay in reach
std::shared_ptr<CustomPropMap> own_custom_layer(const std::shared_ptr<const CustomPropMap>& shared) {
    if (!shared->has_non_inheriting_local) return make_child_custom_layer(shared);
    auto m = std::make_shared<CustomPropMap>();
    m->parent = shared->parent;
    m->non_inheriting_defaults = shared->non_inheriting_defaults;
    m->local = shared->local;
    if (shared->large) m->large = std::make_unique<CustomPropMap::LargeTable>(*shared->large);
    m->depth = shared->depth;
    m->has_non_inheriting_local = true;
    return m;
}

std::shared_ptr<const CustomPropMap> inherit_custom_props(
        const ComputedStyle* parent,
        const std::shared_ptr<const CustomPropMap>& root_defaults) {
    if (!parent || !parent->custom_props) return root_defaults;
    return passed_on(parent->custom_props);
}

void set_custom_prop(ComputedStyle& st, std::string_view prop, std::string_view value) {
    if (!st.custom_props) {
        auto m = std::make_shared<CustomPropMap>();
        m->set_local(prop, value);
        st.custom_props = std::move(m);
        return;
    }
    // Avoid creating a child layer or mutating when key already resolves to the exact same value
    if (const std::string* cur = st.custom_props->lookup(prop); cur && *cur == value) return;
    if (st.custom_props.use_count() == 1) {
        auto* m = const_cast<CustomPropMap*>(st.custom_props.get());
        m->set_local(prop, value);
        return;
    }
    auto m = own_custom_layer(st.custom_props);
    m->set_local(prop, value);
    st.custom_props = std::move(m);
}

struct CounterSave {
    std::string name;
};

struct ValueContext {
    CssColor color;
    float font, root_font, vw, vh;
};

bool parse_fill_image(std::string_view v, const ValueContext& cx, FillImage& out);

struct CounterEnv {
    std::unordered_map<std::string, std::vector<int>> values; // of the scopes around, the innermost is the last
    int quotes = 0; // open ones
    bool asked = false; // some content depends on what is before it
};

// Quotes of CLDR for languages that do not have the English ones
struct LanguageQuotes { std::string_view lang; std::array<std::string_view, 4> marks; };
constexpr std::array<std::string_view, 4> kQuotes = {"\u201C", "\u201D", "\u2018", "\u2019"}, kLow = {"\u201E", "\u201C", "\u201A", "\u2018"},
    kLowTwice = {"\u201E", "\u201C", "\u201E", "\u201C"}, kAngleQuote = {"\u00AB", "\u00BB", "\u201C", "\u201D"}, kAngleLow = {"\u00AB", "\u00BB", "\u201E", "\u201C"},
    kAngles = {"\u00AB", "\u00BB", "\u2039", "\u203A"}, kAngleTwice = {"\u00AB", "\u00BB", "\u00AB", "\u00BB"}, kAngleSingle = {"\u00AB", "\u00BB", "\u2018", "\u2019"},
    kLowAngle = {"\u201E", "\u201D", "\u00AB", "\u00BB"}, kRight = {"\u201D", "\u201D", "\u2019", "\u2019"}, kTurned = {"\u201D", "\u201C", "\u2019", "\u2018"},
    kCorners = {"\u300C", "\u300D", "\u300E", "\u300F"};
constexpr LanguageQuotes kLanguageQuotes[] = {
    {"am", kAngles}, {"ar", kTurned}, {"be", kAngleLow}, {"bg", kLowTwice}, {"br", kAngleQuote}, {"bs", {"\u201E", "\u201D", "\u2018", "\u2019"}}, {"ca", kAngleQuote},
    {"cs", kLow}, {"de", kLow}, {"el", kAngleQuote}, {"eo", {"\u201C", "\u201D", "\u00AB", "\u00BB"}}, {"et", kLow}, {"eu", kAngleQuote}, {"fa", kAngles}, {"fi", kRight},
    {"fr", kAngleTwice}, {"fr-ca", {"\u00AB", "\u00BB", "\u201D", "\u201C"}}, {"fr-ch", kAngles}, {"he", kRight}, {"hr", kLow}, {"hu", {"\u201E", "\u201D", "\u00BB", "\u00AB"}},
    {"hy", kAngleTwice}, {"is", kLow}, {"it", kAngleQuote}, {"ja", kCorners}, {"ka", {"\u201E", "\u201C", "\u00AB", "\u00BB"}}, {"kk", kAngleQuote}, {"ky", kAngleLow}, {"lb", kLow},
    {"lt", kLowTwice}, {"mk", kLow}, {"nb", kAngleSingle}, {"nl", {"\u2018", "\u2019", "\u2018", "\u2019"}}, {"nn", kAngleSingle}, {"no", kAngleSingle}, {"pl", kLowAngle},
    {"pt-pt", kAngleQuote}, {"rm", kAngles}, {"ro", kLowAngle}, {"ru", kAngleLow}, {"sk", kLow}, {"sl", kLow}, {"sr", {"\u201E", "\u201D", "\u2019", "\u2019"}}, {"sv", kRight},
    {"tk", {"\u201C", "\u201D", "\u201C", "\u201D"}}, {"uk", kAngleLow}, {"ur", kTurned}, {"uz", {"\u201C", "\u201D", "\u2019", "\u2018"}}, {"yue", kCorners}, {"zh-hant", kCorners}};

// The mark of a level, 0 is the outermost
std::string_view quote_mark(const ComputedStyle& st, const Node* node, int level, bool close) {
    const size_t at = static_cast<size_t>(std::max(0, level));
    if (st.quotes) return st.quotes->empty() ? std::string_view() : std::string_view((*st.quotes)[std::min(at, st.quotes->size() / 2 - 1) * 2 + close]);
    const std::string_view lang = node ? language_of(node) : std::string_view();
    const std::array<std::string_view, 4>* marks = &kQuotes;
    size_t best = 0;
    for (const LanguageQuotes& q : kLanguageQuotes)
        if (q.lang.size() > best && lang.size() >= q.lang.size() && ascii_ieq(lang.substr(0, q.lang.size()), q.lang) && (lang.size() == q.lang.size() || lang[q.lang.size()] == '-'))
            marks = &q.marks, best = q.lang.size();
    return (*marks)[std::min<size_t>(at, 1) * 2 + close];
}

void parse_quotes(ComputedStyle& st, std::string_view val) {
    if (ascii_ieq(val, "auto") || ascii_ieq(val, "initial")) { st.quotes = nullptr; return; }
    std::vector<std::string> marks;
    if (!ascii_ieq(val, "none")) {
        for (const std::string_view t : split_css_tokens(val)) {
            if (t.size() < 2 || (t[0] != '"' && t[0] != '\'')) return;
            marks.push_back(unescape_css_string(t.substr(1, t.size() - 2)));
        }
        if (marks.empty() || marks.size() % 2) return;
    }
    st.quotes = std::make_shared<const std::vector<std::string>>(std::move(marks));
}

void parse_counter_list(std::string_view val, int default_num,
                        std::vector<std::pair<std::string, int>>& out) {
    out.clear();
    if (ascii_ieq(trim_view(val), "none")) return;
    auto toks = split_css_tokens(val);
    size_t i = 0;
    while (i < toks.size()) {
        std::string_view name = toks[i++];
        if (name.empty()) continue;
        int num = default_num;
        if (i < toks.size()) {
            int parsed = 0;
            if (parse_strict_int(toks[i], parsed)) {
                num = parsed;
                ++i;
            }
        }
        out.emplace_back(std::string(name), num);
    }
}

// Unknown names are valid, as they could be from @counter-style; they count in decimal numbers.
// What width and height take (CSS Sizing 4, 6.1)
bool parse_size(std::string_view v, Length& out, float font_px, float root_px, float vw, float vh) {
    v = trim_view(v);
    if (!ascii_ieq(v, "stretch") && !ascii_ieq(v, "-webkit-fill-available")) return parse_length(v, out, font_px, root_px, vw, vh);
    out = Length::stretch();
    return true;
}

bool parse_flex_basis(std::string_view v, Length& out, float font_px, float root_px, float vw, float vh) {
    v = trim_view(v);
    Length l = Length::max_content();
    if (ascii_ieq(v, "auto")) l = Length::auto_len();
    else if (!ascii_ieq(v, "content")) {
        float n = 0.0f;
        scan_css_number(v, n);
        if (!parse_size(v, l, font_px, root_px, vw, vh) || l.is_auto() || l.unit == Length::Unit::Fr || n < 0.0f) return false;
    }
    out = l;
    return true;
}

ListStyle parse_list_style(std::string_view name) {
    static constexpr struct { std::string_view name; ListStyle style; } kStyles[] = {
        {"none", ListStyle::None}, {"disc", ListStyle::Disc}, {"circle", ListStyle::Circle}, {"square", ListStyle::Square},
        {"disclosure-open", ListStyle::DisclosureOpen}, {"disclosure-closed", ListStyle::DisclosureClosed},
        {"decimal-leading-zero", ListStyle::DecimalLeadingZero}, {"lower-alpha", ListStyle::LowerAlpha},
        {"lower-latin", ListStyle::LowerAlpha}, {"upper-alpha", ListStyle::UpperAlpha}, {"upper-latin", ListStyle::UpperAlpha},
        {"lower-roman", ListStyle::LowerRoman}, {"upper-roman", ListStyle::UpperRoman}, {"lower-greek", ListStyle::LowerGreek}};
    for (const auto& s : kStyles)
        if (ascii_ieq(name, s.name)) return s.style;
    return ListStyle::Decimal;
}

// Up to the bracket that closes the function at the start
size_t function_length(std::string_view v) {
    int depth = 0;
    char quote = 0;
    for (size_t i = 0; i < v.size(); ++i) {
        if (v[i] == '\\') ++i;
        else if (quote) { if (v[i] == quote) quote = 0; }
        else if (v[i] == '"' || v[i] == '\'') quote = v[i];
        else if (v[i] == '(') ++depth;
        else if (v[i] == ')' && --depth <= 0) return i + 1;
    }
    return v.size();
}

void set_list_type(ComputedStyle& st, std::string_view val) {
    const bool string = val.size() > 1 && (val[0] == '"' || val[0] == '\'');
    st.list_string = string ? std::make_shared<const std::string>(unescape_css_string(val.substr(1, val.size() - 2))) : nullptr;
    st.list_style = string ? ListStyle::Decimal : parse_list_style(val);
}

// Gradients are not supported, they count as an image that is not there
bool is_gradient(std::string_view val) {
    const std::string_view name = val.substr(0, val.find('('));
    return name.size() < val.size() && name.size() > 8 && ascii_ieq(name.substr(name.size() - 8), "gradient");
}

// A gradient that fills the content of a box
FillStyleRef content_gradient(std::string_view val, const ValueContext& cx) {
    FillStyle fill;
    if (!parse_fill_image(val, cx, fill.images.emplace_back())) return {};
    fill.origins = fill.clips = {FillBox::Content};
    return {std::make_shared<const FillStyle>(std::move(fill))};
}

bool set_list_image(ComputedStyle& st, std::string_view val, const ValueContext& cx) {
    if (val.find('(') == std::string_view::npos) return false;
    ComputedStyle::ContentPart image;
    if (is_gradient(val)) image.fill = content_gradient(val, cx);
    else image.url = extract_css_url(val);
    st.list_image = std::make_shared<const ComputedStyle::ContentPart>(std::move(image));
    return true;
}

// `none` stands for the image, and for the type unless there is another one
void apply_list_style(ComputedStyle& st, std::string_view val, const ValueContext& cx) {
    bool none = false, type = false;
    st.list_style = ListStyle::Disc;
    st.list_string = nullptr;
    st.list_image = nullptr;
    st.list_style_inside = false;
    for (const std::string_view t : split_css_tokens(val)) {
        if (ascii_ieq(t, "none")) none = true;
        else if (ascii_ieq(t, "inside")) st.list_style_inside = true;
        else if (ascii_ieq(t, "outside")) st.list_style_inside = false;
        else if (set_list_image(st, t, cx)) continue;
        else { set_list_type(st, t); type = true; }
    }
    if (none && !type) st.list_style = ListStyle::None;
}

// attr() with a name and maybe a string for elements without it; `len` is that of the function
std::string attr_text(std::string_view v, size_t len, const Node* node) {
    const std::string_view arg = trim_view(v.substr(5, len - 5 - (v[len - 1] == ')')));
    if (const std::string* value = node ? node->find_attr_lower(ascii_lower(arg.substr(0, arg.find_first_of(", \t\n")))) : nullptr) return *value;
    const size_t comma = arg.find(',');
    const std::string_view other = comma == std::string_view::npos ? std::string_view() : trim_view(arg.substr(comma + 1));
    return other.size() > 1 && (other[0] == '"' || other[0] == '\'') ? unescape_css_string(other.substr(1, other.size() - 2)) : std::string();
}

void eval_content_value(std::string_view raw, CounterEnv& env, const Node* node, ComputedStyle& st, const ValueContext& cx) {
    std::string_view v = trim_view(raw);
    if (v.empty() || ascii_ieq(v, "none") || ascii_ieq(v, "normal")) {
        st.has_content = false;
        st.content.clear();
        st.content_parts.reset();
        st.written_content.reset();
        return;
    }
    std::string res;
    std::vector<ComputedStyle::ContentPart> parts;
    bool numbered = false;
    size_t text_from = 0;
    auto end_text = [&] {
        if (text_from < res.size()) parts.push_back({res.substr(text_from), {}});
        text_from = res.size();
    };
    bool any = false;
    size_t i = 0, n = v.size();
    while (i < n) {
        while (i < n && is_ascii_space(v[i])) ++i;
        if (i >= n) break;
        if (v[i] == '"' || v[i] == '\'') {
            char q = v[i++];
            size_t start = i;
            while (i < n && v[i] != q) {
                if (v[i] == '\\' && i + 1 < n) ++i;
                ++i;
            }
            std::string_view seg = v.substr(start, i - start);
            if (i < n && v[i] == q) ++i;
            res += unescape_css_string(seg);
            any = true;
        } else if (ascii_istarts_with(v.substr(i), "counter(") || ascii_istarts_with(v.substr(i), "counters(")) {
            bool is_plural = ascii_istarts_with(v.substr(i), "counters(");
            size_t open = i + (is_plural ? 9 : 8);
            int d = 1;
            size_t p = open;
            char q = 0;
            while (p < n && d > 0) {
                char c = v[p++];
                if (q) { if (c == '\\' && p < n) ++p; else if (c == q) q = 0; }
                else if (c == '"' || c == '\'') q = c;
                else if (c == '(') ++d;
                else if (c == ')') --d;
            }
            std::string_view inner = v.substr(open, (p > open ? p - open - 1 : 0));
            i = p;
            // Split comma arguments
            std::vector<std::string_view> args;
            size_t a0 = 0;
            char aq = 0;
            for (size_t k = 0; k <= inner.size(); ++k) {
                if (k < inner.size()) {
                    if (aq) { if (inner[k] == '\\' && k + 1 < inner.size()) ++k; else if (inner[k] == aq) aq = 0; }
                    else if (inner[k] == '"' || inner[k] == '\'') aq = inner[k];
                }
                if (k == inner.size() || (inner[k] == ',' && !aq)) {
                    args.push_back(trim_view(inner.substr(a0, k - a0)));
                    a0 = k + 1;
                }
            }
            if (!args.empty() && !args[0].empty()) {
                std::string cname(args[0]);
                const auto it = env.values.find(cname);
                env.asked |= cname != "list-item"; // that one is known to the layout
                const std::string_view cstyle = args.size() > (is_plural ? 2u : 1u) ? args[is_plural ? 2 : 1] : std::string_view();
                const ListStyle number = cstyle.empty() ? ListStyle::Decimal : parse_list_style(trim_view(cstyle));
                const std::string between = is_plural && args.size() > 1 && args[1].size() > 1 ? unescape_css_string(args[1].substr(1, args[1].size() - 2)) : std::string();
                if (cname == "list-item") {
                    end_text();
                    parts.push_back({between, {}, true, is_plural, number});
                    numbered = true;
                } else if (it == env.values.end()) {
                    res += format_counter(0, number);
                } else {
                    for (size_t k = is_plural ? 0 : it->second.size() - 1; k < it->second.size(); ++k) res += (k && is_plural ? between : "") + format_counter(it->second[k], number);
                }
                any = true;
            }
        } else if (ascii_istarts_with(v.substr(i), "attr(")) {
            const size_t len = function_length(v.substr(i));
            res += attr_text(v.substr(i), len, node);
            i += len;
            any = true;
        } else if (const std::string_view word = v.substr(i, v.find_first_of(" \t\n\"'", i) - i); ascii_ieq(word, "open-quote") || ascii_ieq(word, "no-open-quote")) {
            env.asked = true;
            if (word.size() == 10) res += quote_mark(st, node, env.quotes, false);
            ++env.quotes;
            i += word.size();
            any = true;
        } else if (ascii_ieq(word, "close-quote") || ascii_ieq(word, "no-close-quote")) {
            env.asked = true;
            const bool open = env.quotes > 0;
            if (open) --env.quotes;
            if (word.size() == 11 && open) res += quote_mark(st, node, env.quotes, true);
            i += word.size();
            any = true;
        } else if (const size_t len = ascii_istarts_with(v.substr(i), "url(") || ascii_istarts_with(v.substr(i), "image-set(") || ascii_istarts_with(v.substr(i), "-webkit-image-set(")
                                          ? function_length(v.substr(i)) : 0) {
            end_text();
            parts.push_back({{}, extract_css_url(v.substr(i, len))});
            i += len;
            any = true;
        } else if (is_gradient(v.substr(i))) {
            const size_t end = function_length(v.substr(i));
            end_text();
            parts.emplace_back().fill = content_gradient(v.substr(i, end), cx);
            i += end;
            any = true;
        } else {
            // Skip unrecognized token (e.g. / "alt text")
            if (v[i] == '/') break;
            while (i < n && !is_ascii_space(v[i])) ++i;
        }
    }
    if (any) {
        st.has_content = true;
        const size_t end = v[0] == '"' || v[0] == '\'' ? v.find(v[0], 1) : 0; // most are one short string
        st.written_content = end + 1 == v.size() ? nullptr : std::make_shared<const std::string>(v);
        st.content_parts.reset();
        if (numbered || std::any_of(parts.begin(), parts.end(), [](const auto& p) { return p.picture(); })) {
            end_text();
            st.content_parts = std::make_shared<const std::vector<ComputedStyle::ContentPart>>(std::move(parts));
        }
        st.content = std::move(res);
    }
}

// CSS Lists 3 4: a counter is for the element, what follows it beside it, and everything in them
void apply_counters(const ComputedStyle& st, CounterEnv& env, std::vector<CounterSave>& saves) {
    const auto made_here = [&](const std::string& name) { return std::any_of(saves.begin(), saves.end(), [&](const CounterSave& s) { return s.name == name; }); };
    const auto make = [&](const std::string& name, int value) {
        std::vector<int>& levels = env.values[name];
        if (made_here(name)) {
            levels.back() = value;
        } else {
            levels.push_back(value);
            saves.push_back({name});
        }
    };
    for (const auto& [name, value] : st.counters->reset) make(name, value);
    for (const auto* list : {&st.counters->increment, &st.counters->set})
        for (const auto& [name, value] : *list) {
            if (!env.values.count(name)) make(name, 0);
            int& now = env.values[name].back();
            now = list == &st.counters->set ? value : static_cast<int>(static_cast<unsigned>(now) + static_cast<unsigned>(value));
        }
}

void restore_counters(CounterEnv& env, const std::vector<CounterSave>& saves) {
    for (const CounterSave& s : saves) {
        const auto it = env.values.find(s.name);
        if (it == env.values.end()) continue;
        it->second.pop_back();
        if (it->second.empty()) env.values.erase(it);
    }
}

void erase_custom_prop(ComputedStyle& st, std::string_view prop) {
    if (!st.custom_props || !st.custom_props->lookup(prop)) return;
    if (st.custom_props.use_count() == 1) {
        auto* m = const_cast<CustomPropMap*>(st.custom_props.get());
        m->erase_local(prop);
        return;
    }
    auto m = own_custom_layer(st.custom_props);
    m->erase_local(prop);
    st.custom_props = std::move(m);
}

using RegisteredPropMap = std::unordered_map<std::string, PropertyRule, StringViewHash, StringViewEq>;

bool validate_property_syntax_atom(std::string_view syn, std::string_view val, const CssColor& current_color,
                                   float fp, float root_font, float vw, float vh) {
    syn = trim_view(syn);
    val = trim_view(val);
    if (syn.empty() || val.empty()) return false;
    if (syn == "*") return true;
    // "<length>+" and "<color>#" take one value or a list
    if (syn.size() > 1 && (syn.back() == '+' || syn.back() == '#')) {
        const std::string_view one = trim_view(syn.substr(0, syn.size() - 1));
        const auto fits = [&](std::string_view item) { return validate_property_syntax_atom(one, item, current_color, fp, root_font, vw, vh); };
        if (syn.back() == '#') {
            const auto items = split_top_level(val, ',');
            return std::all_of(items.begin(), items.end(), fits);
        }
        const auto items = split_css_tokens(val);
        return std::all_of(items.begin(), items.end(), fits);
    }
    if (ascii_ieq(syn, "<color>")) {
        CssColor c;
        return parse_color_or_current(val, current_color, c);
    }
    if (ascii_ieq(syn, "<length>")) {
        Length l;
        return parse_length(val, l, fp, root_font, vw, vh) && !l.is_auto() && !l.is_intrinsic() &&
               l.unit != Length::Unit::Percent && l.unit != Length::Unit::Fr &&
               (l.unit != Length::Unit::Calc || std::fabs(l.calc_pct) < 1e-6f);
    }
    if (ascii_ieq(syn, "<percentage>")) {
        float v = 0.0f;
        return val.size() >= 2 && val.back() == '%' && parse_float(val.substr(0, val.size() - 1), v);
    }
    if (ascii_ieq(syn, "<length-percentage>")) {
        Length l;
        return parse_length(val, l, fp, root_font, vw, vh) && !l.is_auto() && !l.is_intrinsic() &&
               l.unit != Length::Unit::Fr;
    }
    if (ascii_ieq(syn, "<number>")) {
        float v = 0.0f;
        return scan_css_number(val, v) == val.size();
    }
    if (ascii_ieq(syn, "<integer>")) {
        int iv = 0;
        return parse_strict_int(val, iv);
    }
    if (ascii_ieq(syn, "<angle>")) {
        float v = 0.0f;
        const size_t u = scan_css_number(val, v);
        if (u == 0) return false;
        std::string_view unit = trim_view(val.substr(u));
        return ascii_ieq(unit, "deg") || ascii_ieq(unit, "rad") || ascii_ieq(unit, "grad") ||
               ascii_ieq(unit, "turn") || (unit.empty() && v == 0.0f);
    }
    if (ascii_ieq(syn, "<custom-ident>")) {
        return !val.empty() && !ascii_ieq(val, "initial") && !ascii_ieq(val, "inherit") && !ascii_ieq(val, "unset");
    }
    if (syn.front() != '<') {
        return syn == val;
    }
    return true;
}

// A syntax string of CSS Properties and Values 5.1
bool is_property_syntax(std::string_view syntax) {
    syntax = trim_view(syntax);
    if (syntax == "*") return true;
    for (bool more = true; more;) {
        const size_t bar = syntax.find('|');
        std::string_view one = trim_view(syntax.substr(0, bar));
        more = bar != std::string_view::npos;
        if (more) syntax.remove_prefix(bar + 1);
        const bool several = !one.empty() && (one.back() == '+' || one.back() == '#');
        if (several) one.remove_suffix(1);
        if (one.empty()) return false;
        if (one.front() == '<') {
            static constexpr std::string_view kTypes[] = {"<angle>", "<color>", "<custom-ident>", "<image>", "<integer>", "<length>", "<length-percentage>", "<number>",
                                                          "<percentage>", "<resolution>", "<string>", "<time>", "<transform-function>", "<url>"};
            if (one == "<transform-list>" ? several : std::find(std::begin(kTypes), std::end(kTypes), one) == std::end(kTypes)) return false;
            continue;
        }
        for (const std::string_view wide : {"initial", "inherit", "unset", "revert", "revert-layer", "default"})
            if (ascii_ieq(one, wide)) return false;
        if (is_ascii_digit(one.front())) return false;
        for (const char c : one)
            if (!is_ascii_alpha(c) && !is_ascii_digit(c) && c != '-' && c != '_' && c != '\\' && static_cast<unsigned char>(c) < 0x80) return false;
    }
    return true;
}

bool validate_property_syntax(std::string_view syntax, std::string_view val, const CssColor& current_color,
                              float fp, float root_font, float vw, float vh) {
    syntax = trim_view(syntax);
    if (syntax == "*") return true;
    size_t pos = 0;
    while (pos <= syntax.size()) {
        size_t bar = syntax.find('|', pos);
        std::string_view branch = (bar == std::string_view::npos) ? syntax.substr(pos) : syntax.substr(pos, bar - pos);
        if (validate_property_syntax_atom(branch, val, current_color, fp, root_font, vw, vh)) return true;
        if (bar == std::string_view::npos) break;
        pos = bar + 1;
    }
    return false;
}

// What a value computes to for its syntax: lengths in px, colors as rgb(); other values stay as they are
std::string computed_by_syntax(std::string_view syntax, std::string_view val, const CssColor& current, float fp, float root_font, float vw, float vh) {
    for (size_t pos = 0; pos <= syntax.size();) {
        const size_t bar = std::min(syntax.find('|', pos), syntax.size());
        const std::string_view one = trim_view(syntax.substr(pos, bar - pos));
        pos = bar + 1;
        const bool length = ascii_istarts_with(one, "<length"), color = ascii_istarts_with(one, "<color>");
        if ((!length && !color) || !validate_property_syntax_atom(one, val, current, fp, root_font, vw, vh)) continue;
        const char sep = one.back() == '#' ? ',' : ' ';
        std::string out;
        const auto add = [&](std::string_view item) {
            item = trim_view(item);
            if (!out.empty()) out += sep == ',' ? ", " : " ";
            CssColor c;
            Length l;
            if (color && !ascii_ieq(item, "currentcolor") && parse_color_or_current(item, current, c)) out += css_color_text(c);
            else if (length && parse_length(item, l, fp, root_font, vw, vh) && !l.is_auto() && !l.is_intrinsic() && l.unit != Length::Unit::Percent && l.calc_pct == 0.0f && !l.math) out += css_px_text(l.resolve(0.0f, fp, root_font, vw, vh));
            else out += item;
        };
        if (one.back() == '>') add(val);
        else if (sep == ',') for (const auto item : split_top_level(val, ',')) add(item);
        else for (const auto item : split_css_tokens(val)) add(item);
        return out;
    }
    return std::string(val);
}

enum class CssWideKw : uint8_t { Unset, Initial, Inherit };

// CSS Align 4: one value of align-items, justify-self and so on; `other` for auto and normal. False: not a value
bool parse_alignment(std::string_view val, AlignItems other, bool inline_axis, AlignItems& out) {
    auto toks = split_css_tokens(val);
    if (toks.empty() || toks.size() > 2) return false;
    const auto is = [&](size_t i, const char* word) { return ascii_ieq(toks[i], word); };
    const size_t n = toks.size() - 1;
    if (is(n, "baseline")) {
        if (n && !is(0, "first") && !is(0, "last")) return false;
        out = is(0, "last") ? AlignItems::LastBaseline : AlignItems::Baseline;
        return true;
    }
    const bool safe = n && is(0, "safe");
    if (n && !safe && !is(0, "unsafe") && !(is(0, "legacy") && inline_axis)) return false;
    if (is(n, "center")) out = AlignItems::Center;
    else if (is(n, "flex-start")) out = AlignItems::FlexStart;
    else if (is(n, "flex-end")) out = AlignItems::FlexEnd;
    else if (is(n, "start")) out = AlignItems::Start;
    else if (is(n, "end")) out = AlignItems::End;
    else if (inline_axis && is(n, "left")) out = AlignItems::Left;
    else if (inline_axis && is(n, "right")) out = AlignItems::Right;
    else if (is(n, "self-start")) out = AlignItems::SelfStart;
    else if (is(n, "self-end")) out = AlignItems::SelfEnd;
    else if (n) return false;
    else if (is(n, "stretch")) out = AlignItems::Stretch;
    else if (is(n, "normal") || is(n, other == AlignItems::Auto ? "auto" : inline_axis ? "legacy" : "normal")) out = other;
    else return false;
    if (n) out = safe ? safe_align(out) : is(0, "unsafe") ? unsafe_align(out) : out;
    return true;
}

// The same of justify-content and align-content
bool parse_distribution(std::string_view val, bool inline_axis, JustifyContent& out) {
    auto toks = split_css_tokens(val);
    if (toks.empty() || toks.size() > 2) return false;
    const auto is = [&](size_t i, const char* word) { return ascii_ieq(toks[i], word); };
    const size_t n = toks.size() - 1;
    if (!inline_axis && is(n, "baseline")) {
        if (n && !is(0, "first") && !is(0, "last")) return false;
        out = n && is(0, "last") ? JustifyContent::LastBaseline : JustifyContent::Baseline;
        return true;
    }
    const bool safe = n && is(0, "safe");
    if (n && !safe && !is(0, "unsafe")) return false;
    if (is(n, "center")) out = JustifyContent::Center;
    else if (is(n, "flex-start")) out = JustifyContent::FlexStart;
    else if (is(n, "flex-end")) out = JustifyContent::FlexEnd;
    else if (is(n, "start")) out = JustifyContent::Start;
    else if (is(n, "end")) out = JustifyContent::End;
    else if (inline_axis && is(n, "left")) out = JustifyContent::Left;
    else if (inline_axis && is(n, "right")) out = JustifyContent::Right;
    else if (n) return false;
    else if (is(n, "space-between")) out = JustifyContent::SpaceBetween;
    else if (is(n, "space-around")) out = JustifyContent::SpaceAround;
    else if (is(n, "space-evenly")) out = JustifyContent::SpaceEvenly;
    else if (is(n, "normal") || is(n, "stretch")) out = JustifyContent::Stretch;
    else return false;
    if (n) out = safe ? safe_align(out) : is(0, "unsafe") ? unsafe_align(out) : out;
    return true;
}

// The two halves of place-items and its like: align-* takes the first, justify-* the second. One value is for both
std::pair<std::string_view, std::string_view> split_placement(std::string_view val) {
    val = trim_view(val);
    const auto toks = split_css_tokens(val);
    if (toks.empty()) return {val, val};
    const std::string_view f = toks[0];
    const bool two = ascii_ieq(f, "first") || ascii_ieq(f, "last") || ascii_ieq(f, "safe") || ascii_ieq(f, "unsafe") || ascii_ieq(f, "legacy");
    const size_t n = two && toks.size() > 1 ? 2 : 1;
    if (toks.size() <= n) return {val, val};
    const size_t at = static_cast<size_t>(toks[n].data() - val.data());
    return {trim_view(val.substr(0, at)), val.substr(at)};
}

// False when the value is not one of the property; the style is as before then
bool apply_alignment(PropId pid, std::string_view val, ComputedStyle& st) {
    const auto [a, j] = split_placement(val);
    const auto said = [&](uint8_t bit, std::string_view part) {
        const bool item = bit >= kAlignSelfWord, on = ascii_ieq(part, item ? "normal" : "stretch");
        st.align_words = static_cast<uint8_t>(on ? st.align_words | bit : st.align_words & ~bit);
    };
    const auto one = [&](uint8_t bit, bool valid) {
        if (valid) said(bit, trim_view(val));
        return valid;
    };
    switch (pid) {
    case PropId::JustifyContent: return one(kJustifyContentWord, parse_distribution(val, true, st.justify_content));
    case PropId::AlignContent: return one(kAlignContentWord, parse_distribution(val, false, st.align_content));
    case PropId::AlignItems: return one(kAlignItemsWord, parse_alignment(val, AlignItems::Stretch, false, st.align_items));
    case PropId::JustifyItems: return one(kJustifyItemsWord, parse_alignment(val, AlignItems::Stretch, true, st.justify_items));
    case PropId::AlignSelf: return one(kAlignSelfWord, parse_alignment(val, AlignItems::Auto, false, st.align_self));
    case PropId::JustifySelf: return one(kJustifySelfWord, parse_alignment(val, AlignItems::Auto, true, st.justify_self));
    case PropId::PlaceContent: {
        JustifyContent ac = st.align_content, jc = st.justify_content;
        if (!parse_distribution(a, false, ac)) return false;
        if (a.data() == j.data() && plain_align(ac) >= JustifyContent::Baseline) jc = JustifyContent::Start; // CSS Align 5.1: one value
        else if (!parse_distribution(j, true, jc)) return false;
        st.align_content = ac;
        st.justify_content = jc;
        said(kAlignContentWord, a);
        said(kJustifyContentWord, j);
        return true;
    }
    default: {
        const bool self = pid == PropId::PlaceSelf;
        const AlignItems other = self ? AlignItems::Auto : AlignItems::Stretch;
        AlignItems al = other, ju = other;
        if (!parse_alignment(a, other, false, al) || !parse_alignment(j, other, true, ju)) return false;
        (self ? st.align_self : st.align_items) = al;
        (self ? st.justify_self : st.justify_items) = ju;
        said(self ? kAlignSelfWord : kAlignItemsWord, a);
        said(self ? kJustifySelfWord : kJustifyItemsWord, j);
        return true;
    }
    }
}

// Properties with a field that says less than their text, by their name in the table of texts
std::string_view text_name(PropId pid) {
    switch (pid) {
    case PropId::Appearance: return "appearance";
    case PropId::AspectRatio: return "aspect-ratio";
    case PropId::BreakInside: return "break-inside";
    case PropId::Clip: return "clip";
    case PropId::Contain: return "contain";
    case PropId::Display: return "display";
    case PropId::FontFeatureSettings: return "font-feature-settings";
    case PropId::Isolation: return "isolation";
    case PropId::PointerEvents: return "pointer-events";
    case PropId::Visibility: return "visibility";
    case PropId::WillChange: return "will-change";
    default: return {};
    }
}
void apply_svg_decl(ComputedStyle& st, const ComputedStyle* parent, std::string_view prop, std::string_view val, float root_font, float vw, float vh);

// CSS Grid 2 9: the names behind "subgrid", a list for each line; repeat() with a number
GridLineNameList subgrid_line_names(const SmallTokens<8>& toks) {
    GridLineNameList out;
    const auto add = [&](std::string_view t) {
        if (t.size() < 2 || t.front() != '[' || t.back() != ']') return;
        auto& names = out.emplace_back();
        for (const std::string_view name : split_ws(t.substr(1, t.size() - 2))) names.emplace_back(name);
    };
    for (size_t i = 1; i < toks.size(); ++i) {
        const std::string_view t = toks[i];
        float times = 0.0f;
        const size_t comma = ascii_istarts_with(t, "repeat(") ? t.find(',') : std::string_view::npos;
        if (comma == std::string_view::npos || !parse_number(trim_view(t.substr(7, comma - 7)), times)) {
            add(t);
            continue;
        }
        const auto inner = split_css_tokens(t.substr(comma + 1, t.size() - comma - 2));
        for (int n = static_cast<int>(std::min(times, 1000.0f)); n-- > 0;) for (const auto& name : inner) add(name);
    }
    return out;
}

TextAlign text_align_of(std::string_view v) {
    if (ascii_istarts_with(v, "-webkit-")) v.remove_prefix(8);
    return ascii_ieq(v, "left") ? TextAlign::Left : ascii_ieq(v, "right") ? TextAlign::Right : ascii_ieq(v, "center") || v == "-internal-center" ? TextAlign::Center
         : ascii_ieq(v, "justify") ? TextAlign::Justify : ascii_ieq(v, "end") ? TextAlign::End : TextAlign::Start;
}

} // namespace

PhysicalProp physical_prop(PropId id, const ComputedStyle& st) {
    using P = PropId;
    const bool rtl = st.direction == Direction::Rtl, upright = st.writing_mode == WritingMode::HorizontalTb;
    // From the top clockwise
    const size_t inline_start = upright ? (rtl ? 1 : 3) : (rtl ? 2 : 0);
    const size_t block_start = upright ? 0 : st.writing_mode == WritingMode::VerticalRl ? 1 : 3;
    const size_t inline_end = (inline_start + 2) % 4, block_end = (block_start + 2) % 4;
    static constexpr P kInset[] = {P::Top, P::Right, P::Bottom, P::Left}, kMargin[] = {P::MarginTop, P::MarginRight, P::MarginBottom, P::MarginLeft},
        kPadding[] = {P::PaddingTop, P::PaddingRight, P::PaddingBottom, P::PaddingLeft}, kBorder[] = {P::BorderTop, P::BorderRight, P::BorderBottom, P::BorderLeft},
        kWidth[] = {P::BorderTopWidth, P::BorderRightWidth, P::BorderBottomWidth, P::BorderLeftWidth}, kStyle[] = {P::BorderTopStyle, P::BorderRightStyle, P::BorderBottomStyle, P::BorderLeftStyle},
        kColor[] = {P::BorderTopColor, P::BorderRightColor, P::BorderBottomColor, P::BorderLeftColor};
    const auto corner = [&](size_t block, size_t inl) {
        const size_t v = upright ? block : inl, h = upright ? inl : block;
        return PhysicalProp{v == 0 ? (h == 3 ? P::BorderTopLeftRadius : P::BorderTopRightRadius) : h == 3 ? P::BorderBottomLeftRadius : P::BorderBottomRightRadius};
    };
    switch (id) {
#define BRWSR_LOGICAL(Name, sides) \
    case P::Name##BlockStart: return {sides[block_start]}; \
    case P::Name##BlockEnd: return {sides[block_end]}; \
    case P::Name##InlineStart: return {sides[inline_start]}; \
    case P::Name##InlineEnd: return {sides[inline_end]}; \
    case P::Name##Block: return {sides[block_start], sides[block_end]}; \
    case P::Name##Inline: return {sides[inline_start], sides[inline_end]};
    BRWSR_LOGICAL(Inset, kInset)
    BRWSR_LOGICAL(Margin, kMargin)
    BRWSR_LOGICAL(Padding, kPadding)
    BRWSR_LOGICAL(Border, kBorder)
#undef BRWSR_LOGICAL
#define BRWSR_LOGICAL(Part, sides) \
    case P::BorderBlockStart##Part: return {sides[block_start]}; \
    case P::BorderBlockEnd##Part: return {sides[block_end]}; \
    case P::BorderInlineStart##Part: return {sides[inline_start]}; \
    case P::BorderInlineEnd##Part: return {sides[inline_end]}; \
    case P::BorderBlock##Part: return {sides[block_start], sides[block_end]}; \
    case P::BorderInline##Part: return {sides[inline_start], sides[inline_end]};
    BRWSR_LOGICAL(Width, kWidth)
    BRWSR_LOGICAL(Style, kStyle)
    BRWSR_LOGICAL(Color, kColor)
#undef BRWSR_LOGICAL
    case P::BorderStartStartRadius: return corner(block_start, inline_start);
    case P::BorderStartEndRadius: return corner(block_start, inline_end);
    case P::BorderEndStartRadius: return corner(block_end, inline_start);
    case P::BorderEndEndRadius: return corner(block_end, inline_end);
    case P::InlineSize: return {upright ? P::Width : P::Height};
    case P::BlockSize: return {upright ? P::Height : P::Width};
    case P::MinInlineSize: return {upright ? P::MinWidth : P::MinHeight};
    case P::MinBlockSize: return {upright ? P::MinHeight : P::MinWidth};
    case P::MaxInlineSize: return {upright ? P::MaxWidth : P::MaxHeight};
    case P::MaxBlockSize: return {upright ? P::MaxHeight : P::MaxWidth};
    default: return {id};
    }
}

namespace {

size_t corner_index(PropId pid) {
    return pid == PropId::BorderTopLeftRadius ? 0 : pid == PropId::BorderTopRightRadius ? 1 : pid == PropId::BorderBottomRightRadius ? 2 : 3;
}

void copy_border_image(ComputedStyle& st, const ComputedStyle& from, PropId pid) {
    if (pid == PropId::BorderImage || !(st.border_image.p || from.border_image.p)) {
        st.border_image = from.border_image;
        return;
    }
    BorderImage b = st.border_image.get();
    const BorderImage other = from.border_image.get();
    if (pid == PropId::BorderImageSource) b.source = other.source;
    else if (pid == PropId::BorderImageWidth) b.width = other.width;
    else if (pid == PropId::BorderImageOutset) b.outset = other.outset;
    else if (pid == PropId::BorderImageSlice) {
        b.slice = other.slice;
        b.fill = other.fill;
    } else {
        b.repeat_x = other.repeat_x;
        b.repeat_y = other.repeat_y;
    }
    st.border_image.p = std::make_shared<const BorderImage>(std::move(b));
}

void copy_corners(ComputedStyle& st, const ComputedStyle& from, PropId pid) {
    if (pid == PropId::BorderRadius) {
        st.corners = from.corners;
        return;
    }
    CornerStyle c = st.corners.get();
    const CornerStyle other = from.corners.get();
    const size_t i = corner_index(pid);
    c.x[i] = other.x[i];
    c.y[i] = other.y[i];
    st.corners.set(c);
}

bool line_style_of(std::string_view w, TextLineStyle& out) {
    static constexpr std::string_view kNames[] = {"solid", "double", "dotted", "dashed", "wavy"};
    for (size_t i = 0; i < std::size(kNames); ++i)
        if (ascii_ieq(w, kNames[i])) { out = static_cast<TextLineStyle>(i); return true; }
    return false;
}

// The words of text-decoration-line, each only once and `none` alone
struct LineWords {
    bool under = false, over = false, through = false, blink = false, none = false;
    bool take(std::string_view w) {
        if (none) return false;
        if (ascii_ieq(w, "none")) return !(under || over || through || blink) && (none = true);
        for (const auto& [name, on] : {std::pair<std::string_view, bool*>{"underline", &under}, {"overline", &over}, {"line-through", &through}, {"blink", &blink}})
            if (ascii_ieq(w, name)) return !std::exchange(*on, true);
        return false;
    }
};

// The text-decoration shorthand; empty parts are not in it
struct DecorationParts {
    LineWords words;
    std::string_view style, color, thickness;
};

bool split_decoration(std::string_view val, DecorationParts& out) {
    const auto once = [](std::string_view& to, std::string_view tok) { return to.empty() && (to = tok, true); };
    const auto tokens = split_css_tokens(val);
    for (const std::string_view tok : tokens) {
        TextLineStyle style;
        CssColor c;
        Length l;
        const bool ok = out.words.take(tok) ? true
                      : line_style_of(tok, style) ? once(out.style, tok)
                      : ascii_ieq(tok, "auto") || ascii_ieq(tok, "from-font") || (parse_length(tok, l) && !l.is_intrinsic()) ? once(out.thickness, tok)
                      : (ascii_ieq(tok, "currentcolor") || parse_color_or_current(tok, Color{}, c)) && once(out.color, tok);
        if (!ok) return false;
    }
    return !tokens.empty();
}

uint8_t synthesis_bit(PropId pid) {
    return pid == PropId::FontSynthesisWeight ? kSynthWeight : pid == PropId::FontSynthesisStyle ? kSynthStyle : kSynthSmallCaps;
}

// Of the value or, without one, by the <meta> of the page. Light where both are allowed, as the user prefers that
bool uses_dark(const std::string* scheme, bool page) {
    if (!scheme) return page;
    bool dark = false;
    for (std::string_view w : split_css_tokens(*scheme)) {
        if (w == "light") return false;
        dark = dark || w == "dark";
    }
    return dark;
}

// HTML 4.2.5.1: the first <meta name=color-scheme> with a valid value
bool page_wants_dark(const Document& doc) {
    const Node* top = doc.document_element();
    if (!top) return false;
    for (const auto& head : top->children) {
        if (!head->is_element() || head->tag != "head") continue;
        for (const auto& n : head->children) {
            if (!n->is_element() || n->tag != "meta" || !ascii_ieq(trim_view(n->attr("name")), "color-scheme")) continue;
            if (const std::string text = color_scheme_text(n->attr("content")); !text.empty()) return uses_dark(&text, false);
        }
    }
    return false;
}

template <class Change>
void set_ink(ComputedStyle& st, Change change) {
    TextInk ink = st.text_ink ? *st.text_ink : TextInk{};
    change(ink);
    st.text_ink = ink == TextInk{} ? nullptr : std::make_shared<const TextInk>(std::move(ink));
}

void copy_ink(TextInk& to, const TextInk& from, PropId pid) {
    if (pid == PropId::TextShadow) to.shadows = from.shadows;
    if (pid == PropId::WebkitTextFillColor) to.fill = from.fill;
    if (pid == PropId::WebkitTextStroke || pid == PropId::WebkitTextStrokeWidth) to.stroke = from.stroke;
    if (pid == PropId::WebkitTextStroke || pid == PropId::WebkitTextStrokeColor) to.stroke_color = from.stroke_color;
}

// Applies CSS-wide keywords (`inherit`, `initial`, `unset`) to any property per CSS Cascade L4 §7.3.
template <typename F>
void change_anchor(ComputedStyle& st, F&& change) {
    AnchorStyle a = st.anchor ? *st.anchor : AnchorStyle{};
    change(a);
    st.anchor = a == AnchorStyle{} ? nullptr : std::make_shared<const AnchorStyle>(std::move(a));
}

void copy_anchor_property(ComputedStyle& st, const ComputedStyle& from, PropId pid) {
    const AnchorStyle src = from.anchor ? *from.anchor : AnchorStyle{};
    change_anchor(st, [&](AnchorStyle& a) {
        if (pid == PropId::AnchorName) a.names = src.names;
        else if (pid == PropId::AnchorScope) a.scope = src.scope, a.scope_all = src.scope_all;
        else if (pid == PropId::PositionAnchor) a.target = src.target;
        else if (pid == PropId::PositionArea) a.area = src.area;
        if (pid == PropId::PositionTry || pid == PropId::PositionTryFallbacks) a.tries = src.tries;
        if (pid == PropId::PositionTry || pid == PropId::PositionTryOrder) a.order = src.order;
    });
}

// The values that `pid` sets, and for the alignment the word that an AlignItems lacks
std::array<bool, static_cast<size_t>(AnchorSlot::Count)> anchor_slots(PropId pid) {
    const bool all = pid == PropId::Inset;
    return {all || pid == PropId::Left, all || pid == PropId::Right, all || pid == PropId::Top, all || pid == PropId::Bottom, pid == PropId::Width, pid == PropId::Height};
}

// Called for each value of these properties
void set_anchor_value(ComputedStyle& st, PropId pid, std::string_view text) {
    const auto of = anchor_slots(pid);
    const bool x = pid == PropId::JustifySelf || pid == PropId::PlaceSelf, y = pid == PropId::AlignSelf || pid == PropId::PlaceSelf;
    if ((!st.anchor && text.empty()) || !(x || y || std::find(of.begin(), of.end(), true) != of.end())) return;
    change_anchor(st, [&](AnchorStyle& a) {
        for (size_t i = 0; i < of.size(); ++i) if (of[i]) a.values[i] = text;
        if (x) a.center_x = !text.empty();
        if (y) a.center_y = !text.empty();
    });
}

void apply_css_wide_keyword(ComputedStyle& st, const ComputedStyle* parent, PropId pid, CssWideKw kw) {
    const PhysicalProp physical = physical_prop(pid, st);
    if (physical.second != PropId::Unknown) apply_css_wide_keyword(st, parent, physical.second, kw);
    pid = physical.first;
    if (const std::string_view text = text_name(pid); !text.empty())
        apply_svg_decl(st, parent, text, kw == CssWideKw::Inherit ? "inherit" : kw == CssWideKw::Initial ? "initial" : "unset", 16.0f, 0.0f, 0.0f);
    static const ComputedStyle initial;
    const ComputedStyle& inh = parent ? *parent : initial;
    const ComputedStyle& reset_src = (kw == CssWideKw::Inherit) ? inh : initial;
    const ComputedStyle& inh_src = (kw == CssWideKw::Initial) ? initial : inh;
    set_anchor_value(st, pid, {});
    auto reset = [&](auto... f) { ((st.*f = reset_src.*f), ...); };
    auto inherit = [&](auto... f) { ((st.*f = inh_src.*f), ...); };
    auto reset_part = [&](auto part, auto... f) { // of a RarePart
        if ((st.*part).same(reset_src.*part)) return;
        auto& to = (st.*part).edit();
        ((to.*f = (*(reset_src.*part)).*f), ...);
    };
    using S = ComputedStyle;
    const auto align_word = [&](int bits) { st.align_words = static_cast<uint8_t>((st.align_words & ~bits) | (reset_src.align_words & bits)); };
    const auto reset_border = [&](bool width, bool style, bool color) {
        const bool inherited = kw == CssWideKw::Inherit;
        for (size_t i = 0; i < 4; ++i) {
            if (const int only = border_side(pid); only >= 0 && static_cast<size_t>(only) != i) continue;
            const BorderSide& side = kBorderSides[i];
            const unsigned bit = 1u << i;
            if (width) st.*side.width = inherited ? inh.*side.width : kMediumLine * st.zoom;
            if (style) st.*side.style = inherited ? inh.*side.style : BorderStyle::None;
            if (!color) continue;
            st.*side.color = inh.*side.color;
            st.border_color_unset = static_cast<uint8_t>(inherited ? st.border_color_unset & ~bit : st.border_color_unset | bit);
        }
    };

    switch (pid) {
    case PropId::Display: reset(&S::display, &S::flow_root); break;
    case PropId::Position: reset(&S::position); break;
    case PropId::Float: reset(&S::float_mode); break;
    case PropId::Clear: reset(&S::clear_mode); break;
    case PropId::Visibility: inherit(&S::visible); break;
    case PropId::PointerEvents: inherit(&S::pointer_events_none); break;
    case PropId::ListStyle: inherit(&S::list_style, &S::list_string, &S::list_image, &S::list_style_inside); break;
    case PropId::ListStyleType: inherit(&S::list_style, &S::list_string); break;
    case PropId::ListStyleImage: inherit(&S::list_image); break;
    case PropId::ListStylePosition: inherit(&S::list_style_inside); break;
    case PropId::Quotes: inherit(&S::quotes); break;
    case PropId::Hyphens: inherit(&S::hyphens); break;
    case PropId::HyphenateCharacter: inherit(&S::hyphen); break;
    case PropId::Appearance: reset(&S::appearance_none); break;
    case PropId::BoxSizing: reset(&S::box_sizing); break;
    case PropId::Overflow: reset(&S::overflow, &S::overflow_x, &S::overflow_y); break;
    case PropId::OverflowX: reset(&S::overflow_x); break;
    case PropId::OverflowY: reset(&S::overflow_y); break;
    case PropId::ObjectFit: reset(&S::object_fit); break;
    case PropId::ObjectPosition: reset(&S::object_x, &S::object_y); break;
    case PropId::AspectRatio: reset(&S::aspect_ratio, &S::aspect_ratio_auto); break;
    case PropId::Clip: reset(&S::clip); break;
    case PropId::ClipPath: reset(&S::clip_path); break;
    case PropId::Filter:
        reset(&S::filters);
        break;
    case PropId::BackdropFilter: reset(&S::backdrop_filters); break;
    case PropId::MixBlendMode: reset(&S::mix_blend_mode); break;
    case PropId::Isolation:
    case PropId::WillChange: reset(&S::isolate); break;
    case PropId::Contain: reset(&S::isolate, &S::contain_layout, &S::contain_w, &S::contain_h); break;
    case PropId::ContentVisibility: reset(&S::content_visibility); break;
    case PropId::ContainIntrinsicSize: reset(&S::intrinsic_w, &S::intrinsic_h, &S::intrinsic_auto_w, &S::intrinsic_auto_h); break;
    case PropId::ContainIntrinsicWidth: reset(&S::intrinsic_w, &S::intrinsic_auto_w); break;
    case PropId::ContainIntrinsicHeight: reset(&S::intrinsic_h, &S::intrinsic_auto_h); break;
    case PropId::ContainerType: reset(&S::container_type); break;
    case PropId::ContainerName: reset(&S::container_names); break;
    case PropId::ContainerShorthand: reset(&S::container_type, &S::container_names); break;
    case PropId::ViewTransitionName:
    case PropId::ViewTransitionClass: {
        const TransitionName from = reset_src.transition_name ? *reset_src.transition_name : TransitionName{};
        TransitionName t = st.transition_name ? *st.transition_name : TransitionName{};
        if (pid == PropId::ViewTransitionName) t.name = from.name;
        else t.classes = from.classes;
        st.transition_name = t == TransitionName{} ? nullptr : std::make_shared<const TransitionName>(std::move(t));
        break;
    }
    case PropId::ZIndex: reset(&S::z_index, &S::z_index_auto); break;
    case PropId::CounterReset: reset_part(&S::counters, &CounterStyle::reset); break;
    case PropId::CounterIncrement: reset_part(&S::counters, &CounterStyle::increment); break;
    case PropId::CounterSet: reset_part(&S::counters, &CounterStyle::set); break;
    case PropId::Content: reset(&S::has_content, &S::content, &S::content_parts); break;
    case PropId::Width: reset(&S::width); break;
    case PropId::Height: reset(&S::height); break;
    case PropId::MinWidth:
        st.min_width = (kw == CssWideKw::Inherit && parent) ? parent->min_width : Length::auto_len();
        break;
    case PropId::MaxWidth: reset(&S::max_width); break;
    case PropId::MinHeight:
        st.min_height = (kw == CssWideKw::Inherit && parent) ? parent->min_height : Length::auto_len();
        break;
    case PropId::MaxHeight: reset(&S::max_height); break;
    case PropId::Top: reset(&S::top); break;
    case PropId::Right: reset(&S::right); break;
    case PropId::Bottom: reset(&S::bottom); break;
    case PropId::AnchorName: case PropId::AnchorScope: case PropId::PositionAnchor: case PropId::PositionArea: case PropId::PositionTry: case PropId::PositionTryFallbacks: case PropId::PositionTryOrder:
        copy_anchor_property(st, reset_src, pid);
        break;
    case PropId::Left: reset(&S::left); break;
    case PropId::Inset: reset(&S::top, &S::right, &S::bottom, &S::left); break;
    case PropId::Margin: reset(&S::margin); break;
    case PropId::MarginTop: st.margin.top = reset_src.margin.top; break;
    case PropId::MarginRight: st.margin.right = reset_src.margin.right; break;
    case PropId::MarginBottom: st.margin.bottom = reset_src.margin.bottom; break;
    case PropId::MarginLeft: st.margin.left = reset_src.margin.left; break;
    case PropId::Padding: reset(&S::padding); break;
    case PropId::PaddingTop: st.padding.top = reset_src.padding.top; break;
    case PropId::PaddingRight: st.padding.right = reset_src.padding.right; break;
    case PropId::PaddingBottom: st.padding.bottom = reset_src.padding.bottom; break;
    case PropId::PaddingLeft: st.padding.left = reset_src.padding.left; break;
    case PropId::Border: copy_border_image(st, reset_src, PropId::BorderImage); [[fallthrough]];
    case PropId::BorderTop:
    case PropId::BorderRight:
    case PropId::BorderBottom:
    case PropId::BorderLeft: reset_border(true, true, true); break;
    case PropId::BorderStyle:
    case PropId::BorderTopStyle:
    case PropId::BorderRightStyle:
    case PropId::BorderBottomStyle:
    case PropId::BorderLeftStyle: reset_border(false, true, false); break;
    case PropId::BorderColor:
    case PropId::BorderTopColor:
    case PropId::BorderRightColor:
    case PropId::BorderBottomColor:
    case PropId::BorderLeftColor: reset_border(false, false, true); break;
    case PropId::BorderWidth:
    case PropId::BorderTopWidth:
    case PropId::BorderRightWidth:
    case PropId::BorderBottomWidth:
    case PropId::BorderLeftWidth: reset_border(true, false, false); break;
    case PropId::BorderRadius:
    case PropId::BorderTopLeftRadius:
    case PropId::BorderTopRightRadius:
    case PropId::BorderBottomRightRadius:
    case PropId::BorderBottomLeftRadius:
        copy_corners(st, reset_src, pid);
        break;
    case PropId::BorderImage:
    case PropId::BorderImageSource:
    case PropId::BorderImageSlice:
    case PropId::BorderImageWidth:
    case PropId::BorderImageOutset:
    case PropId::BorderImageRepeat: copy_border_image(st, reset_src, pid); break;
    case PropId::BorderSpacing: inherit(&S::border_spacing, &S::border_spacing_y); break;
    case PropId::BorderCollapse: inherit(&S::border_collapse); break;
    case PropId::TableLayout: reset(&S::table_layout_fixed); break;
    case PropId::Outline:
        reset(&S::outline_width, &S::outline_style, &S::outline_color);
        st.border_color_unset = static_cast<uint8_t>(kw == CssWideKw::Inherit ? st.border_color_unset & ~kOutlineColorUnset : st.border_color_unset | kOutlineColorUnset);
        break;
    case PropId::OutlineWidth: reset(&S::outline_width); break;
    case PropId::OutlineStyle: reset(&S::outline_style); break;
    case PropId::OutlineColor:
        st.outline_color = inh.outline_color;
        st.border_color_unset = static_cast<uint8_t>(kw == CssWideKw::Inherit ? st.border_color_unset & ~kOutlineColorUnset : st.border_color_unset | kOutlineColorUnset);
        break;
    case PropId::OutlineOffset: reset(&S::outline_offset); break;
    case PropId::Transform:
        reset(&S::transforms);
        break;
    case PropId::Translate: reset(&S::own_translate); break;
    case PropId::Rotate: reset(&S::own_rotate); break;
    case PropId::Scale: reset(&S::own_scale); break;
    case PropId::TransformOrigin: reset(&S::transform_origin_x, &S::transform_origin_y, &S::transform_origin_z); break;
    case PropId::TransformStyle: reset(&S::preserve_3d); break;
    case PropId::Perspective: reset(&S::perspective); break;
    case PropId::PerspectiveOrigin: reset(&S::perspective_origin_x, &S::perspective_origin_y); break;
    case PropId::BackfaceVisibility: reset(&S::backface_hidden); break;
    case PropId::BackgroundImage:
    case PropId::BackgroundSize:
    case PropId::BackgroundRepeat:
    case PropId::BackgroundOrigin:
    case PropId::BackgroundClip:
    case PropId::BackgroundAttachment:
    case PropId::BackgroundBlendMode:
    case PropId::BackgroundPosition:
    case PropId::BackgroundPositionX:
    case PropId::BackgroundPositionY: {
        static const FillStyle initial;
        const FillStyle& from = kw == CssWideKw::Inherit && inh.bg.p ? *inh.bg.p : initial;
        if (!st.bg.p && &from == &initial) break;
        FillStyle b = st.bg.p ? *st.bg.p : initial;
        copy_mask_property(b, from, "mask-" + std::string(background_part(pid)));
        st.bg.p = std::make_shared<const FillStyle>(std::move(b));
        break;
    }
    case PropId::WebkitTextFillColor:
    case PropId::WebkitTextStroke:
    case PropId::WebkitTextStrokeWidth:
    case PropId::WebkitTextStrokeColor:
    case PropId::TextShadow:
        set_ink(st, [&](TextInk& ink) { copy_ink(ink, inh_src.text_ink ? *inh_src.text_ink : TextInk{}, pid); });
        break;
    case PropId::Background: reset(&S::background, &S::bg); break;
    case PropId::BackgroundColor: reset(&S::background); break;
    case PropId::Color:
        inherit(&S::color);
        if (st.dark && (kw == CssWideKw::Initial || !parent)) st.color = Color::white();
        break;
    case PropId::ColorScheme: inherit(&S::color_scheme); break;
    case PropId::Fill: {
        inherit(&S::svg_fill, &S::svg_fill_current);
        const std::string* url = kw != CssWideKw::Initial && parent ? parent->svg.find("fill") : nullptr;
        const std::string value = url ? *url : std::string();
        st.svg.set("fill", url ? &value : nullptr);
        break;
    }
    case PropId::AnimationName:
    case PropId::AnimationDuration:
    case PropId::AnimationDelay:
    case PropId::AnimationIterationCount:
    case PropId::AnimationDirection:
    case PropId::AnimationFillMode:
    case PropId::AnimationComposition:
    case PropId::AnimationTimeline:
    case PropId::AnimationRange:
    case PropId::AnimationRangeStart:
    case PropId::AnimationRangeEnd:
    case PropId::AnimationPlayState:
    case PropId::AnimationTimingFunction:
    case PropId::Animation: {
        static const AnimationStyle initial;
        AnimationStyle a = st.animation.p ? *st.animation.p : initial;
        copy_animation_property(a, kw == CssWideKw::Inherit && inh.animation.p ? *inh.animation.p : initial, pid);
        st.animation.p = std::make_shared<const AnimationStyle>(std::move(a));
        break;
    }
    case PropId::TransitionProperty:
    case PropId::TransitionDuration:
    case PropId::TransitionDelay:
    case PropId::TransitionBehavior:
    case PropId::TransitionTimingFunction:
    case PropId::Transition: {
        static const TransitionStyle initial;
        TransitionStyle t = st.transition.p ? *st.transition.p : initial;
        copy_transition_property(t, kw == CssWideKw::Inherit && inh.transition.p ? *inh.transition.p : initial, pid);
        st.transition.p = std::make_shared<const TransitionStyle>(std::move(t));
        break;
    }
    case PropId::Opacity: reset(&S::opacity); break;
    case PropId::BoxShadow: reset(&S::shadows); break;
    case PropId::Font:
        inherit(&S::font_weight, &S::font_italic, &S::font_size, &S::font_size_absolute, &S::line_height, &S::line_height_px, &S::font_family, &S::font_families, &S::font_axes);
        break;
    case PropId::FontSize: inherit(&S::font_size, &S::font_size_absolute); break;
    case PropId::FontWeight: inherit(&S::font_weight); break;
    case PropId::FontStyle: inherit(&S::font_italic); break;
    case PropId::FontFamily: inherit(&S::font_family, &S::font_families); break;
    case PropId::LineHeight: inherit(&S::line_height, &S::line_height_px); break;
    case PropId::TextAlign: inherit(&S::text_align, &S::block_align); break;
    case PropId::TextAlignLast: inherit(&S::text_align_last); break;
    case PropId::TextWrapMode:
    case PropId::WhiteSpaceCollapse: inherit(&S::white_space); break;
    case PropId::Direction: inherit(&S::direction); break;
    case PropId::UnicodeBidi: inherit(&S::unicode_bidi); break;
    case PropId::WritingMode: inherit(&S::writing_mode); break;
    case PropId::TextOverflow: reset(&S::text_ellipsis); break;
    case PropId::WebkitLineClamp:
    case PropId::LineClamp: reset(&S::line_clamp); break;
    case PropId::LetterSpacing: inherit(&S::letter_spacing); break;
    case PropId::WordSpacing: inherit(&S::word_spacing); break;
    case PropId::FontVariant: inherit(&S::font_ligatures, &S::font_numeric, &S::font_caps, &S::font_east_asian); break;
    case PropId::FontVariantLigatures: inherit(&S::font_ligatures); break;
    case PropId::FontVariantNumeric: inherit(&S::font_numeric); break;
    case PropId::FontVariantCaps: inherit(&S::font_caps); break;
    case PropId::FontVariantEastAsian: inherit(&S::font_east_asian); break;
    case PropId::FontKerning: inherit(&S::font_kerning); break;
    case PropId::FontFeatureSettings: inherit(&S::no_ligatures, &S::font_features); break;
    case PropId::FontSynthesis: inherit(&S::no_synthesis); break;
    case PropId::FontStretch: case PropId::FontVariationSettings: case PropId::FontOpticalSizing: {
        FontAxes a = st.font_axes.get(), from = inh_src.font_axes.get();
        if (pid == PropId::FontStretch) a.stretch = from.stretch;
        else if (pid == PropId::FontOpticalSizing) a.optical = from.optical;
        else a.settings = std::move(from.settings);
        st.font_axes.set(std::move(a));
        break;
    }
    case PropId::FontSynthesisWeight: case PropId::FontSynthesisStyle: case PropId::FontSynthesisSmallCaps: {
        const uint8_t bit = synthesis_bit(pid), from = inh_src.no_synthesis;
        st.no_synthesis = static_cast<uint8_t>((st.no_synthesis & ~bit) | (from & bit));
        break;
    }
    case PropId::WordBreak: inherit(&S::word_break); break;
    case PropId::OverflowWrap: inherit(&S::overflow_wrap); break;
    case PropId::VerticalAlign: reset(&S::vertical_align, &S::vertical_align_len); break;
    case PropId::TextTransform: inherit(&S::text_transform); break;
    case PropId::TextIndent: inherit(&S::text_indent); break;
    case PropId::TabSize: inherit(&S::tab_size, &S::tab_size_px); break;
    case PropId::CaptionSide: inherit(&S::caption_below); break;
    case PropId::TextDecoration:
        reset(&S::underline, &S::line_through, &S::overline, &S::decoration_style, &S::decoration_color_set, &S::decoration_color, &S::decoration_thickness);
        break;
    case PropId::TextDecorationLine: reset(&S::underline, &S::line_through, &S::overline); break;
    case PropId::TextDecorationStyle: reset(&S::decoration_style); break;
    case PropId::TextDecorationSkipInk: inherit(&S::skip_ink); break;
    case PropId::TextDecorationColor: reset(&S::decoration_color_set, &S::decoration_color); break;
    case PropId::TextDecorationThickness: reset(&S::decoration_thickness); break;
    case PropId::TextUnderlineOffset: inherit(&S::underline_offset); break;
    case PropId::TextBoxEdge: inherit(&S::text_box_edge); break;
    case PropId::TextBoxTrim: reset(&S::text_box_trim); break;
    case PropId::TextBox:
        inherit(&S::text_box_edge);
        reset(&S::text_box_trim);
        break;
    case PropId::WhiteSpace:
    case PropId::TextWrap: inherit(&S::white_space, &S::text_balance); break;
    case PropId::TextWrapStyle: inherit(&S::text_balance); break;
    case PropId::FlexDirection: reset(&S::flex_dir); break;
    case PropId::FlexWrap: reset(&S::flex_wrap); break;
    case PropId::FlexFlow: reset(&S::flex_dir, &S::flex_wrap); break;
    case PropId::JustifyContent: reset(&S::justify_content); align_word(kJustifyContentWord); break;
    case PropId::AlignContent: reset(&S::align_content); align_word(kAlignContentWord); break;
    case PropId::PlaceContent: reset(&S::justify_content, &S::align_content); align_word(kAlignContentWord | kJustifyContentWord); break;
    case PropId::AlignItems: reset(&S::align_items); align_word(kAlignItemsWord); break;
    case PropId::JustifyItems: reset(&S::justify_items); align_word(kJustifyItemsWord); break;
    case PropId::PlaceItems: reset(&S::align_items, &S::justify_items); align_word(kAlignItemsWord | kJustifyItemsWord); break;
    case PropId::AlignSelf: reset(&S::align_self); align_word(kAlignSelfWord); break;
    case PropId::JustifySelf: reset(&S::justify_self); align_word(kJustifySelfWord); break;
    case PropId::PlaceSelf: reset(&S::align_self, &S::justify_self); align_word(kAlignSelfWord | kJustifySelfWord); break;
    case PropId::Order: reset(&S::order); break;
    case PropId::Flex: reset(&S::flex_grow, &S::flex_shrink, &S::flex_basis); break;
    case PropId::FlexGrow: reset(&S::flex_grow); break;
    case PropId::FlexShrink: reset(&S::flex_shrink); break;
    case PropId::FlexBasis: reset(&S::flex_basis); break;
    case PropId::Gap: reset(&S::row_gap, &S::col_gap, &S::row_gap_explicit, &S::col_gap_explicit); break;
    case PropId::RowGap: reset(&S::row_gap, &S::row_gap_explicit); break;
    case PropId::ColumnGap: reset(&S::col_gap, &S::col_gap_explicit); break;
    case PropId::ColumnCount: reset(&S::column_count); break;
    case PropId::ColumnWidth: reset(&S::column_width); break;
    case PropId::Columns: reset(&S::column_count, &S::column_width); break;
    case PropId::ColumnRule:
        reset(&S::column_rule_width, &S::column_rule_style, &S::column_rule_color, &S::column_rule_color_set);
        break;
    case PropId::ColumnRuleWidth: reset(&S::column_rule_width); break;
    case PropId::ColumnRuleStyle: reset(&S::column_rule_style); break;
    case PropId::ColumnRuleColor: reset(&S::column_rule_color, &S::column_rule_color_set); break;
    case PropId::ColumnSpan: reset(&S::column_span_all); break;
    case PropId::BreakInside: reset(&S::break_inside_avoid); break;
    case PropId::ScrollbarWidth: reset(&S::scrollbar_width); break;
    case PropId::ScrollbarColor: inherit(&S::scrollbar_colors); break;
    case PropId::ScrollbarGutter: reset(&S::scrollbar_gutter); break;
    case PropId::Resize: reset(&S::resize); break;
    case PropId::FieldSizing: reset(&S::field_by_content); break;
    case PropId::EmptyCells: inherit(&S::hide_empty_cells); break;
    case PropId::ScrollBehavior: {
        ScrollStyle s = st.scroll ? *st.scroll : ScrollStyle{};
        s.smooth = reset_src.scroll && reset_src.scroll->smooth;
        st.scroll = std::make_shared<const ScrollStyle>(std::move(s));
        break;
    }
    case PropId::ScrollTimeline: case PropId::ScrollTimelineName: case PropId::ScrollTimelineAxis: case PropId::TimelineScope:
    case PropId::ViewTimeline: case PropId::ViewTimelineName: case PropId::ViewTimelineAxis: case PropId::ViewTimelineInset: {
        ScrollStyle s = st.scroll ? *st.scroll : ScrollStyle{};
        copy_named_timelines(s.timelines, reset_src.scroll ? reset_src.scroll->timelines : NamedTimelines{}, pid);
        st.scroll = std::make_shared<const ScrollStyle>(std::move(s));
        break;
    }
    case PropId::ScrollSnapType: case PropId::ScrollSnapAlign: case PropId::ScrollSnapStop:
    case PropId::OverscrollBehavior: case PropId::OverscrollBehaviorX: case PropId::OverscrollBehaviorY: {
        ScrollStyle s = st.scroll ? *st.scroll : ScrollStyle{};
        const ScrollStyle from = reset_src.scroll ? *reset_src.scroll : ScrollStyle{};
        if (pid == PropId::ScrollSnapType) s.snap_x = from.snap_x, s.snap_y = from.snap_y, s.snap_always = from.snap_always;
        else if (pid == PropId::ScrollSnapAlign) s.snap_block = from.snap_block, s.snap_inline = from.snap_inline;
        else if (pid == PropId::ScrollSnapStop) s.snap_stop = from.snap_stop;
        if (pid == PropId::OverscrollBehavior || pid == PropId::OverscrollBehaviorX) s.over_x = from.over_x;
        if (pid == PropId::OverscrollBehavior || pid == PropId::OverscrollBehaviorY) s.over_y = from.over_y;
        st.scroll = std::make_shared<const ScrollStyle>(std::move(s));
        break;
    }
    case PropId::ScrollPadding: case PropId::ScrollPaddingTop: case PropId::ScrollPaddingRight: case PropId::ScrollPaddingBottom:
    case PropId::ScrollPaddingLeft: case PropId::ScrollPaddingBlock: case PropId::ScrollPaddingInline:
    case PropId::ScrollMargin: case PropId::ScrollMarginTop: case PropId::ScrollMarginRight: case PropId::ScrollMarginBottom:
    case PropId::ScrollMarginLeft: case PropId::ScrollMarginBlock: case PropId::ScrollMarginInline: {
        const ScrollStyle from = reset_src.scroll ? *reset_src.scroll : ScrollStyle{};
        set_scroll_edges(st, pid, pid >= PropId::ScrollMargin ? from.margin : from.padding);
        break;
    }
    case PropId::GridTemplateColumns:
        reset_part(&S::grid, &GridStyle::cols, &GridStyle::col_lines, &GridStyle::cols_repeat, &GridStyle::subgrid_cols);
        break;
    case PropId::GridTemplateRows:
        reset_part(&S::grid, &GridStyle::rows, &GridStyle::row_lines, &GridStyle::rows_repeat, &GridStyle::subgrid_rows);
        break;
    case PropId::GridTemplateAreas: reset_part(&S::grid, &GridStyle::areas); break;
    case PropId::GridAutoFlow: reset_part(&S::grid, &GridStyle::auto_flow_col, &GridStyle::auto_flow_dense); break;
    case PropId::GridAutoRows: reset_part(&S::grid, &GridStyle::auto_rows); break;
    case PropId::Grid:
        reset_part(&S::grid, &GridStyle::auto_flow_col, &GridStyle::auto_flow_dense, &GridStyle::auto_cols, &GridStyle::auto_rows);
        [[fallthrough]];
    case PropId::GridTemplate:
        for (PropId part : {PropId::GridTemplateRows, PropId::GridTemplateColumns, PropId::GridTemplateAreas})
            apply_css_wide_keyword(st, parent, part, kw);
        break;
    case PropId::GridAutoColumns: reset_part(&S::grid, &GridStyle::auto_cols); break;
    case PropId::GridColumn: reset_part(&S::grid, &GridStyle::col_start, &GridStyle::col_end); break;
    case PropId::GridColumnStart: reset_part(&S::grid, &GridStyle::col_start); break;
    case PropId::GridColumnEnd: reset_part(&S::grid, &GridStyle::col_end); break;
    case PropId::GridRow: reset_part(&S::grid, &GridStyle::row_start, &GridStyle::row_end); break;
    case PropId::GridRowStart: reset_part(&S::grid, &GridStyle::row_start); break;
    case PropId::GridRowEnd: reset_part(&S::grid, &GridStyle::row_end); break;
    case PropId::GridArea:
        reset_part(&S::grid, &GridStyle::area_name, &GridStyle::row_start, &GridStyle::row_end, &GridStyle::col_start, &GridStyle::col_end);
        break;
    default: break;
    }
}

// Sets one property to its `unset` value: inherited properties take the parent's value, others the initial one.
void unset_property(ComputedStyle& st, const ComputedStyle* parent, PropId pid) {
    apply_css_wide_keyword(st, parent, pid, CssWideKw::Unset);
}

// What lengths and colours in a value refer to
bool parse_fill_position(const std::vector<std::string_view>& toks, const ValueContext& cx, Length& x, Length& y, int axis = 0);
bool parse_css_angle(std::string_view s, float& radians) {
    float deg = 0.0f;
    if (!parse_degrees(s, deg)) return false;
    radians = deg * 0.017453292519943295f;
    return true;
}

// A length that needs no box, in px
bool plain_length(std::string_view s, const ValueContext& cx, Length& out) {
    Length l;
    if (!parse_length(s, l, cx.font, cx.root_font, cx.vw, cx.vh) || l.is_auto() || l.is_intrinsic() || l.unit == Length::Unit::Percent ||
        l.calc_pct != 0.0f) return false;
    out = Length::px(l.resolve(0.0f, cx.font, cx.root_font, cx.vw, cx.vh));
    return std::isfinite(out.value);
}

TransformOp rotation_about(float x, float y, float z, float angle) {
    TransformOp op;
    const bool flat = x == 0.0f && y == 0.0f;
    op.kind = flat ? TransformOp::Kind::Rotate : TransformOp::Kind::Rotate3d;
    if (flat) {
        op.v[0] = z > 0.0f ? angle : z < 0.0f ? -angle : 0.0f;
        op.v[1] = z;
        op.v[2] = angle;
        op.form = z > 0.0f ? TransformOp::Form::Plain : TransformOp::Form::Solid;
        return op;
    }
    const float v[4] = {x, y, z, angle};
    std::copy(v, v + 4, op.v);
    return op;
}

// One to three lengths; z takes no percentage
bool parse_translation(const std::vector<std::string_view>& args, const ValueContext& cx, TransformOp& op) {
    op.kind = TransformOp::Kind::Translate;
    Length* to[2] = {&op.tx, &op.ty};
    for (size_t i = 0; i < args.size() && i < 2; ++i) {
        Length l;
        if (!parse_length(args[i], l, cx.font, cx.root_font, cx.vw, cx.vh) || l.is_auto() || l.is_intrinsic()) return false;
        // em, vw etc. are known here, a percentage is not
        *to[i] = l.unit == Length::Unit::Percent || l.unit == Length::Unit::Calc || l.calc_pct != 0.0f || l.math
                     ? l : Length::px(l.resolve(0.0f, cx.font, cx.root_font, cx.vw, cx.vh));
    }
    Length z;
    if (args.size() == 3 && !plain_length(args[2], cx, z)) return false;
    op.v[2] = args.size() == 3 ? z.value : 0.0f;
    return !args.empty() && args.size() <= 3;
}

bool parse_scale(const std::vector<std::string_view>& args, TransformOp& op) {
    op.kind = TransformOp::Kind::Scale;
    if (args.empty() || args.size() > 3) return false;
    for (size_t i = 0; i < args.size(); ++i) if (!parse_number_or_percent(args[i], op.v[i])) return false;
    if (args.size() < 2) op.v[1] = op.v[0];
    if (args.size() < 3) op.v[2] = 1.0f;
    return true;
}

// False, if any of the functions is not valid
bool parse_transform_list(std::string_view val, const ValueContext& cx, std::vector<TransformOp>& out) {
    using K = TransformOp::Kind;
    size_t pos = 0;
    while (true) {
        while (pos < val.size() && is_ascii_space(val[pos])) ++pos;
        if (pos >= val.size()) return !out.empty();
        const size_t open = val.find('(', pos);
        if (open == std::string_view::npos) return false;
        const std::string fn = ascii_lower(val.substr(pos, open - pos));
        size_t end = open + 1;
        for (int depth = 1; end < val.size(); ++end) {
            if (val[end] == '(') ++depth;
            else if (val[end] == ')' && --depth == 0) break;
        }
        if (end >= val.size()) return false;
        std::vector<std::string_view> args = split_top_level(val.substr(open + 1, end - open - 1), ',');
        for (std::string_view& a : args) a = trim_view(a);
        pos = end + 1;
        const size_t n = args.size();
        const char last = fn.back();
        TransformOp op;
        float angle = 0.0f;
        if (fn == "translate" || fn == "translate3d") {
            if (n != (last == 'd' ? 3u : std::clamp<size_t>(n, 1, 2)) || !parse_translation(args, cx, op)) return false;
        } else if (fn == "translatex" || fn == "translatey" || fn == "translatez") {
            std::vector<std::string_view> three = {"0px", "0px", "0px"};
            three[static_cast<size_t>(last - 'x')] = args[0];
            if (n != 1 || !parse_translation(three, cx, op)) return false;
        } else if (fn == "scale" || fn == "scale3d") {
            if (n != (last == 'd' ? 3u : std::clamp<size_t>(n, 1, 2)) || !parse_scale(args, op)) return false;
        } else if (fn == "scalex" || fn == "scaley" || fn == "scalez") {
            std::vector<std::string_view> three = {"1", "1", "1"};
            three[static_cast<size_t>(last - 'x')] = args[0];
            if (n != 1 || !parse_scale(three, op)) return false;
        } else if (fn == "rotate" || fn == "rotatex" || fn == "rotatey" || fn == "rotatez") {
            if (n != 1 || !parse_css_angle(args[0], angle)) return false;
            op = rotation_about(last == 'x', last == 'y', last != 'x' && last != 'y', angle);
        } else if (fn == "rotate3d") {
            float v[3];
            if (n != 4 || !parse_number(args[0], v[0]) || !parse_number(args[1], v[1]) || !parse_number(args[2], v[2]) || !parse_css_angle(args[3], angle)) return false;
            op = rotation_about(v[0], v[1], v[2], angle);
        } else if (fn == "skew" || fn == "skewx" || fn == "skewy") {
            op.kind = K::Skew;
            if (n != (last == 'w' ? std::clamp<size_t>(n, 1, 2) : 1u)) return false;
            for (size_t i = 0; i < n; ++i) if (!parse_css_angle(args[i], op.v[i])) return false;
            if (last == 'y') std::swap(op.v[0], op.v[1]);
        } else if (fn == "matrix") {
            op.kind = K::Matrix;
            if (n != 6) return false;
            for (size_t i = 0; i < 6; ++i) if (!parse_number(args[i], op.v[i])) return false;
        } else if (fn == "matrix3d") {
            if (n != 16) return false;
            Mat4 m;
            for (size_t i = 0; i < 16; ++i) {
                float f = 0.0f;
                if (!parse_number(args[i], f)) return false;
                m.m[i % 4][i / 4] = f;
            }
            if (m.is_2d()) {
                const Planar flat(m);
                op.kind = K::Matrix;
                std::copy(flat.v, flat.v + 6, op.v);
            } else {
                op.kind = K::Matrix3d;
                op.m4 = std::make_shared<const Mat4>(m);
            }
        } else if (fn == "perspective") {
            op.kind = K::Perspective;
            Length d;
            if (n != 1) return false;
            if (ascii_ieq(args[0], "none")) op.v[0] = std::numeric_limits<float>::infinity();
            else if (plain_length(args[0], cx, d) && d.value >= 0.0f) op.v[0] = d.value;
            else return false;
        } else {
            return false;
        }
        using F = TransformOp::Form;
        op.form = last == 'x' && op.kind != K::Matrix ? F::X : last == 'y' ? F::Y : last == 'z' ? F::Z : last == 'd' ? F::Solid : F::Plain;
        out.push_back(std::move(op));
    }
}

// An argument before the first color of a gradient, with the number of those before. False if it is invalid;
// `any` tells whether it is one, `in_space` whether it names a color space.
bool parse_gradient_line(std::string_view arg, bool prefixed, size_t before, const ValueContext& cx, CssGradient& g, bool& any, bool& in_space) {
    using Type = CssGradient::Type;
    const SmallTokens<8> toks = split_css_tokens(arg);
    auto absolute = [&](Length& l) {
        if (l.unit != Length::Unit::Percent && l.unit != Length::Unit::Calc) l = Length::px(l.resolve(0.0f, cx.font, cx.root_font, cx.vw, cx.vh));
    };
    auto position = [&](const std::vector<std::string_view>& where) {
        if (!parse_fill_position(where, cx, g.center_x, g.center_y)) return false;
        absolute(g.center_x);
        absolute(g.center_y);
        return true;
    };
    if (prefixed && before == 0 && g.type == Type::Radial && position({toks.begin(), toks.end()})) return any = true;
    auto side = [&](std::string_view t) {
        if (ascii_ieq(t, "left") && !g.corner_x) g.corner_x = -1;
        else if (ascii_ieq(t, "right") && !g.corner_x) g.corner_x = 1;
        else if (ascii_ieq(t, "top") && !g.corner_y) g.corner_y = -1;
        else if (ascii_ieq(t, "bottom") && !g.corner_y) g.corner_y = 1;
        else return false;
        return true;
    };
    auto length = [&](std::string_view t, Length& l) {
        if (!parse_length(t, l, cx.font, cx.root_font, cx.vw, cx.vh) || l.is_auto() || l.is_intrinsic()) return false;
        absolute(l);
        return true;
    };
    std::vector<Length> radii;
    size_t i = 0;
    for (; i < toks.size(); ++i) {
        const std::string_view t = toks[i];
        float rad = 0.0f;
        Length l;
        if (ascii_ieq(t, "in") && i + 1 < toks.size() && color_detail::parse_space(toks[i + 1], g.space)) {
            ++i;
            in_space = true;
            if (i + 2 < toks.size() && ascii_ieq(toks[i + 2], "hue")) {
                if (!color_detail::parse_hue_method(toks[i + 1], g.hue)) return false;
                i += 2;
            }
        } else if (g.type == Type::Linear && ascii_ieq(t, "to") && !prefixed) {
            if (i + 1 >= toks.size() || !side(toks[++i])) return false;
            if (i + 1 < toks.size() && side(toks[i + 1])) ++i;
        } else if (g.type == Type::Linear && prefixed && side(t)) {
        } else if (g.type == Type::Linear && parse_css_angle(t, rad)) {
            g.angle_deg = rad * (180.0f / 3.14159265358979323846f);
            if (prefixed) g.angle_deg = 90.0f - g.angle_deg;
        } else if (g.type == Type::Conic && ascii_ieq(t, "from") && i + 1 < toks.size() && parse_css_angle(toks[i + 1], rad)) {
            g.angle_deg = rad * (180.0f / 3.14159265358979323846f);
            ++i;
        } else if (g.type != Type::Linear && ascii_ieq(t, "at")) {
            std::vector<std::string_view> where;
            for (++i; i < toks.size() && !ascii_ieq(toks[i], "in"); ++i) where.push_back(toks[i]);
            if (!position(where)) return false;
            --i;
        } else if (g.type == Type::Radial && ascii_ieq(t, "circle")) g.circle = true;
        else if (g.type == Type::Radial && ascii_ieq(t, "ellipse")) g.circle = false;
        else if (g.type == Type::Radial && (ascii_ieq(t, "closest-side") || (prefixed && ascii_ieq(t, "contain")))) g.extent = CssGradient::Extent::ClosestSide;
        else if (g.type == Type::Radial && ascii_ieq(t, "farthest-side")) g.extent = CssGradient::Extent::FarthestSide;
        else if (g.type == Type::Radial && ascii_ieq(t, "closest-corner")) g.extent = CssGradient::Extent::ClosestCorner;
        else if (g.type == Type::Radial && (ascii_ieq(t, "farthest-corner") || (prefixed && ascii_ieq(t, "cover")))) g.extent = CssGradient::Extent::FarthestCorner;
        else if (g.type == Type::Radial && radii.size() < 2 && length(t, l)) radii.push_back(l);
        else break;
    }
    any = i > 0;
    if (i == 0) return true;
    if (radii.size() == 1) g.circle = true;
    if (!radii.empty()) { g.rx = radii.front(); g.ry = radii.back(); }
    if (prefixed) { g.corner_x = static_cast<int8_t>(-g.corner_x); g.corner_y = static_cast<int8_t>(-g.corner_y); } // named by its start
    if (!g.corner_y && g.corner_x) g.angle_deg = g.corner_x > 0 ? 90.0f : 270.0f;
    if (!g.corner_x && g.corner_y) g.angle_deg = g.corner_y > 0 ? 180.0f : 0.0f;
    if (!g.corner_x || !g.corner_y) g.corner_x = g.corner_y = 0;
    return i == toks.size() && !(radii.size() == 2 && g.circle);
}

bool parse_gradient(std::string_view s, const ValueContext& cx, CssGradient& out) {
    using Type = CssGradient::Type;
    s = trim_view(s);
    const size_t open = s.find('(');
    if (open == std::string_view::npos || s.back() != ')') return false;
    const std::string low = ascii_lower(s.substr(0, open));
    std::string_view name = low;
    bool prefixed = false;
    for (std::string_view pre : {"-webkit-", "-moz-", "-o-"}) if (name.substr(0, pre.size()) == pre) { name.remove_prefix(pre.size()); prefixed = true; }
    CssGradient g;
    g.repeating = name.substr(0, 10) == "repeating-";
    if (g.repeating) name.remove_prefix(10);
    g.type = name == "linear-gradient" ? Type::Linear : name == "radial-gradient" ? Type::Radial : name == "conic-gradient" ? Type::Conic : Type::None;
    if (g.type == Type::None) return false;
    if (g.type == Type::Conic) g.angle_deg = 0.0f;

    const std::vector<std::string_view> args = split_top_level(s.substr(open + 1, s.size() - open - 2), ',');
    size_t first = 0;
    bool in_space = false;
    CssColor c;
    // Old gradients have the position and the size of a circle in two arguments
    while (first < args.size() && first < (prefixed && g.type == Type::Radial ? 2u : 1u)) {
        const SmallTokens<8> toks = split_css_tokens(args[first]);
        bool any = false;
        if (toks.empty()) return false;
        if (parse_color_or_current(toks[0], cx.color, c)) break;
        if (!parse_gradient_line(args[first], prefixed, first, cx, g, any, in_space)) return false;
        if (!any) break;
        ++first;
    }
    bool modern = false; // a color of the newer kinds changes the default space
    for (size_t i = first; i < args.size(); ++i) {
        std::vector<Length> at;
        bool has_color = false;
        for (std::string_view t : split_css_tokens(args[i])) {
            Length l;
            float rad = 0.0f;
            if (!has_color && parse_color_or_current(t, cx.color, c)) {
                has_color = true;
                modern |= c.exact() != nullptr;
            } else if (g.type == Type::Conic && parse_css_angle(t, rad)) {
                at.push_back(Length::pct(rad * (50.0f / 3.14159265358979323846f)));
            } else if (parse_length(t, l, cx.font, cx.root_font, cx.vw, cx.vh) && !l.is_auto() && !l.is_intrinsic()) {
                const bool relative = l.unit == Length::Unit::Percent || l.unit == Length::Unit::Calc;
                at.push_back(relative ? l : Length::px(l.resolve(0.0f, cx.font, cx.root_font, cx.vw, cx.vh)));
            } else {
                return false;
            }
        }
        if (at.size() > 2 || (!has_color && (at.size() != 1 || g.stops.empty() || g.stops.back().hint || i + 1 == args.size()))) return false;
        if (at.empty()) at.push_back(Length::auto_len());
        for (Length& l : at) g.stops.push_back({c, std::move(l), !has_color});
    }
    if (g.stops.empty()) return false;
    if (modern && !in_space) g.space = color_detail::Space::Oklab;
    out = std::move(g);
    return true;
}

// Splits at a separator that is not inside of brackets or quotes.
std::vector<std::string_view> split_top_level(std::string_view s, char sep) {
    std::vector<std::string_view> out;
    size_t start = 0;
    int depth = 0;
    char quote = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '\\') ++i;
        else if (quote) { if (c == quote) quote = 0; }
        else if (c == '"' || c == '\'') quote = c;
        else if (c == '(') ++depth;
        else if (c == ')') depth -= depth > 0;
        else if (c == sep && depth == 0) { out.push_back(trim_view(s.substr(start, i - start))); start = i + 1; }
    }
    out.push_back(trim_view(s.substr(start)));
    return out;
}

template <typename T, size_t N>
bool parse_keyword(std::string_view tok, const std::pair<std::string_view, T> (&names)[N], T& out) {
    for (const auto& n : names) if (ascii_ieq(tok, n.first)) { out = n.second; return true; }
    return false;
}

bool parse_fill_image(std::string_view v, const ValueContext& cx, FillImage& out) {
    out = {};
    if (ascii_ieq(v, "none")) return true;
    const size_t paren = v.find('(');
    if (paren == std::string_view::npos) return false;
    if (ascii_icontains(v.substr(0, paren), "gradient")) return parse_gradient(v, cx, out.gradient);
    out.url = extract_css_url(v); // also the first one of an image-set()
    if (out.url.empty()) return ascii_ieq(v.substr(0, paren), "url");
    if (out.url[0] == '#') { // an element of the page; only masks have one
        out.element = out.url.substr(1);
        out.url.clear();
    }
    return true;
}

bool parse_fill_size(const std::vector<std::string_view>& toks, const ValueContext& cx, FillSize& out) {
    out = {};
    if (toks.empty() || toks.size() > 2) return false;
    if (toks.size() == 1 && ascii_ieq(toks[0], "cover")) { out.kind = BgSize::Cover; return true; }
    if (toks.size() == 1 && ascii_ieq(toks[0], "contain")) { out.kind = BgSize::Contain; return true; }
    Length* side[] = {&out.w, &out.h};
    for (size_t i = 0; i < toks.size(); ++i)
        if (!parse_length(toks[i], *side[i], cx.font, cx.root_font, cx.vw, cx.vh) || side[i]->is_intrinsic()) return false;
    if (!out.w.is_auto() || !out.h.is_auto()) out.kind = BgSize::Explicit;
    return true;
}

bool parse_fill_repeat(const std::vector<std::string_view>& toks, std::pair<FillRepeat, FillRepeat>& out) {
    static constexpr std::pair<std::string_view, FillRepeat> kNames[] = {
        {"repeat", FillRepeat::Repeat}, {"no-repeat", FillRepeat::NoRepeat}, {"space", FillRepeat::Space}, {"round", FillRepeat::Round}};
    if (toks.empty() || toks.size() > 2) return false;
    if (toks.size() == 1 && ascii_ieq(toks[0], "repeat-x")) { out = {FillRepeat::Repeat, FillRepeat::NoRepeat}; return true; }
    if (toks.size() == 1 && ascii_ieq(toks[0], "repeat-y")) { out = {FillRepeat::NoRepeat, FillRepeat::Repeat}; return true; }
    if (!parse_keyword(toks[0], kNames, out.first)) return false;
    out.second = out.first;
    return toks.size() == 1 || parse_keyword(toks[1], kNames, out.second);
}

// <position> with one to four parts; `axis` 1 or 2 is for the properties of one axis.
bool parse_fill_position(const std::vector<std::string_view>& toks, const ValueContext& cx, Length& x, Length& y, int axis) {
    struct Part { int axis = 0; bool edge = false; Length at; };
    std::vector<Part> parts;
    for (size_t i = 0; i < toks.size(); ++i) {
        const std::string_view t = toks[i];
        Part p;
        float pct = 0.0f;
        if (ascii_ieq(t, "center")) pct = 50.0f;
        else if (ascii_ieq(t, "left")) p.axis = 1;
        else if (ascii_ieq(t, "right")) { p.axis = 1; pct = 100.0f; }
        else if (ascii_ieq(t, "top")) p.axis = 2;
        else if (ascii_ieq(t, "bottom")) { p.axis = 2; pct = 100.0f; }
        else {
            if (!parse_length(t, p.at, cx.font, cx.root_font, cx.vw, cx.vh) || p.at.is_auto() || p.at.is_intrinsic()) return false;
            // An offset belongs to the edge before it, when there are more parts than axes
            if (!parts.empty() && parts.back().edge && (toks.size() > 2 || axis)) {
                parts.back().edge = false;
                if (p.at.unit == Length::Unit::Px && p.at.value == 0.0f) continue;
                const std::string from_edge = (parts.back().at.value > 0.0f ? "calc(100% - (" : "calc(0% + (") + std::string(t) + "))";
                if (!parse_length(from_edge, parts.back().at, cx.font, cx.root_font, cx.vw, cx.vh)) return false;
                continue;
            }
            parts.push_back(std::move(p));
            continue;
        }
        p.edge = p.axis != 0;
        p.at = Length::pct(pct);
        parts.push_back(std::move(p));
    }
    if (axis) {
        if (parts.size() != 1 || (parts[0].axis && parts[0].axis != axis)) return false;
        (axis == 1 ? x : y) = parts[0].at;
        return true;
    }
    if (parts.empty() || parts.size() > 2) return false;
    if (parts.size() == 1) parts.push_back({0, false, Length::pct(50.0f)});
    if (parts[0].axis == 2 || parts[1].axis == 1) std::swap(parts[0], parts[1]);
    if (parts[0].axis == 2 || parts[1].axis == 1) return false;
    x = parts[0].at;
    y = parts[1].at;
    return true;
}

constexpr std::pair<std::string_view, FillBox> kFillBoxes[] = {
    {"border-box", FillBox::Border}, {"padding-box", FillBox::Padding}, {"content-box", FillBox::Content},
    {"fill-box", FillBox::Fill}, {"stroke-box", FillBox::Stroke}, {"view-box", FillBox::View}};
// With the names of -webkit-mask-composite
constexpr std::pair<std::string_view, MaskComposite> kMaskComposites[] = {
    {"add", MaskComposite::Add}, {"subtract", MaskComposite::Subtract}, {"intersect", MaskComposite::Intersect},
    {"exclude", MaskComposite::Exclude}, {"source-over", MaskComposite::Add}, {"source-out", MaskComposite::Subtract},
    {"source-in", MaskComposite::Intersect}, {"xor", MaskComposite::Exclude}};
constexpr std::pair<std::string_view, FillAttachment> kFillAttachments[] = {{"scroll", FillAttachment::Scroll}, {"fixed", FillAttachment::Fixed}, {"local", FillAttachment::Local}};
constexpr std::pair<std::string_view, MaskMode> kMaskModes[] = {{"alpha", MaskMode::Alpha}, {"luminance", MaskMode::Luminance}, {"match-source", MaskMode::MatchSource}};

struct LayerColor {
    CssColor value = Color::clear();
    bool set = false;
};

// One layer of the `mask` or, with `color`, of the `background` shorthand; appends to every list.
bool parse_fill_layer(std::string_view layer, const ValueContext& cx, FillStyle& out, LayerColor* color = nullptr) {
    const std::vector<std::string_view> halves = split_top_level(layer, '/');
    if (halves.size() > 2) return false;
    FillImage image;
    FillSize size;
    std::pair<FillRepeat, FillRepeat> repeat{FillRepeat::Repeat, FillRepeat::Repeat};
    Length x = Length::pct(0.0f), y = Length::pct(0.0f);
    std::vector<FillBox> boxes;
    MaskComposite composite = MaskComposite::Add;
    MaskMode mode = MaskMode::MatchSource;
    FillAttachment attachment = FillAttachment::Scroll;
    std::vector<std::string_view> repeats, position, sizes;
    for (size_t h = 0; h < halves.size(); ++h) {
        bool in_size = h == 1; // the size comes first behind the slash
        for (std::string_view t : split_css_tokens(halves[h])) {
            FillBox fb;
            std::pair<FillRepeat, FillRepeat> r;
            Length l;
            if (in_size && sizes.size() < 2 && (ascii_ieq(t, "cover") || ascii_ieq(t, "contain") ||
                                                parse_length(t, l, cx.font, cx.root_font, cx.vw, cx.vh))) {
                sizes.push_back(t);
                continue;
            }
            in_size = false;
            CssColor c;
            if (parse_keyword(t, kFillBoxes, fb) && (!color || fb < FillBox::Fill)) boxes.push_back(fb); // those of SVG are for masks
            else if (color && ascii_ieq(t, "text")) boxes.push_back(FillBox::Text);
            else if (color && parse_keyword(t, kFillAttachments, attachment)) continue;
            else if (color && !color->set && parse_color_or_current(t, cx.color, c)) *color = {c, true};
            else if (!color && ascii_ieq(t, "no-clip")) boxes.push_back(FillBox::None);
            else if (!color && (parse_keyword(t, kMaskComposites, composite) || parse_keyword(t, kMaskModes, mode))) continue;
            else if (parse_fill_repeat({t}, r)) repeats.push_back(t);
            else if (ascii_ieq(t, "none") || (t.find('(') != std::string_view::npos && !parse_length(t, l, cx.font, cx.root_font, cx.vw, cx.vh))) { // not calc()
                if (!parse_fill_image(t, cx, image)) return false;
            } else position.push_back(t);
        }
    }
    if (halves.size() == 2 && !parse_fill_size(sizes, cx, size)) return false;
    if (!repeats.empty() && !parse_fill_repeat(repeats, repeat)) return false;
    if (!position.empty() && !parse_fill_position(position, cx, x, y)) return false;
    if (boxes.size() > 2) return false;
    out.images.push_back(std::move(image));
    out.sizes.push_back(size);
    out.repeats.push_back(repeat);
    out.pos_x.push_back(x);
    out.pos_y.push_back(y);
    const bool no_origin = boxes.empty() || boxes[0] == FillBox::None || boxes[0] == FillBox::Text;
    out.attachments.push_back(attachment);
    out.origins.push_back(!no_origin ? boxes[0] : color ? FillBox::Padding : FillBox::Border);
    out.clips.push_back(boxes.empty() ? FillBox::Border : boxes.back());
    out.composites.push_back(composite);
    out.modes.push_back(mode);
    return true;
}

// Sets one mask longhand (`name` without the prefix) or all of them for "mask". False if the value is invalid.
bool parse_mask_property(FillStyle& m, std::string_view name, std::string_view val, const ValueContext& cx) {
    FillStyle n;
    const bool all = name == "mask";
    for (std::string_view layer : split_top_level(val, ',')) {
        if (all) {
            if (!parse_fill_layer(layer, cx, n)) return false;
            continue;
        }
        const SmallTokens<8> st = split_css_tokens(layer);
        const std::vector<std::string_view> toks(st.begin(), st.end());
        if (toks.empty()) return false;
        const bool one = toks.size() == 1;
        bool ok = false;
        if (name == "mask-image") ok = parse_fill_image(layer, cx, n.images.emplace_back());
        else if (name == "mask-size") ok = parse_fill_size(toks, cx, n.sizes.emplace_back());
        else if (name == "mask-repeat") ok = parse_fill_repeat(toks, n.repeats.emplace_back());
        else if (name.starts_with("mask-position"))
            ok = parse_fill_position(toks, cx, n.pos_x.emplace_back(), n.pos_y.emplace_back(), name.ends_with("-x") ? 1 : name.ends_with("-y") ? 2 : 0);
        else if (name == "mask-origin") ok = one && parse_keyword(toks[0], kFillBoxes, n.origins.emplace_back());
        else if (name == "mask-clip") {
            FillBox& c = n.clips.emplace_back(FillBox::None);
            ok = one && (ascii_ieq(toks[0], "no-clip") || parse_keyword(toks[0], kFillBoxes, c));
        } else if (name == "mask-composite") ok = one && parse_keyword(toks[0], kMaskComposites, n.composites.emplace_back());
        else if (name == "mask-mode") ok = one && parse_keyword(toks[0], kMaskModes, n.modes.emplace_back());
        if (!ok) return false;
    }
    if (all) m = std::move(n);
    else if (name == "mask-image") m.images = std::move(n.images);
    else if (name == "mask-size") m.sizes = std::move(n.sizes);
    else if (name == "mask-repeat") m.repeats = std::move(n.repeats);
    else if (name == "mask-position") { m.pos_x = std::move(n.pos_x); m.pos_y = std::move(n.pos_y); }
    else if (name == "mask-position-x") m.pos_x = std::move(n.pos_x);
    else if (name == "mask-position-y") m.pos_y = std::move(n.pos_y);
    else if (name == "mask-origin") m.origins = std::move(n.origins);
    else if (name == "mask-clip") m.clips = std::move(n.clips);
    else if (name == "mask-composite") m.composites = std::move(n.composites);
    else if (name == "mask-mode") m.modes = std::move(n.modes);
    return true;
}

// Sets one longhand of `background`, all lists of `name` are replaced. False if the value is invalid.
bool parse_background_property(FillStyle& b, std::string_view name, std::string_view val, const ValueContext& cx) {
    FillStyle n;
    for (std::string_view layer : split_top_level(val, ',')) {
        const SmallTokens<8> st = split_css_tokens(layer);
        const std::vector<std::string_view> toks(st.begin(), st.end());
        if (toks.empty()) return false;
        bool ok = false;
        if (name == "image") ok = parse_fill_image(trim_view(layer), cx, n.images.emplace_back());
        else if (name == "size") ok = parse_fill_size(toks, cx, n.sizes.emplace_back());
        else if (name == "repeat") ok = parse_fill_repeat(toks, n.repeats.emplace_back());
        else if (name.starts_with("position"))
            ok = parse_fill_position(toks, cx, n.pos_x.emplace_back(), n.pos_y.emplace_back(), name.ends_with("-x") ? 1 : name.ends_with("-y") ? 2 : 0);
        else if (name == "origin") ok = toks.size() == 1 && parse_keyword(toks[0], kFillBoxes, n.origins.emplace_back()) && n.origins.back() < FillBox::Fill;
        else if (name == "clip") {
            FillBox& c = n.clips.emplace_back(FillBox::Text);
            ok = toks.size() == 1 && (ascii_ieq(toks[0], "text") || (parse_keyword(toks[0], kFillBoxes, c) && c < FillBox::Fill));
        } else if (name == "attachment") ok = toks.size() == 1 && parse_keyword(toks[0], kFillAttachments, n.attachments.emplace_back());
        else if (name == "blend-mode") {
            const auto* mode = std::find_if(std::begin(kBlendModeNames), std::end(kBlendModeNames), [&](std::string_view m) { return ascii_ieq(m, toks[0]); });
            ok = toks.size() == 1 && mode < std::begin(kBlendModeNames) + static_cast<size_t>(BlendMode::PlusLighter);
            if (ok) n.blends.push_back(static_cast<BlendMode>(mode - std::begin(kBlendModeNames)));
        }
        if (!ok) return false;
    }
    if (name == "image") b.images = std::move(n.images);
    else if (name == "size") b.sizes = std::move(n.sizes);
    else if (name == "repeat") b.repeats = std::move(n.repeats);
    else if (name == "origin") b.origins = std::move(n.origins);
    else if (name == "clip") b.clips = std::move(n.clips);
    else if (name == "attachment") b.attachments = std::move(n.attachments);
    else if (name == "blend-mode") b.blends = std::move(n.blends);
    else {
        if (name != "position-y") b.pos_x = std::move(n.pos_x);
        if (name != "position-x") b.pos_y = std::move(n.pos_y);
    }
    return true;
}

// The longhand's name behind `background-`
std::string_view background_part(PropId pid) {
    switch (pid) {
    case PropId::BackgroundImage: return "image";
    case PropId::BackgroundSize: return "size";
    case PropId::BackgroundRepeat: return "repeat";
    case PropId::BackgroundOrigin: return "origin";
    case PropId::BackgroundClip: return "clip";
    case PropId::BackgroundAttachment: return "attachment";
    case PropId::BackgroundBlendMode: return "blend-mode";
    case PropId::BackgroundPositionX: return "position-x";
    case PropId::BackgroundPositionY: return "position-y";
    default: return "position";
    }
}

// Copies one mask property, or all of them for "mask".
void copy_mask_property(FillStyle& to, const FillStyle& from, std::string_view name) {
    const bool all = name == "mask";
    if (all || name == "mask-image") to.images = from.images;
    if (all || name == "mask-size") to.sizes = from.sizes;
    if (all || name == "mask-repeat") to.repeats = from.repeats;
    if (all || name == "mask-position" || name == "mask-position-x") to.pos_x = from.pos_x;
    if (all || name == "mask-position" || name == "mask-position-y") to.pos_y = from.pos_y;
    if (all || name == "mask-origin") to.origins = from.origins;
    if (all || name == "mask-clip") to.clips = from.clips;
    if (all || name == "mask-composite") to.composites = from.composites;
    if (all || name == "mask-mode") to.modes = from.modes;
    if (name == "mask-attachment") to.attachments = from.attachments;
    if (name == "mask-blend-mode") to.blends = from.blends;
}

// Applies the properties of CSS Masking 1 with their -webkit- names.
bool is_unitless(std::string_view v);

// `val` has no var() and is no keyword for all properties
bool parse_svg_property(std::string_view prop, std::string_view val, float font_px, float root_px, float vw, float vh, std::string& out) {
    const SvgLengthText length = [&](std::string_view v, std::string& text) {
        const UnitlessScope unitless(is_unitless(v));
        Length l;
        if (!parse_length(v, l, font_px, root_px, vw, vh) || l.is_auto() || l.is_intrinsic()) return false;
        const bool percent = l.unit == Length::Unit::Percent && !l.math;
        char buf[40];
        std::snprintf(buf, sizeof buf, "%.6g", static_cast<double>(percent ? l.value : l.resolve(0.0f, font_px, root_px, vw, vh)));
        text = std::string(buf) + (percent ? "%" : "px");
        return true;
    };
    return parse_svg_value(prop, val, length, out);
}

void apply_svg_decl(ComputedStyle& st, const ComputedStyle* parent, std::string_view prop, std::string_view val, float root_font, float vw, float vh) {
    const LengthScale unzoomed(1.0f); // the whole picture is scaled
    const NumberUnits units(st.font_size, root_font, vw, vh);
    if (prop == "marker") {
        for (const char* part : {"marker-start", "marker-mid", "marker-end"}) apply_svg_decl(st, parent, part, val, root_font, vw, vh);
        return;
    }
    const bool unset = ascii_ieq(val, "unset") || ascii_ieq(val, "revert") || ascii_ieq(val, "revert-layer");
    if (ascii_ieq(val, "inherit") || unset) {
        const std::string* from = !parent ? nullptr : unset ? parent->svg.inherited().find(prop) : parent->svg.find(prop);
        const std::string value = from ? *from : std::string();
        return st.svg.set(prop, from ? &value : nullptr);
    }
    std::string value;
    if (!ascii_ieq(val, "initial") && !parse_svg_property(prop, val, st.font_size, root_font, vw, vh, value)) return;
    st.svg.set(prop, value.empty() || value == svg_initial_value(prop) ? nullptr : &value);
}

// Masks, and the properties of SVG that have no id of their own
void apply_mask_decl(ComputedStyle& st, const ComputedStyle* parent, std::string_view prop,
                     std::string_view raw_val, float root_font, float vw, float vh, ExpansionBudget* budget) {
    if (ascii_istarts_with(prop, "-webkit-mask")) prop.remove_prefix(8);
    if (!prop.starts_with("mask") || prop == "mask-type") {
        std::string resolved;
        if (!contains_var(raw_val)) return apply_svg_decl(st, parent, prop, trim_view(raw_val), root_font, vw, vh);
        const bool valid = substitute_vars(raw_val, st.custom_props.get(), resolved) && (resolved.size() <= 4096 || !budget || budget->take(resolved.size()));
        return apply_svg_decl(st, parent, prop, valid && !trim_view(resolved).empty() ? trim_view(resolved) : "unset", root_font, vw, vh);
    }
    static const FillStyle initial;
    FillStyle m = st.mask.p ? *st.mask.p : initial;
    std::string resolved, tokens_buf;
    std::string_view val = trim_view(raw_val);
    if (contains_var(raw_val)) {
        val = {}; // invalid at computed-value time: unset
        if (substitute_vars(raw_val, st.custom_props.get(), resolved) &&
            (resolved.size() <= 4096 || !budget || budget->take(resolved.size())))
            val = separate_tokens(trim_view(resolved), tokens_buf);
        if (val.empty()) val = "unset";
    }
    if (val.empty()) return;
    if (ascii_ieq(val, "inherit")) {
        copy_mask_property(m, parent && parent->mask.p ? *parent->mask.p : initial, prop);
    } else if (ascii_ieq(val, "initial") || ascii_ieq(val, "unset") || ascii_ieq(val, "revert") || ascii_ieq(val, "revert-layer")) {
        copy_mask_property(m, initial, prop);
    } else if (!parse_mask_property(m, prop, val, {st.color, st.font_size, root_font, vw, vh})) {
        if (resolved.empty()) return;
        copy_mask_property(m, initial, prop);
    }
    st.mask.p = std::make_shared<const FillStyle>(std::move(m));
}

// Whether an inset() covers the whole box, whatever its size
void finalize_clip(ComputedStyle& s) {
    if (s.clip && s.clip_path->kind == ClipPath::Kind::None && (s.position == Position::Absolute || s.position == Position::Fixed)) s.clip_path = *s.clip;
    const auto covers = [](const Length& a, const Length& b) {
        const auto pct = [](const Length& l) { return l.unit == Length::Unit::Percent ? l.value : l.unit == Length::Unit::Px && l.value >= 0.0f ? 0.0f : -100.0f; };
        return pct(a) + pct(b) >= 100.0f;
    };
    const ClipPath& c = *s.clip_path;
    s.visually_hidden = c.kind == ClipPath::Kind::Inset && (covers(c.inset_t, c.inset_b) || covers(c.inset_l, c.inset_r));
}

// Whether no number in the value has a unit, also inside of calc()
bool is_unitless(std::string_view v) {
    for (size_t i = 0; i < v.size();) {
        float num = 0.0f;
        const size_t len = is_ascii_digit(v[i]) || v[i] == '.' ? scan_css_number(v.substr(i), num) : 0;
        i += std::max<size_t>(1, len);
        if (len > 0 && i < v.size() && (v[i] == '%' || is_ascii_alpha(v[i]))) return false;
    }
    return true;
}

// CSS Fonts 4 2.5; the keywords have own sizes for `monospace` alone
bool parse_font_size(ComputedStyle& st, std::string_view val, float parent_px, float root_px, float vw, float vh) {
    static constexpr std::pair<std::string_view, std::pair<float, float>> kKeywords[] = {
        {"xx-small", {9.0f, 9.0f}}, {"x-small", {10.0f, 10.0f}}, {"small", {13.0f, 12.0f}}, {"medium", {16.0f, 13.0f}},
        {"large", {18.0f, 16.0f}}, {"x-large", {24.0f, 20.0f}}, {"xx-large", {32.0f, 26.0f}}, {"xxx-large", {48.0f, 39.0f}}};
    for (const auto& [name, px] : kKeywords) {
        if (!ascii_ieq(val, name)) continue;
        st.font_size = (st.font_mono_only ? px.second : px.first) * g_length_scale;
        st.font_size_absolute = false;
        return true;
    }
    if (ascii_ieq(val, "smaller") || ascii_ieq(val, "larger")) {
        st.font_size = ascii_ieq(val, "larger") ? parent_px * 1.2f : parent_px / 1.2f;
        return true;
    }
    Length l;
    ContainerUnits above = g_container_units ? *g_container_units : ContainerUnits{}; // lh and ch are those of the parent here
    above.rules = nullptr;
    const ContainerUnitsScope use_above(g_container_units ? &above : nullptr);
    if (!parse_length(val, l, parent_px, root_px, vw, vh) || l.is_auto() || l.is_intrinsic()) return false;
    const float px = l.resolve(parent_px, parent_px, root_px, vw, vh);
    if (!(px >= 0.0f) || !std::isfinite(px)) return false;
    st.font_size = std::min(px, 10000.0f);
    std::string_view unit = val.substr(std::min(val.size(), val.find_first_not_of("+-.0123456789")));
    static constexpr std::string_view kRelative[] = {"%", "em", "rem", "ex", "ch", "lh", "rlh"};
    if (std::none_of(std::begin(kRelative), std::end(kRelative), [&](std::string_view u) { return ascii_ieq(unit, u); })) st.font_size_absolute = true;
    return true;
}

constexpr Color kFocusRing = Color::rgb(37, 99, 235);

// A number stays a multiple of each inheriting element's font size; a length or percentage is computed here once.
bool set_line_height(ComputedStyle& st, std::string_view val, float font_px, float root_px, float vw, float vh) {
    Length l;
    if (ascii_ieq(val, "normal")) {
        st.line_height = kNormalLineHeight;
        st.line_height_px = -1.0f;
        return true;
    }
    ContainerUnits above = g_container_units ? *g_container_units : ContainerUnits{}; // lh is that of the parent here
    above.rules = nullptr;
    const ContainerUnitsScope use_above(g_container_units ? &above : nullptr);
    float times = 0.0f;
    const bool number = is_unitless(val) || (is_math_function(val) && parse_number(val, times)); // calc(20px / 1em)
    const UnitlessScope unitless(number);
    const LengthScale scale(number ? 1.0f : g_length_scale);
    if (!parse_length(val, l, font_px, root_px, vw, vh) || l.is_auto()) return false;
    const float v = times != 0.0f ? times : l.resolve(font_px, font_px, root_px, vw, vh);
    if (!(v >= 0.0f) || !std::isfinite(v)) return false;
    if (number) {
        st.line_height = v;
        st.line_height_px = -1.0f;
    } else {
        st.line_height_px = v; // the multiple follows when the font size is final
    }
    return true;
}

void finalize_line_height(ComputedStyle& s) {
    if (s.line_height_px >= 0.0f) s.line_height = s.line_height_px / std::max(1e-3f, s.font_size);
}

// font-feature-settings has precedence over the other properties
FontFeatures used_features(const ComputedStyle& s) {
    FontFeatures out = s.font_features ? *s.font_features : FontFeatures{};
    const auto add = [&](const auto& names, uint32_t bits) {
        for (size_t i = 0; bits >> i; ++i) {
            const uint32_t tag = font_tag(names[i].tag);
            if ((bits >> i & 1u) && std::none_of(out.begin(), out.end(), [&](const auto& f) { return f.first == tag; })) out.emplace_back(tag, 1u);
        }
    };
    add(kFontNumeric, s.font_numeric);
    add(kFontEastAsian, s.font_east_asian);
    out.erase(std::remove_if(out.begin(), out.end(), [](const auto& f) { return f.second == 0; }), out.end());
    std::sort(out.begin(), out.end());
    return out;
}

// CSS Text 3 §8.2: no common ligatures between spaced letters
void finalize_font_list(ComputedStyle& s, const MediaEnv& env) {
    const bool on = !s.no_ligatures && !(s.font_ligatures & kNoCommonLigatures) && s.letter_spacing == 0.0f;
    bool kerning = s.font_kerning != ComputedStyle::FontKerning::None;
    if (s.font_features) for (const auto& [tag, value] : *s.font_features) if (tag == font_tag("kern")) kerning = value != 0;
    FontFeatures features = s.font_numeric || s.font_east_asian || s.font_features ? used_features(s) : FontFeatures{};
    if (!s.font_families && features.empty() && s.font_caps == FontCaps::Normal) return;
    if (s.font_families && (s.font_families->ligatures == on && s.font_families->kerning == kerning && s.font_families->caps == s.font_caps && s.font_families->features == features && s.font_families->no_synthesis == s.no_synthesis && s.font_families->axes == s.font_axes && s.font_families->scope == font_scope(env.page, env.frame))) return;
    auto list = s.font_families ? std::make_shared<FontFamilyList>(*s.font_families) : std::make_shared<FontFamilyList>();
    list->ligatures = on;
    list->kerning = kerning;
    list->caps = s.font_caps;
    list->feature_hash = font_feature_hash(features, s.font_caps);
    list->features = std::move(features);
    list->no_synthesis = s.no_synthesis;
    list->axes = s.font_axes;
    list->scope = font_scope(env.page, env.frame);
    s.font_families = std::move(list);
}

// The values of text-box: trim and edge in any order, each only once. `parts`: 1 trim, 2 edge, 3 both
bool parse_text_box(std::string_view val, int parts, uint8_t& trim, TextBoxEdge& edge) {
    using Line = TextBoxEdge::Line;
    const auto words = split_css_tokens(val);
    const auto is = [&](size_t i, std::string_view w) { return i < words.size() && ascii_ieq(words[i], w); };
    trim = 0;
    edge = {};
    if (words.size() == 1 && parts == 3 && is(0, "normal")) return true;
    bool trimmed = false, edged = false;
    for (size_t i = 0; i < words.size(); ++i) {
        const bool start = is(i, "trim-start"), end = is(i, "trim-end"), both = is(i, "trim-both");
        if ((parts & 1) && !trimmed && (start || end || both || is(i, "none"))) {
            trimmed = true;
            trim = static_cast<uint8_t>((start || both ? kTrimStart : 0) | (end || both ? kTrimEnd : 0));
            continue;
        }
        if (!(parts & 2) || edged) return false;
        edged = true;
        const bool text = is(i, "text"), cap = is(i, "cap"), ex = is(i, "ex");
        if (is(i, "auto")) continue;
        if (!text && !cap && !ex) return false;
        edge.over = text ? Line::Text : cap ? Line::Cap : Line::Ex;
        if (is(i + 1, "alphabetic") || is(i + 1, "text")) edge.under = ascii_ieq(words[++i], "text") ? Line::Text : Line::Alphabetic;
        else if (text) edge.under = Line::Text;
        else return false;
    }
    if (parts == 3 && !trimmed) trim = kTrimStart | kTrimEnd;
    return trimmed || edged;
}

// An <integer>; the result of a math function is rounded
bool parse_integer(std::string_view val, int& out) {
    CssNumber n;
    if (!is_math_function(val)) return std::all_of(val.begin() + (!val.empty() && (val[0] == '-' || val[0] == '+')), val.end(), is_ascii_digit) && parse_int(val, out);
    if (!parse_css_number(val, n) || n.type != CssNumber::Type::Number) return false;
    constexpr double lo = std::numeric_limits<int>::min(), hi = std::numeric_limits<int>::max();
    out = static_cast<int>(std::clamp(std::floor(n.value + 0.5), lo, hi));
    return true;
}

void set_font_weight(ComputedStyle& st, const ComputedStyle* parent, std::string_view val) {
    const int w = parent ? parent->font_weight : 400;
    float n = 0.0f;
    if (ascii_ieq(val, "bold")) st.font_weight = 700;
    else if (ascii_ieq(val, "normal")) st.font_weight = 400;
    else if (ascii_ieq(val, "bolder")) st.font_weight = w < 350 ? 400 : w < 550 ? 700 : std::max(w, 900);
    else if (ascii_ieq(val, "lighter")) st.font_weight = w < 550 ? std::min(w, 100) : w < 750 ? 400 : 700;
    else if (parse_number(val, n) && ((n >= 1.0f && n <= 1000.0f) || is_math_function(val))) st.font_weight = static_cast<int>(std::clamp(n, 1.0f, 1000.0f));
}

// CSS Fonts 4 2.7: [ style || variant || weight || stretch ]? size [ / line-height ]? family; or a system font
void parse_font(ComputedStyle& st, const ComputedStyle* parent, std::string_view val, float parent_px, float root_px, float vw, float vh) {
    size_t pos = 0;
    auto skip_spaces = [&]() { while (pos < val.size() && is_ascii_space(val[pos])) ++pos; };
    auto next = [&]() { // up to a space or slash outside of strings and functions
        skip_spaces();
        const size_t start = pos;
        int depth = 0;
        for (char quote = 0; pos < val.size(); ++pos) {
            const char c = val[pos];
            if (c == '\\' && pos + 1 < val.size()) ++pos;
            else if (quote) quote = c == quote ? 0 : quote;
            else if (c == '"' || c == '\'') {
                if (depth <= 0 && pos > start) break;
                quote = c;
            } else if (c == '(') ++depth;
            else if (c == ')') {
                if (--depth <= 0) { ++pos; break; }
            } else if (depth <= 0 && (is_ascii_space(c) || c == '/')) break;
        }
        return val.substr(start, pos - start);
    };
    auto in = [](std::string_view t, std::initializer_list<std::string_view> names) {
        return std::any_of(names.begin(), names.end(), [&](std::string_view n) { return ascii_ieq(t, n); });
    };
    std::string_view weight = "normal", line_height = "normal", t;
    bool italic = false, oblique = false;
    FontCaps caps = FontCaps::Normal;
    FontAxes axes;
    enum : uint8_t { kStyle = 1, kCaps = 2, kWeight = 4, kStretch = 8 };
    uint8_t given = 0;
    int words = 0;
    const auto again = [&](uint8_t kind) { return std::exchange(given, static_cast<uint8_t>(given | kind)) & kind; };
    for (;; ++words) {
        t = next();
        if (t.empty() || words > 4) return; // each of the four once, or normal
        float n = 0.0f;
        const size_t digits = scan_css_number(t, n);
        if (in(t, {"italic", "oblique"})) {
            if (again(kStyle)) return;
            italic = true;
            oblique = ascii_ieq(t, "oblique");
            continue;
        }
        if (oblique && digits && in(t.substr(digits), {"deg", "grad", "rad", "turn"})) {
            oblique = false;
            --words;
            continue;
        }
        oblique = false;
        if (in(t, {"bold", "bolder", "lighter"}) || (digits == t.size() && n >= 1.0f && n <= 1000.0f)) {
            if (again(kWeight)) return;
            weight = t;
            continue;
        }
        if (in(t, {"normal"})) continue;
        if (in(t, {"small-caps"})) {
            if (again(kCaps)) return;
            caps = FontCaps::Small;
            continue;
        }
        if (float percent; t.back() != '%' && parse_font_stretch(t, percent)) {
            if (again(kStretch)) return;
            axes.stretch = percent;
            continue;
        }
        break;
    }
    std::string_view family;
    if (in(val, {"caption", "icon", "menu", "message-box", "small-caption", "status-bar"})) {
        t = "13.3333px";
        family = "sans-serif";
    } else {
        skip_spaces();
        if (pos < val.size() && val[pos] == '/') {
            ++pos;
            line_height = next();
        }
        family = trim_view(val.substr(pos));
        if (!is_font_family_list(family)) return;
    }
    const float old_size = st.font_size;
    const bool old_absolute = st.font_size_absolute;
    if (!parse_font_size(st, t, parent_px, root_px, vw, vh)) return;
    if (!set_line_height(st, line_height, g_final_font_px >= 0.0f ? g_final_font_px : st.font_size, root_px, vw, vh)) {
        st.font_size = old_size;
        st.font_size_absolute = old_absolute;
        return;
    }
    set_font_weight(st, parent, weight);
    st.font_italic = italic;
    st.font_caps = caps;
    st.font_axes.set(std::move(axes));
    parse_css_font_family(family, st.font_family, st.font_families);
}

// Applies every declaration but custom properties, which resolve_custom_props() handles beforehand.
// The keywords of properties that take nothing else; an unknown one makes the declaration invalid
// CSS Display 3: the one word that means the same as an outer and an inner kind; empty if they do not go together
std::string_view single_display(std::string_view val) {
    if (val.find_first_of(" \t\n\f\r") == std::string_view::npos) {
        static constexpr std::string_view kWords[] = {"block", "inline", "inline-block", "flex", "inline-flex", "grid", "inline-grid", "table", "inline-table", "table-row", "table-cell",
                                                      "table-row-group", "table-header-group", "table-footer-group", "table-column", "table-column-group", "table-caption", "list-item",
                                                      "flow-root", "contents", "none"};
        if (ascii_ieq(val, "-webkit-box") || ascii_ieq(val, "-webkit-inline-box")) return val;
        if (ascii_ieq(val, "-webkit-flex") || ascii_ieq(val, "-webkit-inline-flex")) val.remove_prefix(8);
        return std::any_of(std::begin(kWords), std::end(kWords), [&](std::string_view w) { return ascii_ieq(w, val); }) ? val : std::string_view{};
    }
    std::string_view outer, inner;
    bool item = false;
    for (auto tok : split_ws(val)) {
        const bool out = ascii_ieq(tok, "block") || ascii_ieq(tok, "inline");
        const bool in = ascii_ieq(tok, "flow") || ascii_ieq(tok, "flow-root") || ascii_ieq(tok, "flex") || ascii_ieq(tok, "grid") || ascii_ieq(tok, "table");
        if (out && outer.empty()) outer = tok;
        else if (in && inner.empty()) inner = tok;
        else if (!item && ascii_ieq(tok, "list-item")) item = true;
        else return {};
    }
    const bool inl = ascii_ieq(outer, "inline"), flow = inner.empty() || ascii_ieq(inner, "flow"), root = ascii_ieq(inner, "flow-root");
    if (item) return !flow && !root ? std::string_view{} : !inl ? "list-item" : root ? "inline-block" : "inline";
    if (flow) return inl ? "inline" : "block";
    if (!inl) return inner;
    return root ? "inline-block" : ascii_ieq(inner, "flex") ? "inline-flex" : ascii_ieq(inner, "grid") ? "inline-grid" : "inline-table";
}

// CSS Grid 7.3: strings of names and dots, each name a rectangle; false if they are not
bool parse_grid_areas(std::string_view val, GridAreas& out) {
    GridAreas areas;
    std::unordered_map<std::string, int> cells;
    val = trim_view(val);
    if (val.empty()) return false;
    for (bool none = ascii_ieq(val, "none"); !none && !val.empty(); val = trim_view(val)) {
        const size_t end = val[0] == '"' || val[0] == '\'' ? val.find(val[0], 1) : std::string_view::npos;
        if (end == std::string_view::npos) return false;
        const std::string_view row = val.substr(1, end - 1);
        val.remove_prefix(end + 1);
        const int y = ++areas.rows;
        int x = 0;
        for (size_t i = 0; i < row.size();) {
            const size_t from = i;
            if (is_ascii_space(row[i])) { ++i; continue; }
            ++x;
            while (i < row.size() && row[i] == '.') ++i;
            if (i > from) continue;
            while (i < row.size() && (is_ascii_alpha(row[i]) || is_ascii_digit(row[i]) || row[i] == '-' || row[i] == '_' || row[i] == '\\' || static_cast<unsigned char>(row[i]) >= 0x80)) ++i;
            if (i == from) return false;
            const std::string name(row.substr(from, i - from));
            GridAreaRect& r = areas.try_emplace(name, GridAreaRect{y, 1, x, 1}).first->second;
            r.row_span = y - r.row_start + 1;
            r.col_span = std::max(r.col_span, x - r.col_start + 1);
            if (x < r.col_start) return false;
            ++cells[name];
        }
        if (x == 0 || (y > 1 && x != areas.cols)) return false;
        areas.cols = x;
    }
    for (const auto& [name, r] : areas) if (cells[name] != r.row_span * r.col_span) return false;
    out = std::move(areas);
    return true;
}

bool known_keyword(PropId pid, std::string_view val) {
    auto any = [&](std::initializer_list<std::string_view> words) {
        for (std::string_view w : words) if (ascii_ieq(val, w)) return true;
        return false;
    };
    switch (pid) {
    case PropId::Float: return any({"none", "left", "right", "inline-start", "inline-end"});
    case PropId::Clear: return any({"none", "left", "right", "both", "inline-start", "inline-end"});
    case PropId::Visibility: return any({"visible", "hidden", "collapse"});
    case PropId::PointerEvents: return any({"auto", "none", "all", "bounding-box", "visible", "visiblepainted", "visiblefill", "visiblestroke", "painted", "fill", "stroke"});
    case PropId::ObjectFit: return any({"fill", "contain", "cover", "none", "scale-down"});
    case PropId::TextAlign: return any({"left", "right", "center", "justify", "start", "end", "match-parent", "-webkit-auto", "-webkit-left", "-webkit-right", "-webkit-center",
                                        "-webkit-match-parent", "-moz-left", "-moz-right", "-moz-center", "-internal-center"});
    case PropId::TextAlignLast: return any({"auto", "left", "right", "center", "justify", "start", "end"});
    case PropId::CaptionSide: return any({"top", "bottom"});
    case PropId::GridTemplateAreas: {
        GridAreas areas;
        return parse_grid_areas(val, areas);
    }
    case PropId::TextIndent: {
        Length l;
        return has_plain_number(val) || (parse_length(val, l) && !l.is_auto() && !l.is_intrinsic());
    }
    case PropId::ColorScheme: return !color_scheme_text(val).empty();
    case PropId::FontFamily: return is_font_family_list(val);
    case PropId::FontSynthesis: {
        uint8_t off;
        return parse_font_synthesis(val, off);
    }
    case PropId::FontSynthesisWeight: case PropId::FontSynthesisStyle: case PropId::FontSynthesisSmallCaps: case PropId::FontOpticalSizing: return any({"auto", "none"});
    case PropId::FontStretch: {
        float percent;
        return parse_font_stretch(val, percent);
    }
    case PropId::FontVariationSettings: {
        std::vector<std::pair<uint32_t, float>> settings;
        return parse_font_variations(val, settings);
    }
    case PropId::TextDecoration: {
        DecorationParts parts;
        return split_decoration(val, parts);
    }
    case PropId::LetterSpacing: case PropId::WordSpacing: {
        Length l;
        return any({"normal"}) || has_plain_number(val) || (parse_length(val, l) && !l.is_auto() && !l.is_intrinsic() && l.unit != Length::Unit::Percent && l.calc_pct == 0.0f);
    }
    case PropId::TextDecorationStyle: return any({"solid", "double", "dotted", "dashed", "wavy"});
    case PropId::TextDecorationSkipInk: return any({"auto", "none"});
    case PropId::TextDecorationLine: {
        LineWords words;
        const auto tokens = split_css_tokens(val);
        return !tokens.empty() && std::all_of(tokens.begin(), tokens.end(), [&](std::string_view w) { return words.take(w); });
    }
    case PropId::TextBox: case PropId::TextBoxTrim: case PropId::TextBoxEdge: {
        uint8_t trim;
        TextBoxEdge edge;
        return parse_text_box(val, pid == PropId::TextBox ? 3 : pid == PropId::TextBoxTrim ? 1 : 2, trim, edge);
    }
    case PropId::TextWrapMode: return any({"wrap", "nowrap"});
    case PropId::WhiteSpaceCollapse: return any({"collapse", "preserve", "preserve-breaks", "preserve-spaces", "break-spaces"});
    case PropId::WordBreak: return any({"normal", "break-all", "keep-all", "break-word", "auto-phrase"});
    case PropId::OverflowWrap: return any({"normal", "break-word", "anywhere"});
    case PropId::FlexDirection: return any({"row", "row-reverse", "column", "column-reverse"});
    case PropId::ScrollBehavior: return any({"auto", "smooth"});
    case PropId::ScrollbarWidth: return any({"auto", "thin", "none"});
    case PropId::ContainerType: return any({"normal", "size", "inline-size", "scroll-state", "size scroll-state", "inline-size scroll-state", "scroll-state size", "scroll-state inline-size"});
    case PropId::FlexWrap: return any({"nowrap", "wrap", "wrap-reverse"});
    default: return true;
    }
}

// One longhand of border-image, or all of them (CSS Backgrounds 3, 6)
bool parse_border_image(std::string_view val, PropId pid, const ValueContext& cx, BorderImage& out) {
    const auto repeat_word = [](std::string_view t, EdgeRepeat& r) {
        static constexpr std::pair<std::string_view, EdgeRepeat> kNames[] = {
            {"stretch", EdgeRepeat::Stretch}, {"repeat", EdgeRepeat::Repeat}, {"round", EdgeRepeat::Round}, {"space", EdgeRepeat::Space}};
        return parse_keyword(t, kNames, r);
    };
    const auto side = [&](std::string_view t, PropId what, Length& l) {
        float number = 0.0f;
        if (parse_number(t, number)) {
            l = {number, 0.0f, Length::Unit::Fr};
            return number >= 0.0f;
        }
        if (!parse_length(t, l, cx.font, cx.root_font, cx.vw, cx.vh) || l.is_intrinsic()) return false;
        if (l.is_auto()) return what == PropId::BorderImageWidth;
        const bool percent = l.unit == Length::Unit::Percent || l.unit == Length::Unit::Calc;
        if (percent ? what == PropId::BorderImageOutset : what == PropId::BorderImageSlice) return false;
        if (!percent) l = Length::px(l.resolve(0.0f, cx.font, cx.root_font, cx.vw, cx.vh));
        if (t.back() == ')' && l.unit != Length::Unit::Calc) l.value = std::max(0.0f, l.value);
        return l.unit == Length::Unit::Calc || l.value >= 0.0f;
    };
    const auto sides = [&](const std::vector<std::string_view>& t, PropId what, std::array<Length, 4>& to) {
        if (t.empty() || t.size() > 4) return false;
        for (size_t i = 0; i < 4; ++i)
            if (!side(t[i < t.size() ? i : i == 3 && t.size() > 1 ? 1 : 0], what, to[i])) return false;
        return true;
    };
    const auto split = [](std::string_view v) {
        const auto t = split_css_tokens(v);
        return std::vector<std::string_view>(t.begin(), t.end());
    };
    const auto slices = [&](std::vector<std::string_view> t, BorderImage& b) {
        const bool first = !t.empty() && ascii_ieq(t.front(), "fill"), last = t.size() > 1 && ascii_ieq(t.back(), "fill");
        if (first) t.erase(t.begin());
        else if (last) t.pop_back();
        b.fill = first || last;
        return sides(t, PropId::BorderImageSlice, b.slice);
    };
    BorderImage b = out;
    if (pid == PropId::BorderImageSource) {
        if (!parse_fill_image(val, cx, b.source)) return false;
    } else if (pid == PropId::BorderImageSlice) {
        if (!slices(split(val), b)) return false;
    } else if (pid == PropId::BorderImageWidth || pid == PropId::BorderImageOutset) {
        if (!sides(split(val), pid, pid == PropId::BorderImageWidth ? b.width : b.outset)) return false;
    } else if (pid == PropId::BorderImageRepeat) {
        const auto t = split(val);
        if (t.empty() || t.size() > 2 || !repeat_word(t[0], b.repeat_x) || !repeat_word(t.back(), b.repeat_y)) return false;
    } else {
        b = {};
        const auto parts = split_top_level(val, '/');
        if (parts.size() > 3) return false;
        bool source = false, repeat = false;
        for (size_t i = 0; i < parts.size(); ++i) {
            std::vector<std::string_view> own;
            const auto t = split(parts[i]);
            for (size_t k = 0; k < t.size(); ++k) {
                EdgeRepeat r, second;
                Length l;
                if ((i == 0 && ascii_ieq(t[k], "fill")) || (!ascii_ieq(t[k], "none") && side(t[k], i == 0 ? PropId::BorderImageSlice : i == 1 ? PropId::BorderImageWidth : PropId::BorderImageOutset, l))) {
                    if (!own.empty() && own.back().data() != t[k - 1].data()) return false; // not side by side
                    own.push_back(t[k]);
                } else if (repeat_word(t[k], r)) {
                    if (repeat) return false;
                    repeat = true;
                    b.repeat_x = b.repeat_y = r;
                    if (k + 1 < t.size() && repeat_word(t[k + 1], second)) {
                        b.repeat_y = second;
                        ++k;
                    }
                } else {
                    if (source || !parse_fill_image(t[k], cx, b.source)) return false;
                    source = true;
                }
            }
            if (i == 0 ? (!own.empty() || parts.size() > 1) && !slices(own, b)
                : i == 1 ? (!own.empty() || parts.size() < 3) && !sides(own, PropId::BorderImageWidth, b.width)
                         : !sides(own, PropId::BorderImageOutset, b.outset)) return false;
        }
    }
    out = std::move(b);
    return true;
}

// border-radius with its radii along y behind a slash, or a single corner
bool parse_corners(std::string_view val, PropId pid, float fp, float root_font, float vw, float vh, CornerStyle& out) {
    const auto radius = [&](std::string_view t, Length& l) {
        if (!parse_length(t, l, fp, root_font, vw, vh) || l.is_auto() || l.is_intrinsic()) return false;
        if (l.unit != Length::Unit::Percent && l.unit != Length::Unit::Calc) l = Length::px(l.resolve(0.0f, fp, root_font, vw, vh));
        if (t.back() == ')' && l.unit != Length::Unit::Calc) l.value = std::max(0.0f, l.value); // CSS Values 4, 10.5
        return l.unit == Length::Unit::Calc || l.value >= 0.0f;
    };
    if (pid != PropId::BorderRadius) {
        const auto t = split_css_tokens(val);
        Length x, y;
        if (t.empty() || t.size() > 2 || !radius(t[0], x) || !radius(t[t.size() - 1], y)) return false;
        out.x[corner_index(pid)] = x;
        out.y[corner_index(pid)] = y;
        return true;
    }
    const auto axes = split_top_level(val, '/');
    if (axes.empty() || axes.size() > 2) return false;
    CornerStyle c;
    for (size_t axis = 0; axis < axes.size(); ++axis) {
        const auto t = split_css_tokens(axes[axis]);
        if (t.empty() || t.size() > 4) return false;
        std::array<Length, 4>& to = axis ? c.y : c.x;
        for (size_t i = 0; i < 4; ++i)
            if (!radius(t[i < t.size() ? i : i == 3 && t.size() > 1 ? 1 : 0], to[i])) return false;
    }
    if (axes.size() == 1) c.y = c.x;
    out = c;
    return true;
}

// CSS Shapes 1, 3.1 and CSS Masking 1, 5.1
class ClipPathParser {
public:
    ClipPathParser(float font, float root, float vw, float vh) : _font(font), _root(root), _vw(vw), _vh(vh) {}

    // False if the value is not valid
    bool parse(std::string_view val, ClipPath& out) const {
        out = {};
        if (ascii_ieq(trim_view(val), "none")) return true;
        bool boxed = false;
        for (const std::string_view t : split_css_tokens(val)) {
            if (!boxed && geometry_box(t, out.box)) { boxed = true; continue; }
            if (out.kind != ClipPath::Kind::None) return false;
            const size_t open = t.find('(');
            if (open == std::string_view::npos || open == 0 || t.back() != ')') return false;
            if (!shape(ascii_lower(t.substr(0, open)), trim_view(t.substr(open + 1, t.size() - open - 2)), out)) return false;
        }
        if (out.kind == ClipPath::Kind::Url) return !boxed;
        if (out.kind == ClipPath::Kind::None) out.kind = ClipPath::Kind::Box;
        return boxed || out.kind != ClipPath::Kind::Box;
    }

private:
    using Tokens = std::vector<std::string_view>;
    float _font, _root, _vw, _vh;

    static bool geometry_box(std::string_view t, ClipPath::Box& out) {
        static constexpr std::string_view kNames[] = {"border-box", "padding-box", "content-box", "margin-box", "fill-box", "stroke-box", "view-box"};
        for (size_t i = 0; i < std::size(kNames); ++i) if (ascii_ieq(t, kNames[i])) return out = static_cast<ClipPath::Box>(i), true;
        return false;
    }

    static Tokens tokens(std::string_view s) {
        const auto t = split_css_tokens(s);
        return Tokens(t.begin(), t.end());
    }

    bool length(std::string_view t, Length& out) const {
        Length l;
        if (!parse_length(t, l, _font, _root, _vw, _vh) || l.is_auto() || l.is_intrinsic() || l.unit == Length::Unit::Fr) return false;
        out = l.unit == Length::Unit::Percent || l.unit == Length::Unit::Calc ? l : Length::px(l.resolve(0.0f, _font, _root, _vw, _vh));
        return true;
    }

    // What is left of 100% behind `a`, and behind `b` too
    bool rest(std::string_view a, std::string_view b, Length& out) const {
        Length l[2] = {Length::px(0.0f), Length::px(0.0f)};
        std::string sum = "calc(100%";
        for (size_t i = 0; i < 2; ++i) {
            const std::string_view t = i ? b : a;
            if (t.empty()) continue;
            if (!length(t, l[i])) return false;
            sum += " - (" + std::string(t) + (l[i] == Length::px(0.0f) && is_ascii_digit(t.back()) ? "px)" : ")");
        }
        if (l[0].math || l[1].math) return length(sum + ")", out);
        float pct = 100.0f, px = 0.0f;
        bool percent = true;
        for (const Length& part : l) {
            const bool is_pct = part.unit == Length::Unit::Percent;
            pct -= is_pct ? part.value : part.calc_pct;
            px -= is_pct ? 0.0f : part.value;
            percent = percent && (is_pct || part.value == 0.0f) && part.unit != Length::Unit::Calc;
        }
        out = percent ? Length::pct(pct) : Length::calc(pct, px);
        return true;
    }

    // CSS Values 4, 9: one, two or four values
    bool position(const Tokens& t, Length& x, Length& y) const {
        enum class Word : uint8_t { Start, End, Center, None };
        const auto word = [](std::string_view s, bool across) {
            if (ascii_ieq(s, across ? "left" : "top")) return Word::Start;
            if (ascii_ieq(s, across ? "right" : "bottom")) return Word::End;
            return ascii_ieq(s, "center") ? Word::Center : Word::None;
        };
        const auto named = [&](std::string_view s, bool across, Length& out) {
            const Word w = word(s, across);
            if (w != Word::None) out = Length::pct(w == Word::Start ? 0.0f : w == Word::End ? 100.0f : 50.0f);
            return w != Word::None;
        };
        x = y = Length::pct(50.0f);
        if (t.size() == 1) return named(t[0], true, x) || named(t[0], false, y) || length(t[0], x);
        if (t.size() == 2) {
            if ((named(t[0], true, x) || length(t[0], x)) && (named(t[1], false, y) || length(t[1], y))) return true;
            return named(t[0], false, y) && named(t[1], true, x);
        }
        if (t.size() != 4) return false;
        const size_t ix = word(t[0], true) == Word::None ? 2 : 0, iy = 2 - ix;
        const auto from = [&](size_t i, bool across, Length& out) {
            const Word w = word(t[i], across);
            return w == Word::Start ? length(t[i + 1], out) : w == Word::End && rest(t[i + 1], {}, out);
        };
        return from(ix, true, x) && from(iy, false, y);
    }

    // Takes the fill rule from the front of a list
    static void fill_rule(std::string_view word, ClipPath& out, bool& found) {
        found = ascii_ieq(word, "evenodd") || ascii_ieq(word, "nonzero");
        if (found) out.even_odd = ascii_ieq(word, "evenodd");
    }

    bool shape(std::string_view name, std::string_view in, ClipPath& out) const {
        using Kind = ClipPath::Kind;
        if (name == "url") {
            out.path = url_argument(in);
            out.kind = Kind::Url;
            return true;
        }
        if (name == "inset" || name == "rect" || name == "xywh") return out.kind = Kind::Inset, inset(name, in, out);
        if (name == "circle" || name == "ellipse") return out.kind = name == "circle" ? Kind::Circle : Kind::Ellipse, round(in, out);
        if (name == "path") {
            out.kind = Kind::Path;
            out.path_scale = g_length_scale;
            bool ruled = false;
            fill_rule(in.substr(0, 7), out, ruled);
            const size_t open = in.find_first_of("\"'");
            if (open == std::string_view::npos || in.size() < open + 2) return false;
            out.path = absolute_path_text(unescape_css_string(in.substr(open + 1, in.size() - open - 2)));
            return !out.path.empty();
        }
        if (name != "polygon" && name != "shape") return false;
        const auto items = split_top_level(in, ',');
        out.kind = name == "polygon" ? Kind::Polygon : Kind::Shape;
        for (size_t i = 0; i < items.size(); ++i) {
            Tokens t = tokens(items[i]);
            if (t.empty()) return false;
            bool ruled = false;
            if (i == 0) fill_rule(t[0], out, ruled);
            if (out.kind == Kind::Polygon) {
                if (ruled) { if (t.size() != 1) return false; continue; }
                std::pair<Length, Length> at;
                if (t.size() != 2 || !length(t[0], at.first) || !length(t[1], at.second)) return false;
                out.points.push_back(at);
                continue;
            }
            if (ruled) t.erase(t.begin());
            ShapeStep& s = out.steps.emplace_back();
            if (i == 0) {
                if (t.empty() || !ascii_ieq(t[0], "from") || !position(Tokens(t.begin() + 1, t.end()), s.x, s.y)) return false;
            } else if (!step(t, s)) return false;
        }
        return out.kind == Kind::Polygon ? !out.points.empty() : out.steps.size() > 1;
    }

    bool inset(std::string_view name, std::string_view in, ClipPath& out) const {
        const auto t = split_css_tokens(in);
        size_t n = 0;
        while (n < t.size() && !ascii_ieq(t[n], "round")) ++n;
        if (n < t.size()) {
            CornerStyle c;
            if (!parse_corners(trim_view(in.substr(static_cast<size_t>(t[n].data() - in.data()) + 5)), PropId::BorderRadius, _font, _root, _vw, _vh, c)) return false;
            out.inset_corners.set(c);
        }
        if (n == 0 || n > 4 || (name != "inset" && n != 4)) return false;
        if (name == "xywh") return length(t[0], out.inset_l) && length(t[1], out.inset_t) && rest(t[0], t[2], out.inset_r) && rest(t[1], t[3], out.inset_b);
        if (name == "rect") {
            const auto edge = [&](std::string_view s, bool far, Length& to) {
                if (ascii_ieq(s, "auto")) return to = Length::pct(0.0f), true;
                return far ? rest(s, {}, to) : length(s, to);
            };
            return edge(t[0], false, out.inset_t) && edge(t[1], true, out.inset_r) && edge(t[2], true, out.inset_b) && edge(t[3], false, out.inset_l);
        }
        return length(t[0], out.inset_t) && length(t[n > 1 ? 1 : 0], out.inset_r) && length(t[n > 2 ? 2 : 0], out.inset_b) &&
               length(t[n > 3 ? 3 : n > 1 ? 1 : 0], out.inset_l);
    }

    bool round(std::string_view in, ClipPath& out) const {
        const Tokens t = tokens(in);
        size_t n = 0;
        while (n < t.size() && !ascii_ieq(t[n], "at")) ++n;
        out.placed = n < t.size();
        if (out.placed && !position(Tokens(t.begin() + static_cast<ptrdiff_t>(n) + 1, t.end()), out.cx, out.cy)) return false;
        const bool circle = out.kind == ClipPath::Kind::Circle;
        if (n != 0 && n != (circle ? 1u : 2u)) return false;
        for (size_t i = 0; i < n; ++i) {
            static constexpr std::string_view kNames[] = {"closest-side", "farthest-side", "closest-corner", "farthest-corner"};
            const auto* const word = std::find_if(std::begin(kNames), std::end(kNames), [&](std::string_view w) { return ascii_ieq(t[i], w); });
            if (word != std::end(kNames)) (i ? out.extent_y : out.extent_x) = static_cast<ClipPath::Extent>(word - std::begin(kNames));
            else if (!length(t[i], i ? out.ry : out.rx)) return false;
        }
        if (circle) out.ry = out.rx, out.extent_y = out.extent_x;
        return true;
    }

    bool control(std::string_view in, bool by, std::vector<ShapeStep::Control>& out) const {
        using From = ShapeStep::From;
        Tokens t = tokens(in);
        ShapeStep::Control c;
        c.from = by ? From::Start : From::Origin;
        bool pair = by;
        if (t.size() > 2 && ascii_ieq(t[t.size() - 2], "from")) {
            const std::string_view from = t.back();
            if (ascii_ieq(from, "start")) c.from = From::Start;
            else if (ascii_ieq(from, "end")) c.from = From::End;
            else if (ascii_ieq(from, "origin")) c.from = From::Origin;
            else return false;
            t.resize(t.size() - 2);
            pair = true;
        }
        if (pair ? t.size() != 2 || !length(t[0], c.x) || !length(t[1], c.y) : !position(t, c.x, c.y)) return false;
        out.push_back(c);
        return true;
    }

    bool step(const Tokens& t, ShapeStep& s) const {
        using Kind = ShapeStep::Kind;
        static constexpr std::pair<std::string_view, Kind> kNames[] = {{"move", Kind::Move}, {"line", Kind::Line}, {"hline", Kind::HLine}, {"vline", Kind::VLine},
                                                                       {"curve", Kind::Curve}, {"smooth", Kind::Smooth}, {"arc", Kind::Arc}, {"close", Kind::Close}};
        const auto* const name = std::find_if(std::begin(kNames), std::end(kNames), [&](const auto& k) { return ascii_ieq(t[0], k.first); });
        if (name == std::end(kNames)) return false;
        s.kind = name->second;
        if (s.kind == Kind::Close) return t.size() == 1;
        if (t.size() < 3 || (!ascii_ieq(t[1], "to") && !ascii_ieq(t[1], "by"))) return false;
        s.by = ascii_ieq(t[1], "by");
        if (s.kind == Kind::HLine || s.kind == Kind::VLine) {
            const bool across = s.kind == Kind::HLine;
            Length& to = across ? s.x : s.y;
            if (t.size() != 3) return false;
            if (s.by) return length(t[2], to);
            if (ascii_ieq(t[2], "center")) return to = Length::pct(50.0f), true;
            if (ascii_ieq(t[2], across ? "left" : "top") || ascii_ieq(t[2], across ? "x-start" : "y-start")) return to = Length::pct(0.0f), true;
            if (ascii_ieq(t[2], across ? "right" : "bottom") || ascii_ieq(t[2], across ? "x-end" : "y-end")) return to = Length::pct(100.0f), true;
            return length(t[2], to);
        }
        const auto word = [&](size_t i, std::string_view w) { return i < t.size() && ascii_ieq(t[i], w); };
        size_t i = 2;
        while (i < t.size() && !(word(i, "with") || word(i, "of") || word(i, "cw") || word(i, "ccw") || word(i, "large") || word(i, "small") || word(i, "rotate"))) ++i;
        const Tokens to(t.begin() + 2, t.begin() + static_cast<ptrdiff_t>(i));
        if (s.by ? to.size() != 2 || !length(to[0], s.x) || !length(to[1], s.y) : !position(to, s.x, s.y)) return false;
        if (s.kind == Kind::Move || s.kind == Kind::Line) return i == t.size();
        if (s.kind != Kind::Arc) {
            const bool curve = s.kind == Kind::Curve;
            if (i == t.size()) return !curve;
            if (!word(i, "with") || i + 1 == t.size()) return false;
            const char* const begin = t[i + 1].data();
            const auto points = split_top_level({begin, static_cast<size_t>(t.back().data() + t.back().size() - begin)}, '/');
            return !points.empty() && points.size() <= (curve ? 2u : 1u) && std::all_of(points.begin(), points.end(), [&](std::string_view p) { return control(p, s.by, s.controls); });
        }
        bool sized = false, swept = false, chosen = false, turned = false;
        while (i < t.size()) {
            if (!sized && word(i, "of")) {
                sized = true;
                if (++i == t.size() || !length(t[i++], s.rx)) return false;
                if (i < t.size() && length(t[i], s.ry)) ++i;
            } else if (!swept && (word(i, "cw") || word(i, "ccw"))) {
                swept = true;
                s.clockwise = word(i++, "cw");
            } else if (!chosen && (word(i, "large") || word(i, "small"))) {
                chosen = true;
                s.large = word(i++, "large");
            } else if (!turned && word(i, "rotate")) {
                turned = true;
                if (++i == t.size() || !parse_css_angle(t[i++], s.angle)) return false;
                s.angle *= 180.0f / 3.14159265358979323846f;
            } else {
                return false;
            }
        }
        return sized;
    }
};

// CSS Sizing 4 5.1: auto || <number> [/ <number>]?; a ratio with 0 is like auto
bool parse_aspect_ratio(std::string_view val, float& ratio, bool& with_auto) {
    ratio = 0.0f;
    with_auto = false;
    val = trim_view(val);
    if (ascii_ieq(val, "auto")) return with_auto = true;
    if (val.size() > 5 && ascii_istarts_with(val, "auto") && is_ascii_space(val[4])) {
        with_auto = true;
        val = trim_view(val.substr(5));
    } else if (val.size() > 5 && ascii_ieq(val.substr(val.size() - 4), "auto") && is_ascii_space(val[val.size() - 5])) {
        with_auto = true;
        val = trim_view(val.substr(0, val.size() - 5));
    }
    size_t slash = 0;
    for (int depth = 0; slash < val.size() && (val[slash] != '/' || depth > 0); ++slash) depth += (val[slash] == '(') - (val[slash] == ')');
    float a = 0.0f, b = 1.0f;
    if (!parse_number(trim_view(val.substr(0, slash)), a) || a < 0.0f) return false;
    if (slash < val.size() && (!parse_number(trim_view(val.substr(slash + 1)), b) || b < 0.0f)) return false;
    if (a > 0.0f && b > 0.0f && std::isfinite(a / b)) ratio = a / b;
    return true;
}

// CSS 2.1 17.6.1: one length for both directions, or that between the columns and that between the rows
bool parse_border_spacing(std::string_view val, float& x, float& y, float fp, float root_font, float vw, float vh) {
    const auto toks = split_css_tokens(val);
    if (toks.empty() || toks.size() > 2) return false;
    Length l[2];
    for (size_t i = 0; i < toks.size(); ++i)
        if (!parse_length(toks[i], l[i], fp, root_font, vw, vh) || !is_fixed_size(l[i]) || l[i].unit == Length::Unit::Percent || l[i].calc_pct != 0.0f) return false;
    if (toks.size() == 1) l[1] = l[0];
    x = std::max(0.0f, l[0].resolve(0.0f, fp, root_font, vw, vh));
    y = std::max(0.0f, l[1].resolve(0.0f, fp, root_font, vw, vh));
    return true;
}

// Those that matter here: for the others the styles are compared in whole
bool is_inherited(PropId pid) {
    using P = PropId;
    switch (pid) {
    case P::Color: case P::Font: case P::FontFamily: case P::FontSize: case P::FontStyle: case P::FontWeight: case P::LineHeight: case P::LetterSpacing:
    case P::WordSpacing: case P::TextAlign: case P::TextTransform: case P::TextIndent: case P::WhiteSpace: case P::WordBreak: case P::OverflowWrap:
    case P::Visibility: case P::PointerEvents: case P::ListStyle: case P::ListStyleType: case P::ListStylePosition: case P::ListStyleImage: case P::Direction:
    case P::BorderCollapse: case P::BorderSpacing: case P::Quotes: return true;
    default: return false;
    }
}

const Node* style_parent(const Node* n);

// The style of this element depends on all of that of the one around it
void note_inherit(const Node* n) {
    if (const Node* p = style_parent(n)) p->gives_all = true;
}

void apply_decl(ComputedStyle& st, const ComputedStyle* parent, PropId pid, std::string_view raw_val,
                float parent_font, float root_font, float vw, float vh, std::string* out_content_expr = nullptr,
                ExpansionBudget* budget = nullptr) {
    if (pid == PropId::Unknown || pid == PropId::SvgStyle || pid == PropId::Custom || pid == PropId::All) return;

    std::string resolved_buf, tokens_buf;
    std::string_view val = trim_view(raw_val);
    if (contains_var(raw_val)) {
        // A value that turns out to be invalid now computes to `unset`; earlier declarations already lost.
        unset_property(st, parent, pid);
        if (pid == PropId::Content && out_content_expr) out_content_expr->clear();
        if (!substitute_vars(raw_val, st.custom_props.get(), resolved_buf)) return;
        // Ordinary values are parsed into small fields; only large ones may be kept as strings
        if (resolved_buf.size() > 4096 && budget && !budget->take(resolved_buf.size())) return;
        val = separate_tokens(trim_view(resolved_buf), tokens_buf);
    }
    if (val.empty()) return;
    if (const PhysicalProp physical = physical_prop(pid, st); physical.first != pid) {
        if (!g_unitless_px && has_plain_number(val) && length_use(pid) != LengthUse::Other) return; // the quirk is not for logical names
        // Pairs have one value for both sides or one for each; all of a border is for both
        const auto parts = split_css_tokens(val);
        const bool each = physical.second != PropId::Unknown && parts.size() == 2 && pid != PropId::BorderInline && pid != PropId::BorderBlock;
        apply_decl(st, parent, physical.first, each ? parts[0] : val, parent_font, root_font, vw, vh, out_content_expr, budget);
        if (physical.second != PropId::Unknown) apply_decl(st, parent, physical.second, each ? parts[1] : val, parent_font, root_font, vw, vh, out_content_expr, budget);
        return;
    }

    // CSS Cascade L4 §7.3: CSS-wide keywords apply uniformly to every standard property.
    if (ascii_ieq(val, "inherit")) {
        if (g_container_units && !is_inherited(pid)) note_inherit(g_container_units->node);
        apply_css_wide_keyword(st, parent, pid, CssWideKw::Inherit);
        if (pid == PropId::Content && out_content_expr) out_content_expr->clear();
        return;
    }
    if (ascii_ieq(val, "initial")) {
        apply_css_wide_keyword(st, parent, pid, CssWideKw::Initial);
        if (pid == PropId::Content && out_content_expr) out_content_expr->clear();
        return;
    }
    if (ascii_ieq(val, "unset")) {
        apply_css_wide_keyword(st, parent, pid, CssWideKw::Unset);
        if (pid == PropId::Content && out_content_expr) out_content_expr->clear();
        return;
    }

    if (!known_keyword(pid, val)) return;
    const LengthUse use = length_use(pid);
    const UnitlessScope unitless(use == LengthUse::Quirky && g_container_units && g_container_units->node->owner_doc && g_container_units->node->owner_doc->quirks);
    if (use != LengthUse::Other && !g_unitless_px && has_plain_number(val)) return;
    const float fp = st.font_size;
    const NumberUnits units(pid == PropId::Font && g_final_font_px >= 0.0f ? g_final_font_px : pid == PropId::FontSize || pid == PropId::Font ? parent_font : fp, root_font, vw, vh);
    const bool anchored_inset = pid == PropId::Left || pid == PropId::Right || pid == PropId::Top || pid == PropId::Bottom || pid == PropId::Inset;
    const bool anchored = (anchored_inset || pid == PropId::Width || pid == PropId::Height) && has_anchor_call(val);
    if (anchored && pid == PropId::Inset) {
        const auto parts = split_css_tokens(val);
        const size_t n = parts.size();
        const std::pair<PropId, size_t> sides[] = {{PropId::Top, 0}, {PropId::Right, n > 1 ? 1 : 0}, {PropId::Bottom, n > 2 ? 2 : 0}, {PropId::Left, n > 3 ? 3 : n > 1 ? 1 : 0}};
        if (n <= 4) for (const auto& [side, part] : sides) apply_decl(st, parent, side, parts[part], parent_font, root_font, vw, vh, out_content_expr, budget);
        return;
    }
    if (anchored && !is_value_of({GrammarType::Name::Anchored, anchored_inset ? -1.0 : 0.0, 0.0}, val)) return;
    if (anchored || ((pid == PropId::JustifySelf || pid == PropId::AlignSelf || pid == PropId::PlaceSelf) && ascii_ieq(val, "anchor-center"))) {
        apply_css_wide_keyword(st, parent, pid, CssWideKw::Initial);
        set_anchor_value(st, pid, val);
        return;
    }
    set_anchor_value(st, pid, {});
    if (const std::string_view name = text_name(pid); !name.empty()) {
        const bool by_field = pid == PropId::Display || pid == PropId::Visibility; // the table has the words that the field lacks
        const std::string_view text = pid == PropId::Display ? single_display(val) : val;
        if (text.empty()) return;
        std::string rest;
        if (by_field && !parse_svg_property(name, text, fp, root_font, vw, vh, rest)) st.svg.set(name, nullptr);
        else apply_svg_decl(st, parent, name, text, root_font, vw, vh);
    }
    auto transform_length = [&](const Length& l) {
        using U = Length::Unit;
        return l.unit == U::Em || l.unit == U::Rem || l.unit == U::Vw || l.unit == U::Vh ? Length::px(l.resolve(0.0f, fp, root_font, vw, vh)) : l;
    };

    switch (pid) {
    // Done above, as the physical ones
    case PropId::InsetBlock: case PropId::InsetBlockStart: case PropId::InsetBlockEnd: case PropId::InsetInline: case PropId::InsetInlineStart: case PropId::InsetInlineEnd:
    case PropId::MarginBlock: case PropId::MarginBlockStart: case PropId::MarginBlockEnd: case PropId::MarginInline: case PropId::MarginInlineStart: case PropId::MarginInlineEnd:
    case PropId::PaddingBlock: case PropId::PaddingBlockStart: case PropId::PaddingBlockEnd: case PropId::PaddingInline: case PropId::PaddingInlineStart: case PropId::PaddingInlineEnd:
    case PropId::BorderBlock: case PropId::BorderBlockStart: case PropId::BorderBlockEnd: case PropId::BorderInline: case PropId::BorderInlineStart: case PropId::BorderInlineEnd:
    case PropId::BorderBlockWidth: case PropId::BorderBlockStartWidth: case PropId::BorderBlockEndWidth: case PropId::BorderBlockStyle: case PropId::BorderBlockStartStyle: case PropId::BorderBlockEndStyle:
    case PropId::BorderBlockColor: case PropId::BorderBlockStartColor: case PropId::BorderBlockEndColor: case PropId::BorderInlineWidth: case PropId::BorderInlineStartWidth: case PropId::BorderInlineEndWidth:
    case PropId::BorderInlineStyle: case PropId::BorderInlineStartStyle: case PropId::BorderInlineEndStyle: case PropId::BorderInlineColor: case PropId::BorderInlineStartColor: case PropId::BorderInlineEndColor:
    case PropId::BorderStartStartRadius: case PropId::BorderStartEndRadius: case PropId::BorderEndStartRadius: case PropId::BorderEndEndRadius:
    case PropId::InlineSize: case PropId::BlockSize: case PropId::MinInlineSize: case PropId::MinBlockSize: case PropId::MaxInlineSize: case PropId::MaxBlockSize:
        break;
    case PropId::Display: {
        const std::string_view one = single_display(val);
        if (one.empty()) return;
        const auto words = split_ws(val);
        st.flow_root = (ascii_ieq(one, "flow-root") || ascii_ieq(one, "list-item")) && std::any_of(words.begin(), words.end(), [](std::string_view w) { return ascii_ieq(w, "flow-root"); });
        val = one;
        if (ascii_ieq(val, "inherit")) { if (parent) st.display = parent->display; }
        else if (ascii_ieq(val, "none")) st.display = Display::None;
        else if (ascii_ieq(val, "contents")) st.display = Display::Contents;
        else if (ascii_ieq(val, "block") || ascii_ieq(val, "flow-root")) st.display = Display::Block;
        else if (ascii_ieq(val, "inline") || ascii_ieq(val, "initial")) st.display = Display::Inline;
        else if (ascii_ieq(val, "inline-block") || ascii_ieq(val, "inline-table")) st.display = Display::InlineBlock; // rows in it make a table
        else if (ascii_ieq(val, "flex") || ascii_ieq(val, "-webkit-box")) st.display = Display::Flex;
        else if (ascii_ieq(val, "inline-flex") || ascii_ieq(val, "-webkit-inline-box")) st.display = Display::InlineFlex;
        else if (ascii_ieq(val, "grid")) st.display = Display::Grid;
        else if (ascii_ieq(val, "inline-grid")) st.display = Display::InlineGrid;
        else if (ascii_ieq(val, "table")) st.display = Display::Table;
        else if (ascii_ieq(val, "table-row")) st.display = Display::TableRow;
        else if (ascii_ieq(val, "table-cell")) st.display = Display::TableCell;
        else if (ascii_ieq(val, "table-row-group") || ascii_ieq(val, "table-header-group") || ascii_ieq(val, "table-footer-group")) st.display = Display::TableRowGroup;
        else if (ascii_ieq(val, "table-caption")) st.display = Display::TableCaption;
        else if (ascii_ieq(val, "table-column") || ascii_ieq(val, "table-column-group")) st.display = Display::TableColumn;
        else if (ascii_ieq(val, "list-item")) st.display = Display::ListItem;
        break;
    }
    case PropId::Position: {
        if (ascii_ieq(val, "static")) st.position = Position::Static;
        else if (ascii_ieq(val, "relative")) st.position = Position::Relative;
        else if (ascii_ieq(val, "absolute")) st.position = Position::Absolute;
        else if (ascii_ieq(val, "fixed")) st.position = Position::Fixed;
        else if (ascii_ieq(val, "sticky")) st.position = Position::Sticky;
        break;
    }
    case PropId::Float: {
        if (ascii_ieq(val, "left") || ascii_ieq(val, "inline-start")) st.float_mode = FloatMode::Left;
        else if (ascii_ieq(val, "right") || ascii_ieq(val, "inline-end")) st.float_mode = FloatMode::Right;
        else st.float_mode = FloatMode::None;
        break;
    }
    case PropId::Clear: {
        if (ascii_ieq(val, "left")) st.clear_mode = ClearMode::Left;
        else if (ascii_ieq(val, "right")) st.clear_mode = ClearMode::Right;
        else if (ascii_ieq(val, "both")) st.clear_mode = ClearMode::Both;
        else st.clear_mode = ClearMode::None;
        break;
    }
    case PropId::Visibility: {
        st.visible = !ascii_ieq(val, "hidden") && !ascii_ieq(val, "collapse");
        break;
    }
    case PropId::PointerEvents: {
        if (ascii_ieq(val, "none")) st.pointer_events_none = true;
        else if (ascii_ieq(val, "inherit") && parent) st.pointer_events_none = parent->pointer_events_none;
        else st.pointer_events_none = false;
        break;
    }
    case PropId::ListStyle: apply_list_style(st, val, {st.color, fp, root_font, vw, vh}); break;
    case PropId::ListStyleImage: if (!set_list_image(st, val, {st.color, fp, root_font, vw, vh})) st.list_image = nullptr; break;
    case PropId::ListStylePosition: st.list_style_inside = ascii_ieq(val, "inside"); break;
    case PropId::Appearance: st.appearance_none = ascii_ieq(val, "none"); break;
    case PropId::ListStyleType: set_list_type(st, val); break;
    case PropId::BoxSizing: {
        if (ascii_ieq(val, "border-box")) st.box_sizing = BoxSizing::BorderBox;
        else if (ascii_ieq(val, "content-box") || ascii_ieq(val, "initial")) st.box_sizing = BoxSizing::ContentBox;
        else if (ascii_ieq(val, "inherit") && parent) st.box_sizing = parent->box_sizing;
        break;
    }
    case PropId::Overflow:
    case PropId::OverflowX:
    case PropId::OverflowY: {
        auto parse_ov = [](std::string_view ov, Overflow& dst) {
            if (ascii_ieq(ov, "hidden")) dst = Overflow::Hidden;
            else if (ascii_ieq(ov, "clip")) dst = Overflow::Clip;
            else if (ascii_ieq(ov, "scroll")) dst = Overflow::Scroll;
            else if (ascii_ieq(ov, "auto")) dst = Overflow::Auto;
            else if (ascii_ieq(ov, "visible") || ascii_ieq(ov, "initial") || ascii_ieq(ov, "unset"))
                dst = Overflow::Visible;
        };
        auto toks = split_css_tokens(val);
        if (!toks.empty()) {
            if (pid == PropId::OverflowX) {
                if (ascii_ieq(toks[0], "inherit") && parent) st.overflow_x = parent->overflow_x;
                else parse_ov(toks[0], st.overflow_x);
            } else if (pid == PropId::OverflowY) {
                if (ascii_ieq(toks[0], "inherit") && parent) st.overflow_y = parent->overflow_y;
                else parse_ov(toks[0], st.overflow_y);
            } else {
                if (ascii_ieq(toks[0], "inherit") && parent) {
                    st.overflow_x = parent->overflow_x;
                    st.overflow_y = parent->overflow_y;
                } else {
                    parse_ov(toks[0], st.overflow_x);
                    parse_ov(toks.size() >= 2 ? toks[1] : toks[0], st.overflow_y);
                }
            }
            st.overflow = (st.overflow_x != Overflow::Visible) ? st.overflow_x : st.overflow_y;
        }
        break;
    }
    case PropId::ObjectFit: {
        static constexpr std::pair<std::string_view, ObjectFit> kNames[] = {
            {"fill", ObjectFit::Fill}, {"cover", ObjectFit::Cover}, {"contain", ObjectFit::Contain}, {"none", ObjectFit::None}, {"scale-down", ObjectFit::ScaleDown}};
        parse_keyword(val, kNames, st.object_fit);
        break;
    }
    case PropId::ObjectPosition: {
        const SmallTokens<8> toks = split_css_tokens(val);
        parse_fill_position({toks.begin(), toks.end()}, {st.color, fp, root_font, vw, vh}, st.object_x, st.object_y);
        break;
    }
    case PropId::AspectRatio: {
        float ratio = 0.0f;
        bool with_auto = false;
        if (!parse_aspect_ratio(val, ratio, with_auto)) break;
        st.aspect_ratio = ratio;
        st.aspect_ratio_auto = with_auto;
        break;
    }
    case PropId::Clip: {
        // CSS Masking 1, 7.1: offsets from the top and left edge, also those of the right and bottom one
        if (ascii_ieq(val, "auto")) {
            st.clip.reset();
        } else if (ascii_istarts_with(val, "rect(") && val.back() == ')') {
            std::string args(val.substr(5, val.size() - 6));
            std::replace(args.begin(), args.end(), ',', ' ');
            const auto toks = split_css_tokens(args);
            if (toks.size() != 4) break;
            ClipPath cp;
            cp.kind = ClipPath::Kind::Inset;
            Length* const to[] = {&cp.inset_t, &cp.inset_r, &cp.inset_b, &cp.inset_l};
            float edge[4] = {0.0f, std::numeric_limits<float>::infinity(), std::numeric_limits<float>::infinity(), 0.0f};
            bool ok = true;
            for (size_t i = 0; i < 4 && ok; ++i) {
                Length l;
                if (ascii_ieq(toks[i], "auto")) continue;
                ok = parse_length(toks[i], l, fp, root_font, vw, vh) && is_fixed_size(l) && l.unit != Length::Unit::Percent;
                if (!ok) break;
                edge[i] = l.resolve(0.0f, fp, root_font, vw, vh);
                *to[i] = i == 1 || i == 2 ? Length::calc(100.0f, -edge[i]) : Length::px(edge[i]);
            }
            if (!ok) break;
            if (edge[1] <= edge[3] || edge[2] <= edge[0]) {
                cp.inset_t = Length::pct(100.0f);
                cp.inset_b = Length::px(0.0f);
            }
            st.clip = std::make_shared<const ClipPath>(std::move(cp));
        }
        break;
    }
    case PropId::ClipPath: {
        ClipPath cp;
        if (ClipPathParser(fp, root_font, vw, vh).parse(val, cp)) st.clip_path = std::move(cp);
        break;
    }
    case PropId::Filter:
    case PropId::BackdropFilter: {
        FilterList list;
        if (parse_filter_list(val, list, st.color, fp, root_font, vw, vh))
            (pid == PropId::Filter ? st.filters : st.backdrop_filters) = list.empty() ? nullptr : std::make_shared<const FilterList>(std::move(list));
        break;
    }
    case PropId::MixBlendMode: {
        const auto* name = std::find_if(std::begin(kBlendModeNames), std::end(kBlendModeNames), [&](std::string_view n) { return ascii_ieq(n, val); });
        if (name != std::end(kBlendModeNames)) st.mix_blend_mode = static_cast<BlendMode>(name - std::begin(kBlendModeNames));
        break;
    }
    case PropId::Isolation: {
        if (ascii_ieq(val, "isolate")) st.isolate = st.flat_group = true;
        else if (ascii_ieq(val, "auto")) st.isolate = st.flat_group = false;
        break;
    }
    case PropId::Contain: {
        st.contain_layout = st.contain_w = st.contain_h = false;
        if (ascii_ieq(val, "none")) {
            st.isolate = st.flat_group = false;
        } else {
            for (auto tok : split_css_tokens(val)) {
                st.contain_h |= ascii_ieq(tok, "size") || ascii_ieq(tok, "strict");
                st.contain_w |= st.contain_h || ascii_ieq(tok, "inline-size");
                if (ascii_ieq(tok, "layout") || ascii_ieq(tok, "paint") ||
                    ascii_ieq(tok, "strict") || ascii_ieq(tok, "content")) {
                    st.isolate = st.contain_layout = true;
                    st.flat_group |= !ascii_ieq(tok, "layout");
                }
            }
        }
        break;
    }
    case PropId::ContentVisibility:
        st.content_visibility = ascii_ieq(val, "auto") ? ContentVisibility::Auto : ascii_ieq(val, "hidden") ? ContentVisibility::Hidden : ContentVisibility::Visible;
        break;
    case PropId::ContainIntrinsicSize:
    case PropId::ContainIntrinsicWidth:
    case PropId::ContainIntrinsicHeight: {
        // [auto? [none | <length>]]{1,2}
        float size[2] = {-1.0f, -1.0f};
        bool remembered[2] = {false, false}, before = false;
        size_t n = 0;
        for (const std::string_view t : split_css_tokens(val)) {
            if (ascii_ieq(t, "auto")) { before = true; continue; }
            Length l;
            if (n > 1 || (!ascii_ieq(t, "none") && !parse_length(t, l, fp, root_font, vw, vh))) { n = 0; break; }
            if (!l.is_auto()) size[n] = std::max(0.0f, l.resolve(0.0f, fp, root_font, vw, vh));
            remembered[n++] = std::exchange(before, false);
        }
        if (!n) break;
        const size_t second = n - 1;
        if (pid != PropId::ContainIntrinsicHeight) st.intrinsic_w = size[0], st.intrinsic_auto_w = remembered[0];
        if (pid != PropId::ContainIntrinsicWidth) st.intrinsic_h = size[second], st.intrinsic_auto_h = remembered[second];
        break;
    }
    case PropId::ContainerType: set_container_type(st, val); break;
    case PropId::ContainerName: set_container_names(st, val); break;
    case PropId::ViewTransitionName:
    case PropId::ViewTransitionClass: set_transition_name(st, val, pid); break;
    case PropId::ContainerShorthand: {
        const size_t slash = val.find('/');
        set_container_names(st, trim_view(val.substr(0, slash)));
        set_container_type(st, slash == std::string_view::npos ? std::string_view("normal") : trim_view(val.substr(slash + 1)));
        break;
    }
    case PropId::WillChange: {
        if (!ascii_ieq(val, "auto")) {
            if (ascii_icontains(val, "opacity") || ascii_icontains(val, "transform") ||
                ascii_icontains(val, "filter") || ascii_icontains(val, "z-index") ||
                ascii_icontains(val, "isolation")) {
                st.isolate = true;
            }
        }
        break;
    }
    case PropId::Zoom: break; // enter_zoom()
    case PropId::ZIndex: {
        if (ascii_ieq(val, "auto") || ascii_ieq(val, "initial")) {
            st.z_index = 0;
            st.z_index_auto = true;
        } else if (ascii_ieq(val, "inherit") && parent) {
            st.z_index = parent->z_index;
            st.z_index_auto = parent->z_index_auto;
        } else if (parse_integer(val, st.z_index)) {
            st.z_index_auto = false;
        }
        break;
    }
    case PropId::CounterReset:
        parse_counter_list(val, 0, st.counters.edit().reset);
        break;
    case PropId::CounterIncrement:
        parse_counter_list(val, 1, st.counters.edit().increment);
        break;
    case PropId::CounterSet: parse_counter_list(val, 0, st.counters.edit().set); break;
    case PropId::Quotes: parse_quotes(st, trim_view(val)); break;
    case PropId::AnchorName:
    case PropId::AnchorScope:
    case PropId::PositionAnchor:
    case PropId::PositionArea:
    case PropId::PositionTry:
    case PropId::PositionTryOrder:
    case PropId::PositionTryFallbacks: {
        if ((pid == PropId::PositionTry || pid == PropId::PositionTryFallbacks) && !supports_declaration(pid == PropId::PositionTry ? "position-try" : "position-try-fallbacks", ascii_lower(val))) break;
        const bool none = ascii_ieq(val, "none"), all = ascii_ieq(val, "all");
        std::vector<std::string> parts;
        const size_t word_end = pid == PropId::PositionTry || pid == PropId::PositionTryOrder ? std::min(val.find_first_of(" ,"), val.size()) : 0;
        const auto order = std::find(std::begin(kTryOrders), std::end(kTryOrders), val.substr(0, word_end));
        if (!none && !all) for (std::string_view part : split_top_level(val, ',')) {
            part = trim_view(part);
            if (word_end > 0 && part.data() == val.data() && order != std::end(kTryOrders)) part = trim_view(part.substr(word_end));
            if (!part.empty() && !ascii_ieq(part, "none")) parts.emplace_back(part);
            // The name of a rule is first
            if (const std::string_view name = pid == PropId::PositionTry || pid == PropId::PositionTryFallbacks ? try_name(part) : std::string_view(); !name.empty() && name.data() != part.data())
                parts.back() = std::string(name) + " " + std::string(trim_view(part.substr(0, static_cast<size_t>(name.data() - part.data())))) + std::string(part.substr(static_cast<size_t>(name.data() + name.size() - part.data())));
        }
        const std::string area = pid == PropId::PositionArea && !none ? position_area_text(val) : std::string();
        if (pid == PropId::PositionArea && !none && area.empty()) break;
        change_anchor(st, [&](AnchorStyle& a) {
            if (pid == PropId::AnchorName) a.names = std::move(parts);
            else if (pid == PropId::AnchorScope) a.scope = std::move(parts), a.scope_all = all;
            else if (pid == PropId::PositionAnchor) a.target = ascii_ieq(val, "auto") ? std::string_view() : val;
            else if (pid == PropId::PositionArea) a.area = area;
            if (pid == PropId::PositionTry || pid == PropId::PositionTryFallbacks) a.tries = std::move(parts);
            if (pid == PropId::PositionTry || pid == PropId::PositionTryOrder) a.order = order == std::end(kTryOrders) ? TryOrder::Normal : static_cast<TryOrder>(order - std::begin(kTryOrders));
        });
        break;
    }
    case PropId::Hyphens: st.hyphens = ascii_ieq(val, "none") ? Hyphens::None : ascii_ieq(val, "auto") ? Hyphens::Auto : Hyphens::Manual; break;
    case PropId::HyphenateCharacter:
        st.hyphen = val.size() > 1 && (val[0] == '"' || val[0] == '\'') ? std::make_shared<const std::string>(unescape_css_string(val.substr(1, val.size() - 2))) : nullptr;
        break;
    case PropId::Content: {
        std::string_view v = trim_view(val);
        if (out_content_expr) *out_content_expr = std::string(v);
        if (ascii_ieq(v, "none") || ascii_ieq(v, "normal")) {
            st.has_content = false;
            st.content.clear();
            st.content_parts.reset();
            st.written_content.reset();
        } else if (!out_content_expr) {
            CounterEnv empty_env;
            eval_content_value(v, empty_env, nullptr, st, {st.color, fp, root_font, vw, vh});
        }
        break;
    }
    case PropId::Width:
        parse_size(val, st.width, fp, root_font, vw, vh);
        break;
    case PropId::Height:
        parse_size(val, st.height, fp, root_font, vw, vh);
        break;
    case PropId::MinWidth:
        parse_size(val, st.min_width, fp, root_font, vw, vh);
        break;
    case PropId::MaxWidth:
        parse_size(val, st.max_width, fp, root_font, vw, vh);
        break;
    case PropId::MinHeight:
        parse_size(val, st.min_height, fp, root_font, vw, vh);
        break;
    case PropId::MaxHeight:
        parse_size(val, st.max_height, fp, root_font, vw, vh);
        break;
    case PropId::Top:
        parse_length(val, st.top, fp, root_font, vw, vh);
        break;
    case PropId::Right:
        parse_length(val, st.right, fp, root_font, vw, vh);
        break;
    case PropId::Bottom:
        parse_length(val, st.bottom, fp, root_font, vw, vh);
        break;
    case PropId::Left:
        parse_length(val, st.left, fp, root_font, vw, vh);
        break;
    case PropId::Inset: {
        Edges e; parse_edges(val, e, fp, root_font, vw, vh);
        st.top = e.top; st.right = e.right; st.bottom = e.bottom; st.left = e.left;
        break;
    }
    case PropId::Margin:
        if (ascii_ieq(val, "initial") || ascii_ieq(val, "unset") || ascii_ieq(val, "revert") || ascii_ieq(val, "revert-layer")) {
            st.margin.top = st.margin.right = st.margin.bottom = st.margin.left = Length::px(0.0f);
        } else {
            parse_edges(val, st.margin, fp, root_font, vw, vh);
        }
        break;
    case PropId::MarginTop:
        if (ascii_ieq(val, "initial") || ascii_ieq(val, "unset") || ascii_ieq(val, "revert") || ascii_ieq(val, "revert-layer"))
            st.margin.top = Length::px(0.0f);
        else
            parse_length(val, st.margin.top, fp, root_font, vw, vh);
        break;
    case PropId::MarginRight:
        if (ascii_ieq(val, "initial") || ascii_ieq(val, "unset") || ascii_ieq(val, "revert") || ascii_ieq(val, "revert-layer"))
            st.margin.right = Length::px(0.0f);
        else
            parse_length(val, st.margin.right, fp, root_font, vw, vh);
        break;
    case PropId::MarginBottom:
        if (ascii_ieq(val, "initial") || ascii_ieq(val, "unset") || ascii_ieq(val, "revert") || ascii_ieq(val, "revert-layer"))
            st.margin.bottom = Length::px(0.0f);
        else
            parse_length(val, st.margin.bottom, fp, root_font, vw, vh);
        break;
    case PropId::MarginLeft:
        if (ascii_ieq(val, "initial") || ascii_ieq(val, "unset") || ascii_ieq(val, "revert") || ascii_ieq(val, "revert-layer"))
            st.margin.left = Length::px(0.0f);
        else
            parse_length(val, st.margin.left, fp, root_font, vw, vh);
        break;
    case PropId::Padding:
        if (ascii_ieq(val, "initial") || ascii_ieq(val, "unset") || ascii_ieq(val, "revert") || ascii_ieq(val, "revert-layer")) {
            st.padding.top = st.padding.right = st.padding.bottom = st.padding.left = Length::px(0.0f);
        } else {
            parse_edges(val, st.padding, fp, root_font, vw, vh);
        }
        break;
    case PropId::PaddingTop:
        if (ascii_ieq(val, "initial") || ascii_ieq(val, "unset") || ascii_ieq(val, "revert") || ascii_ieq(val, "revert-layer"))
            st.padding.top = Length::px(0.0f);
        else
            parse_length(val, st.padding.top, fp, root_font, vw, vh);
        break;
    case PropId::PaddingRight:
        if (ascii_ieq(val, "initial") || ascii_ieq(val, "unset") || ascii_ieq(val, "revert") || ascii_ieq(val, "revert-layer"))
            st.padding.right = Length::px(0.0f);
        else
            parse_length(val, st.padding.right, fp, root_font, vw, vh);
        break;
    case PropId::PaddingBottom:
        if (ascii_ieq(val, "initial") || ascii_ieq(val, "unset") || ascii_ieq(val, "revert") || ascii_ieq(val, "revert-layer"))
            st.padding.bottom = Length::px(0.0f);
        else
            parse_length(val, st.padding.bottom, fp, root_font, vw, vh);
        break;
    case PropId::PaddingLeft:
        if (ascii_ieq(val, "initial") || ascii_ieq(val, "unset") || ascii_ieq(val, "revert") || ascii_ieq(val, "revert-layer"))
            st.padding.left = Length::px(0.0f);
        else
            parse_length(val, st.padding.left, fp, root_font, vw, vh);
        break;
    case PropId::Border:
    case PropId::BorderTop:
    case PropId::BorderRight:
    case PropId::BorderBottom:
    case PropId::BorderLeft: {
        LineParts line;
        if (!parse_line(val, line, fp, root_font, vw, vh, st.color)) break;
        if (pid == PropId::Border) st.border_image = {};
        for (size_t i = 0; i < 4; ++i) {
            if (const int only = border_side(pid); only >= 0 && static_cast<size_t>(only) != i) continue;
            st.*kBorderSides[i].width = line.width;
            st.*kBorderSides[i].style = line.style;
            st.*kBorderSides[i].color = line.color;
            st.border_color_unset = static_cast<uint8_t>((st.border_color_unset & ~(1u << i)) | (line.has_color ? 0u : 1u << i));
        }
        break;
    }
    case PropId::BorderStyle:
    case PropId::BorderTopStyle:
    case PropId::BorderRightStyle:
    case PropId::BorderBottomStyle:
    case PropId::BorderLeftStyle:
        set_border_sides<BorderStyle>(pid, val, [](std::string_view t, BorderStyle& out) { return parse_line_style(t, out); },
                                      [&](size_t i, BorderStyle v) { st.*kBorderSides[i].style = v; });
        break;
    case PropId::BorderColor:
    case PropId::BorderTopColor:
    case PropId::BorderRightColor:
    case PropId::BorderBottomColor:
    case PropId::BorderLeftColor:
        set_border_sides<CssColor>(pid, val, [&](std::string_view t, CssColor& out) { return parse_color_or_current(t, st.color, out); }, [&](size_t i, CssColor v) {
            st.*kBorderSides[i].color = v;
            st.border_color_unset = static_cast<uint8_t>(st.border_color_unset & ~(1u << i));
        });
        break;
    case PropId::BorderWidth:
    case PropId::BorderTopWidth:
    case PropId::BorderRightWidth:
    case PropId::BorderBottomWidth:
    case PropId::BorderLeftWidth:
        set_border_sides<float>(pid, val, [&](std::string_view t, float& out) { return parse_line_width(t, out, fp, root_font, vw, vh); },
                                [&](size_t i, float v) { st.*kBorderSides[i].width = v; });
        break;
    case PropId::BorderImage:
    case PropId::BorderImageSource:
    case PropId::BorderImageSlice:
    case PropId::BorderImageWidth:
    case PropId::BorderImageOutset:
    case PropId::BorderImageRepeat: {
        if (ascii_ieq(val, "initial") || ascii_ieq(val, "unset")) unset_property(st, parent, pid);
        else if (ascii_ieq(val, "inherit")) copy_border_image(st, parent ? *parent : ComputedStyle{}, pid);
        else if (BorderImage b = st.border_image.get(); parse_border_image(val, pid, {st.color, fp, root_font, vw, vh}, b))
            st.border_image.p = std::make_shared<const BorderImage>(std::move(b));
        break;
    }
    case PropId::BorderRadius:
    case PropId::BorderTopLeftRadius:
    case PropId::BorderTopRightRadius:
    case PropId::BorderBottomLeftRadius:
    case PropId::BorderBottomRightRadius: {
        if (ascii_ieq(val, "initial") || ascii_ieq(val, "unset")) {
            unset_property(st, parent, pid);
            break;
        }
        if (ascii_ieq(val, "inherit")) {
            copy_corners(st, parent ? *parent : ComputedStyle{}, pid);
            break;
        }
        CornerStyle c = st.corners.get();
        if (parse_corners(val, pid, fp, root_font, vw, vh, c)) st.corners.set(c);
        break;
    }
    case PropId::BorderCollapse: st.border_collapse = ascii_ieq(val, "collapse"); break;
    case PropId::TableLayout: st.table_layout_fixed = ascii_ieq(val, "fixed"); break;
    case PropId::BorderSpacing: {
        float x = 0.0f, y = 0.0f;
        if (!parse_border_spacing(val, x, y, fp, root_font, vw, vh)) break;
        st.border_spacing = x;
        st.border_spacing_y = y;
        break;
    }
    case PropId::Outline: {
        LineParts line;
        const auto ring = split_css_tokens(val);
        const bool system = std::any_of(ring.begin(), ring.end(), [](std::string_view t) { return ascii_ieq(t, "-webkit-focus-ring-color"); });
        std::string rest;
        if (system) { // the one word that is a color only here
            for (std::string_view t : ring) if (!ascii_ieq(t, "-webkit-focus-ring-color")) rest.append(rest.empty() ? "" : " ").append(t);
        }
        if (!(system && rest.empty()) && !parse_line(system ? std::string_view(rest) : val, line, fp, root_font, vw, vh, st.color, true)) break;
        st.outline_width = line.width;
        st.outline_style = line.style;
        st.outline_color = system ? CssColor(kFocusRing) : line.color;
        st.border_color_unset = static_cast<uint8_t>((st.border_color_unset & ~kOutlineColorUnset) | (system || line.has_color ? 0 : kOutlineColorUnset));
        break;
    }
    case PropId::OutlineWidth: parse_line_width(val, st.outline_width, fp, root_font, vw, vh); break;
    case PropId::OutlineStyle: parse_line_style(val, st.outline_style, true); break;
    case PropId::OutlineColor: {
        CssColor c;
        if (!parse_color_or_current(val, st.color, c)) break;
        st.outline_color = c;
        st.border_color_unset = static_cast<uint8_t>(st.border_color_unset & ~kOutlineColorUnset);
        break;
    }
    case PropId::OutlineOffset:
        st.outline_offset = parse_px_val(val, fp, root_font, vw, vh, 0.0f);
        break;
    case PropId::Transform: {
        std::vector<TransformOp> ops;
        if (ascii_ieq(val, "none") || parse_transform_list(val, {st.color, fp, root_font, vw, vh}, ops)) st.transforms = std::move(ops);
        break;
    }
    case PropId::Translate: {
        const auto toks = split_css_tokens(val);
        TransformOp op;
        if (!ascii_ieq(val, "none") && (toks.size() > 3 || !parse_translation({toks.begin(), toks.end()}, {st.color, fp, root_font, vw, vh}, op))) break;
        st.own_translate.assign(ascii_ieq(val, "none") ? 0 : 1, op);
        break;
    }
    case PropId::Rotate: {
        const auto toks = split_css_tokens(val);
        TransformOp op;
        op.kind = TransformOp::Kind::Rotate;
        std::vector<std::string_view> axis;
        float angle = 0.0f;
        bool has_angle = false;
        for (const auto tok : toks) {
            if (!has_angle && parse_css_angle(tok, angle) && (toks.size() == 1 || tok != "0")) has_angle = true;
            else axis.push_back(tok);
        }
        const bool none = ascii_ieq(val, "none");
        if (!none && !has_angle) break;
        float v[3] = {0.0f, 0.0f, 1.0f};
        if (axis.size() == 1 && !none) {
            if (ascii_ieq(axis[0], "x")) v[0] = 1.0f;
            else if (ascii_ieq(axis[0], "y")) v[1] = 1.0f;
            else if (!ascii_ieq(axis[0], "z")) break;
            if (v[0] != 0.0f || v[1] != 0.0f) v[2] = 0.0f;
        } else if (axis.size() == 3) {
            if (!parse_number(axis[0], v[0]) || !parse_number(axis[1], v[1]) || !parse_number(axis[2], v[2])) break;
        } else if (!axis.empty() && !none) {
            break;
        }
        st.own_rotate.assign(none ? 0 : 1, rotation_about(v[0], v[1], v[2], angle));
        break;
    }
    case PropId::Scale: {
        const auto toks = split_css_tokens(val);
        TransformOp op;
        op.kind = TransformOp::Kind::Scale;
        const bool none = ascii_ieq(val, "none");
        if (!none && !parse_scale({toks.begin(), toks.end()}, op)) break;
        st.own_scale.assign(none ? 0 : 1, op);
        break;
    }
    case PropId::TransformStyle:
        if (ascii_ieq(val, "preserve-3d") || ascii_ieq(val, "flat")) st.preserve_3d = ascii_ieq(val, "preserve-3d");
        break;
    case PropId::BackfaceVisibility:
        if (ascii_ieq(val, "hidden") || ascii_ieq(val, "visible")) st.backface_hidden = ascii_ieq(val, "hidden");
        break;
    case PropId::Perspective: {
        Length l;
        if (ascii_ieq(val, "none")) st.perspective = -1.0f;
        else if (plain_length(val, {st.color, fp, root_font, vw, vh}, l) && l.value >= 0.0f) st.perspective = l.value;
        break;
    }
    case PropId::PerspectiveOrigin: {
        const auto toks = split_css_tokens(val);
        Length x, y;
        if (!parse_fill_position({toks.begin(), toks.end()}, {st.color, fp, root_font, vw, vh}, x, y)) break;
        st.perspective_origin_x = transform_length(x);
        st.perspective_origin_y = transform_length(y);
        break;
    }
    case PropId::TransformOrigin: {
        auto toks = split_css_tokens(val);
        st.transform_origin_z = 0.0f;
        if (Length z; toks.size() == 3 && plain_length(toks[2], {st.color, fp, root_font, vw, vh}, z)) st.transform_origin_z = z.value;
        auto parse_origin_tok = [&](std::string_view t, Length& out, int& axis) -> bool {
            axis = 0; // 0 = either, 1 = X-only, 2 = Y-only
            if (ascii_ieq(t, "left"))   { out = Length::pct(0.0f);   axis = 1; return true; }
            if (ascii_ieq(t, "right"))  { out = Length::pct(100.0f); axis = 1; return true; }
            if (ascii_ieq(t, "top"))    { out = Length::pct(0.0f);   axis = 2; return true; }
            if (ascii_ieq(t, "bottom")) { out = Length::pct(100.0f); axis = 2; return true; }
            if (ascii_ieq(t, "center")) { out = Length::pct(50.0f);  axis = 0; return true; }
            Length l;
            if (parse_length(t, l, fp, root_font, vw, vh) && !l.is_auto()) {
                out = transform_length(l);
                return true;
            }
            return false;
        };
        if (toks.size() == 1) {
            Length l; int ax = 0;
            if (parse_origin_tok(toks[0], l, ax)) {
                if (ax == 2) {
                    st.transform_origin_x = Length::pct(50.0f);
                    st.transform_origin_y = l;
                } else {
                    st.transform_origin_x = l;
                    st.transform_origin_y = Length::pct(50.0f);
                }
            }
        } else if (toks.size() >= 2) {
            Length l0, l1; int ax0 = 0, ax1 = 0;
            if (parse_origin_tok(toks[0], l0, ax0) && parse_origin_tok(toks[1], l1, ax1)) {
                if (ax0 == 2 || ax1 == 1) {
                    st.transform_origin_x = l1;
                    st.transform_origin_y = l0;
                } else {
                    st.transform_origin_x = l0;
                    st.transform_origin_y = l1;
                }
            }
        }
        break;
    }
    case PropId::BackgroundImage:
    case PropId::BackgroundSize:
    case PropId::BackgroundRepeat:
    case PropId::BackgroundOrigin:
    case PropId::BackgroundClip:
    case PropId::BackgroundAttachment:
    case PropId::BackgroundBlendMode:
    case PropId::BackgroundPosition:
    case PropId::BackgroundPositionX:
    case PropId::BackgroundPositionY: {
        FillStyle b = st.bg.p ? *st.bg.p : FillStyle{};
        if (parse_background_property(b, background_part(pid), val, {st.color, fp, root_font, vw, vh}))
            st.bg.p = std::make_shared<const FillStyle>(std::move(b));
        break;
    }
    case PropId::WebkitTextFillColor: {
        if (std::optional<CssColor> c; parse_ink_color(val, c)) set_ink(st, [&](TextInk& ink) { ink.fill = c; });
        break;
    }
    case PropId::WebkitTextStroke:
    case PropId::WebkitTextStrokeWidth:
    case PropId::WebkitTextStrokeColor: {
        float width = 0.0f;
        std::optional<CssColor> color;
        bool has_width = false, has_color = false;
        for (std::string_view tok : split_css_tokens(val)) {
            if (!has_width && pid != PropId::WebkitTextStrokeColor && parse_line_width(tok, width, fp, root_font, vw, vh)) has_width = true;
            else if (!has_color && pid != PropId::WebkitTextStrokeWidth && parse_ink_color(tok, color)) has_color = true;
            else return;
        }
        if (!has_width && !has_color) return;
        set_ink(st, [&](TextInk& ink) {
            if (pid != PropId::WebkitTextStrokeColor) ink.stroke = width;
            if (pid != PropId::WebkitTextStrokeWidth) ink.stroke_color = color;
        });
        break;
    }
    case PropId::TextShadow: {
        std::vector<TextInk::Shadow> list;
        if (!ascii_ieq(val, "none")) {
            for (std::string_view layer : split_top_level(val, ',')) {
                TextInk::Shadow shadow;
                std::vector<float> lengths;
                bool has_color = false;
                for (auto tok : split_css_tokens(layer)) {
                    Length l;
                    if (!has_color && parse_ink_color(tok, shadow.color)) has_color = true;
                    else if (parse_length(tok, l, fp, root_font, vw, vh) && is_fixed_size(l) && l.unit != Length::Unit::Percent) lengths.push_back(l.resolve(0.0f, fp, root_font, vw, vh));
                    else return;
                }
                if (lengths.size() < 2 || lengths.size() > 3 || (lengths.size() == 3 && lengths[2] < 0.0f)) return;
                shadow.x = lengths[0];
                shadow.y = lengths[1];
                shadow.blur = lengths.size() == 3 ? lengths[2] : 0.0f;
                list.push_back(shadow);
            }
        }
        set_ink(st, [&](TextInk& ink) { ink.shadows = std::move(list); });
        break;
    }
    case PropId::Background: {
        FillStyle b;
        if (st.bg.p) b.blends = st.bg.p->blends; // is no part of the shorthand
        CssColor c;
        if (parse_color_or_current(val, st.color, c)) {
            st.background = c;
            st.bg.p = b.blends.empty() ? nullptr : std::make_shared<const FillStyle>(std::move(b));
            break;
        }
        LayerColor color;
        bool ok = true;
        for (std::string_view layer : split_top_level(val, ',')) {
            // A color is allowed in the last layer only
            ok = ok && !color.set && parse_fill_layer(layer, {st.color, fp, root_font, vw, vh}, b, &color);
        }
        if (!ok) break;
        st.background = color.value;
        st.bg = {};
        const bool clips = std::any_of(b.clips.begin(), b.clips.end(), [](FillBox f) { return f != FillBox::Border; });
        const bool attached = std::any_of(b.attachments.begin(), b.attachments.end(), [](FillAttachment f) { return f != FillAttachment::Scroll; });
        if (b.any() || clips || attached || !b.blends.empty()) st.bg.p = std::make_shared<const FillStyle>(std::move(b));
        break;
    }
    case PropId::BackgroundColor: {
        CssColor c;
        if (parse_color_or_current(val, st.color, c)) st.background = c;
        break;
    }
    case PropId::ColorScheme:
        if (std::string text = color_scheme_text(val); text == "normal") st.color_scheme = nullptr;
        else if (!text.empty()) st.color_scheme = std::make_shared<const std::string>(std::move(text));
        break;
    case PropId::Color: {
        // CSS Color 4 §4.4: `currentColor` on `color` itself computes to the parent's color (`inherit`).
        const CssColor inh_color = parent ? parent->color : ComputedStyle{}.color;
        if (ascii_ieq(val, "currentcolor")) {
            st.color = inh_color;
        } else {
            CssColor c;
            if (parse_color_or_current(val, inh_color, c)) st.color = c;
        }
        break;
    }
    case PropId::Fill: {
        CssColor c;
        const bool current = ascii_ieq(val, "currentColor"), none = ascii_ieq(val, "none");
        std::string paint;
        if (ascii_istarts_with(val, "url(") && parse_svg_property("stroke", val, st.font_size, root_font, vw, vh, paint)) {
            st.svg.set("fill", &paint);
            break;
        }
        if (!current && !none && !parse_color_or_current(val, st.color, c)) break;
        st.svg_fill = none ? CssColor(Color::clear()) : c;
        st.svg_fill_current = current;
        st.svg.set("fill", nullptr);
        break;
    }
    case PropId::AnimationName:
    case PropId::AnimationDuration:
    case PropId::AnimationDelay:
    case PropId::AnimationIterationCount:
    case PropId::AnimationDirection:
    case PropId::AnimationFillMode:
    case PropId::AnimationComposition:
    case PropId::AnimationTimeline:
    case PropId::AnimationRange:
    case PropId::AnimationRangeStart:
    case PropId::AnimationRangeEnd:
    case PropId::AnimationPlayState:
    case PropId::AnimationTimingFunction:
    case PropId::Animation: {
        AnimationStyle a = st.animation.p ? *st.animation.p : AnimationStyle{};
        if (parse_animation_property(a, pid, val)) st.animation.p = std::make_shared<const AnimationStyle>(std::move(a));
        break;
    }
    case PropId::TransitionProperty:
    case PropId::TransitionDuration:
    case PropId::TransitionDelay:
    case PropId::TransitionBehavior:
    case PropId::TransitionTimingFunction:
    case PropId::Transition: {
        TransitionStyle t = st.transition.p ? *st.transition.p : TransitionStyle{};
        if (parse_transition_property(t, pid, val)) st.transition.p = std::make_shared<const TransitionStyle>(std::move(t));
        break;
    }
    case PropId::Opacity: {
        float o = 1.0f;
        if (parse_number_or_percent(val, o)) st.opacity = std::clamp(o, 0.0f, 1.0f);
        break;
    }
    case PropId::BoxShadow: {
        std::vector<BoxShadow> list;
        if (!ascii_ieq(val, "none")) {
            for (std::string_view layer : split_top_level(val, ',')) {
                BoxShadow bs;
                bs.color = st.color;
                std::vector<float> lengths;
                bool has_color = false;
                for (auto tok : split_css_tokens(layer)) {
                    Length l;
                    if (!bs.inset && ascii_ieq(tok, "inset")) bs.inset = true;
                    else if (!has_color && parse_color_or_current(tok, st.color, bs.color)) has_color = true;
                    else if (parse_length(tok, l, fp, root_font, vw, vh) && !l.is_auto() && l.unit != Length::Unit::Percent)
                        lengths.push_back(l.resolve(0.0f, fp, root_font, vw, vh));
                    else return;
                }
                if (lengths.size() < 2 || lengths.size() > 4) return;
                lengths.resize(4, 0.0f);
                if (lengths[2] < 0.0f) return;
                bs.offset_x = lengths[0]; bs.offset_y = lengths[1]; bs.blur = lengths[2]; bs.spread = lengths[3];
                list.push_back(bs);
            }
        }
        st.shadows = std::move(list);
        break;
    }
    case PropId::Font: // sets what it has no words for to the initial values
        st.no_ligatures = false;
        st.font_ligatures = st.font_numeric = 0;
        st.font_east_asian = 0;
        st.font_caps = FontCaps::Normal;
        st.font_kerning = ComputedStyle::FontKerning::Auto;
        st.font_features = nullptr;
        parse_font(st, parent, val, parent_font, root_font, vw, vh);
        break;
    case PropId::FontSize: {
        parse_font_size(st, val, parent_font, root_font, vw, vh);
        break;
    }
    case PropId::FontWeight: set_font_weight(st, parent, val); break;
    case PropId::FontStyle:
        st.font_italic = ascii_ieq(val, "italic") || ascii_ieq(val, "oblique");
        break;
    case PropId::FontFamily:
        parse_css_font_family(val, st.font_family, st.font_families);
        break;
    case PropId::LineHeight: {
        set_line_height(st, val, fp, root_font, vw, vh);
        break;
    }
    case PropId::TextAlign:
        if (val == "-internal-center" && parent && parent->text_align != TextAlign::Start) { // <th>
            st.text_align = parent->text_align;
            st.block_align = parent->block_align;
            break;
        }
        if (ascii_ieq(val, "-webkit-match-parent")) { // CSS Text 3 6.1
            st.text_align = parent ? used_text_align(parent->text_align, parent->direction) : TextAlign::Start;
            st.block_align = parent ? parent->block_align : BlockAlign::None;
            break;
        }
        st.block_align = ascii_ieq(val, "-webkit-center") ? BlockAlign::Center : ascii_ieq(val, "-webkit-right") ? BlockAlign::Right
                       : ascii_ieq(val, "-webkit-left") ? BlockAlign::Left : BlockAlign::None;
        st.text_align = text_align_of(val);
        break;
    case PropId::TextAlignLast:
        st.text_align_last = ascii_ieq(val, "auto") ? TextAlign::Auto : text_align_of(val);
        break;
    case PropId::TextWrapMode:
    case PropId::WhiteSpaceCollapse: { // the parts of white-space
        const WhiteSpace ws = st.white_space;
        bool wrap = ws != WhiteSpace::NoWrap && ws != WhiteSpace::Pre, keep = ws == WhiteSpace::Pre || ws == WhiteSpace::PreWrap, lines = ws == WhiteSpace::PreLine;
        if (pid == PropId::TextWrapMode) {
            wrap = ascii_ieq(val, "wrap");
        } else {
            lines = ascii_ieq(val, "preserve-breaks");
            keep = !lines && !ascii_ieq(val, "collapse");
        }
        st.white_space = keep ? (wrap ? WhiteSpace::PreWrap : WhiteSpace::Pre) : !wrap ? WhiteSpace::NoWrap : lines ? WhiteSpace::PreLine : WhiteSpace::Normal;
        break;
    }
    case PropId::Direction:
        if (ascii_ieq(val, "rtl")) st.direction = Direction::Rtl;
        else if (ascii_ieq(val, "ltr")) st.direction = Direction::Ltr;
        break;
    case PropId::UnicodeBidi: {
        const std::string_view v = ascii_istarts_with(val, "-webkit-") ? val.substr(8) : val;
        st.unicode_bidi = ascii_ieq(v, "embed") ? UnicodeBidi::Embed : ascii_ieq(v, "isolate") ? UnicodeBidi::Isolate : ascii_ieq(v, "bidi-override") ? UnicodeBidi::Override
                        : ascii_ieq(v, "isolate-override") ? UnicodeBidi::IsolateOverride : ascii_ieq(v, "plaintext") ? UnicodeBidi::Plaintext : UnicodeBidi::Normal;
        break;
    }
    case PropId::WritingMode:
        if (ascii_ieq(val, "horizontal-tb") || ascii_ieq(val, "initial")) st.writing_mode = WritingMode::HorizontalTb;
        else if (ascii_ieq(val, "vertical-rl") || ascii_ieq(val, "sideways-rl")) st.writing_mode = WritingMode::VerticalRl;
        else if (ascii_ieq(val, "vertical-lr") || ascii_ieq(val, "sideways-lr")) st.writing_mode = WritingMode::VerticalLr;
        else if (ascii_ieq(val, "inherit") && parent) st.writing_mode = parent->writing_mode;
        break;
    case PropId::TextOverflow:
        st.text_ellipsis = ascii_icontains(val, "ellipsis");
        break;
    case PropId::WebkitLineClamp:
    case PropId::LineClamp:
        if (ascii_ieq(val, "none")) {
            st.line_clamp = 0;
        } else {
            int n = 0;
            if (parse_integer(val, n) && n > 0) st.line_clamp = n;
        }
        break;
    case PropId::FontVariant:
    case PropId::FontVariantLigatures:
    case PropId::FontVariantNumeric:
    case PropId::FontVariantCaps:
    case PropId::FontVariantEastAsian: {
        const auto words = split_css_tokens(val);
        auto has = [&](std::string_view w) { return std::any_of(words.begin(), words.end(), [&](std::string_view t) { return ascii_ieq(t, w); }); };
        const auto sets = [&](PropId part) { return pid == PropId::FontVariant || pid == part; };
        const auto bits = [&](const auto& names) {
            uint32_t out = 0;
            for (size_t i = 0; i < std::size(names); ++i) if (has(names[i].name)) out |= 1u << i;
            return out;
        };
        if (sets(PropId::FontVariantLigatures)) st.font_ligatures = has("none") ? kNoLigatures : static_cast<uint8_t>(bits(kFontLigatures));
        if (sets(PropId::FontVariantNumeric)) st.font_numeric = static_cast<uint8_t>(bits(kFontNumeric));
        if (sets(PropId::FontVariantEastAsian)) st.font_east_asian = static_cast<uint16_t>(bits(kFontEastAsian));
        if (sets(PropId::FontVariantCaps)) {
            const auto name = std::find_if(std::begin(kFontCapsNames) + 1, std::end(kFontCapsNames), has);
            st.font_caps = name == std::end(kFontCapsNames) ? FontCaps::Normal : static_cast<FontCaps>(name - std::begin(kFontCapsNames));
        }
        break;
    }
    case PropId::FontKerning: {
        using Kerning = ComputedStyle::FontKerning;
        st.font_kerning = ascii_ieq(val, "none") ? Kerning::None : ascii_ieq(val, "normal") ? Kerning::Normal : Kerning::Auto;
        break;
    }
    case PropId::FontSynthesis: {
        uint8_t off;
        if (parse_font_synthesis(val, off)) st.no_synthesis = off;
        break;
    }
    case PropId::FontSynthesisWeight:
    case PropId::FontSynthesisStyle:
    case PropId::FontSynthesisSmallCaps: {
        const uint8_t bit = synthesis_bit(pid);
        st.no_synthesis = static_cast<uint8_t>((st.no_synthesis & ~bit) | (ascii_ieq(val, "none") ? bit : 0));
        break;
    }
    case PropId::FontStretch: {
        FontAxes a = st.font_axes.get();
        if (parse_font_stretch(val, a.stretch)) st.font_axes.set(std::move(a));
        break;
    }
    case PropId::FontVariationSettings: {
        FontAxes a = st.font_axes.get();
        if (!parse_font_variations(val, a.settings)) break;
        // By tag, the last one of each counts
        std::stable_sort(a.settings.begin(), a.settings.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
        size_t n = 0;
        for (const auto& s : a.settings) {
            if (n && a.settings[n - 1].first == s.first) --n;
            a.settings[n++] = s;
        }
        a.settings.resize(n);
        st.font_axes.set(std::move(a));
        break;
    }
    case PropId::FontOpticalSizing: {
        FontAxes a = st.font_axes.get();
        a.optical = !ascii_ieq(val, "none");
        st.font_axes.set(std::move(a));
        break;
    }
    case PropId::FontFeatureSettings: {
        // "liga" 0, or off; without a value it is on
        bool off = false;
        FontFeatures features;
        for (std::string_view item : split_top_level(val, ',')) {
            const auto words = split_css_tokens(item);
            if (words.empty() || words[0].size() != 6) continue;
            int value = 1;
            if (words.size() > 1 && ascii_ieq(words[1], "off")) value = 0;
            else if (words.size() > 1 && !ascii_ieq(words[1], "on") && !parse_integer(words[1], value)) continue;
            const uint32_t tag = font_tag(words[0].substr(1, 4));
            if (tag == font_tag("liga")) off = value == 0;
            const auto known = std::find_if(features.begin(), features.end(), [&](const auto& f) { return f.first == tag; });
            if (known != features.end()) known->second = static_cast<uint32_t>(value);
            else features.emplace_back(tag, static_cast<uint32_t>(value));
        }
        st.font_features = features.empty() ? nullptr : std::make_shared<const FontFeatures>(std::move(features));
        st.no_ligatures = off;
        break;
    }
    case PropId::LetterSpacing:
        if (ascii_ieq(val, "normal")) st.letter_spacing = 0.0f;
        else st.letter_spacing = parse_px_val(val, fp, root_font, vw, vh, 0.0f);
        break;
    case PropId::WordSpacing:
        st.word_spacing = ascii_ieq(val, "normal") ? 0.0f : parse_px_val(val, fp, root_font, vw, vh, 0.0f);
        break;
    case PropId::WordBreak:
        if (ascii_ieq(val, "break-all")) st.word_break = WordBreak::BreakAll;
        else if (ascii_ieq(val, "break-word")) st.word_break = WordBreak::BreakWord;
        else st.word_break = ascii_ieq(val, "keep-all") ? WordBreak::KeepAll : WordBreak::Normal;
        break;
    case PropId::OverflowWrap:
        st.overflow_wrap = ascii_ieq(val, "anywhere") ? OverflowWrap::Anywhere : ascii_ieq(val, "break-word") ? OverflowWrap::BreakWord : OverflowWrap::Normal;
        break;
    case PropId::VerticalAlign:
        if (ascii_ieq(val, "top")) st.vertical_align = VerticalAlign::Top;
        else if (ascii_ieq(val, "middle")) st.vertical_align = VerticalAlign::Middle;
        else if (ascii_ieq(val, "bottom")) st.vertical_align = VerticalAlign::Bottom;
        else if (ascii_ieq(val, "text-top")) st.vertical_align = VerticalAlign::TextTop;
        else if (ascii_ieq(val, "text-bottom")) st.vertical_align = VerticalAlign::TextBottom;
        else if (ascii_ieq(val, "sub")) st.vertical_align = VerticalAlign::Sub;
        else if (ascii_ieq(val, "super")) st.vertical_align = VerticalAlign::Super;
        else if (ascii_ieq(val, "baseline")) st.vertical_align = VerticalAlign::Baseline;
        else if (Length l; parse_length(val, l, fp, root_font, vw, vh) && !l.is_auto() && !l.is_intrinsic()) {
            st.vertical_align = VerticalAlign::Length;
            st.vertical_align_len = l;
        }
        break;
    case PropId::TextTransform:
        if (ascii_ieq(val, "uppercase")) st.text_transform = TextTransform::Uppercase;
        else if (ascii_ieq(val, "lowercase")) st.text_transform = TextTransform::Lowercase;
        else if (ascii_ieq(val, "capitalize")) st.text_transform = TextTransform::Capitalize;
        else st.text_transform = TextTransform::None;
        break;
    case PropId::TextIndent:
        if (Length l; parse_length(val, l, fp, root_font, vw, vh) && !l.is_auto() && !l.is_intrinsic())
            st.text_indent = l.unit == Length::Unit::Percent || l.unit == Length::Unit::Calc ? l : Length::px(l.resolve(0.0f, fp, root_font, vw, vh)); // it is inherited
        break;
    case PropId::TabSize: {
        float n = 0.0f;
        Length l;
        if (parse_number(val, n)) {
            if (n >= 0.0f) { st.tab_size = n; st.tab_size_px = false; }
        } else if (parse_length(val, l, fp, root_font, vw, vh) && is_fixed_size(l) && l.unit != Length::Unit::Percent && l.value >= 0.0f) {
            st.tab_size = l.resolve(0.0f, fp, root_font, vw, vh);
            st.tab_size_px = true;
        }
        break;
    }
    case PropId::CaptionSide: st.caption_below = ascii_ieq(val, "bottom"); break;
    case PropId::TextDecoration:
    case PropId::TextDecorationLine: {
        DecorationParts parts;
        if (!split_decoration(val, parts)) return;
        st.underline = parts.words.under;
        st.line_through = parts.words.through;
        st.overline = parts.words.over;
        if (pid == PropId::TextDecorationLine) break;
        Length l;
        st.decoration_color = Color{};
        st.decoration_color_set = !parts.color.empty() && !ascii_ieq(parts.color, "currentcolor") && parse_color_or_current(parts.color, st.color, st.decoration_color);
        const bool sized = !parts.thickness.empty() && parse_length(parts.thickness, l, fp, root_font, vw, vh) && !l.is_auto();
        st.decoration_thickness = sized ? std::max(0.0f, l.resolve(fp, fp, root_font, vw, vh)) : TextLines::kAuto;
        st.decoration_style = TextLineStyle::Solid;
        line_style_of(parts.style, st.decoration_style);
        break;
    }
    case PropId::TextDecorationStyle: line_style_of(val, st.decoration_style); break;
    case PropId::TextDecorationSkipInk: st.skip_ink = !ascii_ieq(val, "none"); break;
    case PropId::TextDecorationColor: {
        CssColor c;
        const bool current = ascii_ieq(val, "currentcolor");
        if (!current && !parse_color_or_current(val, st.color, c)) return;
        st.decoration_color_set = !current;
        st.decoration_color = c;
        break;
    }
    case PropId::TextBox: parse_text_box(val, 3, st.text_box_trim, st.text_box_edge); break;
    case PropId::TextBoxTrim: {
        TextBoxEdge edge;
        parse_text_box(val, 1, st.text_box_trim, edge);
        break;
    }
    case PropId::TextBoxEdge: {
        uint8_t trim;
        parse_text_box(val, 2, trim, st.text_box_edge);
        break;
    }
    case PropId::TextDecorationThickness:
    case PropId::TextUnderlineOffset: {
        float& to = pid == PropId::TextUnderlineOffset ? st.underline_offset : st.decoration_thickness;
        Length l;
        if (ascii_ieq(val, "auto") || (ascii_ieq(val, "from-font") && pid == PropId::TextDecorationThickness)) to = TextLines::kAuto;
        else if (parse_length(val, l, fp, root_font, vw, vh) && !l.is_auto() && !l.is_intrinsic()) to = l.resolve(fp, fp, root_font, vw, vh);
        break;
    }
    case PropId::WhiteSpace:
        if (ascii_ieq(val, "normal")) st.white_space = WhiteSpace::Normal;
        else if (ascii_ieq(val, "nowrap")) st.white_space = WhiteSpace::NoWrap;
        else if (ascii_ieq(val, "pre")) st.white_space = WhiteSpace::Pre;
        else if (ascii_ieq(val, "pre-wrap")) st.white_space = WhiteSpace::PreWrap;
        else if (ascii_ieq(val, "pre-line")) st.white_space = WhiteSpace::PreLine;
        else {
            bool keep = false, keep_nl = false, wrap = true;
            for (auto tok : split_ws(val)) {
                if (ascii_ieq(tok, "preserve") || ascii_ieq(tok, "break-spaces")) keep = true;
                else if (ascii_ieq(tok, "preserve-breaks")) keep_nl = true;
                else if (ascii_ieq(tok, "nowrap")) wrap = false;
                else if (!ascii_ieq(tok, "wrap") && !ascii_ieq(tok, "collapse")) return;
            }
            st.white_space = keep ? (wrap ? WhiteSpace::PreWrap : WhiteSpace::Pre) : !wrap ? WhiteSpace::NoWrap
                           : keep_nl ? WhiteSpace::PreLine : WhiteSpace::Normal;
        }
        break;
    case PropId::TextWrapStyle: st.text_balance = ascii_ieq(val, "balance"); break;
    case PropId::TextWrap: { // the wrap mode of white-space, and the style
        st.text_balance = false;
        for (auto tok : split_ws(val)) st.text_balance |= ascii_ieq(tok, "balance");
        bool nowrap = false;
        for (auto tok : split_ws(val)) nowrap |= ascii_ieq(tok, "nowrap");
        auto& ws = st.white_space;
        if (nowrap) ws = ws == WhiteSpace::PreWrap || ws == WhiteSpace::Pre ? WhiteSpace::Pre : WhiteSpace::NoWrap;
        else if (ws == WhiteSpace::NoWrap) ws = WhiteSpace::Normal;
        else if (ws == WhiteSpace::Pre) ws = WhiteSpace::PreWrap;
        break;
    }
    case PropId::FlexDirection:
        if (ascii_ieq(val, "column")) st.flex_dir = FlexDir::Column;
        else if (ascii_ieq(val, "row-reverse")) st.flex_dir = FlexDir::RowReverse;
        else if (ascii_ieq(val, "column-reverse")) st.flex_dir = FlexDir::ColumnReverse;
        else st.flex_dir = FlexDir::Row;
        break;
    case PropId::FlexWrap:
        st.flex_wrap = ascii_ieq(val, "wrap") ? FlexWrap::Wrap : ascii_ieq(val, "wrap-reverse") ? FlexWrap::WrapReverse : FlexWrap::NoWrap;
        break;
    case PropId::FlexFlow: {
        // CSS Flexbox L1 §5.3: flex-flow shorthand resets both direction and wrap before applying tokens
        st.flex_dir = FlexDir::Row;
        st.flex_wrap = FlexWrap::NoWrap;
        for (std::string_view t : split_css_tokens(val)) {
            if (ascii_ieq(t, "row")) st.flex_dir = FlexDir::Row;
            else if (ascii_ieq(t, "column")) st.flex_dir = FlexDir::Column;
            else if (ascii_ieq(t, "row-reverse")) st.flex_dir = FlexDir::RowReverse;
            else if (ascii_ieq(t, "column-reverse")) st.flex_dir = FlexDir::ColumnReverse;
            else if (ascii_ieq(t, "wrap")) st.flex_wrap = FlexWrap::Wrap;
            else if (ascii_ieq(t, "wrap-reverse")) st.flex_wrap = FlexWrap::WrapReverse;
            else if (ascii_ieq(t, "nowrap")) st.flex_wrap = FlexWrap::NoWrap;
        }
        break;
    }
    case PropId::JustifyContent:
    case PropId::AlignContent:
    case PropId::PlaceContent:
    case PropId::AlignItems:
    case PropId::JustifyItems:
    case PropId::AlignSelf:
    case PropId::JustifySelf:
    case PropId::PlaceItems:
    case PropId::PlaceSelf: apply_alignment(pid, val, st); break;
    case PropId::Order:
        parse_integer(val, st.order);
        break;
    case PropId::Flex: {
        // none | [ <grow> <shrink>? || <basis> ], each missing part has its own default here
        float grow = 1.0f, shrink = 1.0f;
        Length basis = Length::pct(0.0f);
        if (ascii_ieq(trim_view(val), "none")) {
            grow = shrink = 0.0f;
            basis = Length::auto_len();
        } else {
            const auto toks = split_css_tokens(val);
            size_t numbers = 0, bases = 0, last_number = 0;
            for (size_t i = 0; i < toks.size(); ++i) {
                const std::string_view tok = toks[i];
                float n = 0.0f;
                const bool number = parse_number(tok, n);
                if (number && numbers < 2 && (numbers == 0 || last_number + 1 == i)) {
                    if (n < 0.0f) return;
                    (numbers++ ? shrink : grow) = n;
                    last_number = i;
                } else if (bases++ || !parse_flex_basis(tok, basis, fp, root_font, vw, vh)) {
                    return;
                }
            }
            if (toks.empty()) return;
        }
        st.flex_grow = grow;
        st.flex_shrink = shrink;
        st.flex_basis = basis;
        break;
    }
    case PropId::FlexGrow:
    case PropId::FlexShrink: {
        float f = 0.0f;
        if (parse_number(val, f) && f >= 0.0f) (pid == PropId::FlexGrow ? st.flex_grow : st.flex_shrink) = f;
        break;
    }
    case PropId::FlexBasis:
        parse_flex_basis(val, st.flex_basis, fp, root_font, vw, vh);
        break;
    case PropId::Gap:
    case PropId::RowGap:
    case PropId::ColumnGap: {
        const auto toks = split_css_tokens(val);
        const bool both = pid == PropId::Gap, row = pid == PropId::RowGap;
        Length v[2];
        bool given[2] = {};
        if (toks.size() == 0 || toks.size() > (both ? 2u : 1u)) break;
        for (size_t i = 0; i < 2; ++i) {
            const std::string_view t = toks[std::min(i, toks.size() - 1)];
            given[i] = !ascii_ieq(t, "normal");
            if (!given[i]) v[i] = Length::px(0.0f);
            else if (!parse_length(t, v[i], fp, root_font, vw, vh) || v[i].is_auto() || v[i].is_intrinsic() || v[i].unit == Length::Unit::Fr || v[i].value < 0.0f) {
                if (v[i].unit != Length::Unit::Calc) return;
            }
        }
        const auto used = [&](const Length& l) { return l.unit == Length::Unit::Percent || l.unit == Length::Unit::Calc ? l : Length::px(l.resolve(0.0f, fp, root_font, vw, vh)); };
        if (both || row) { st.row_gap = used(v[0]); st.row_gap_explicit = given[0]; }
        if (both || !row) { st.col_gap = used(v[1]); st.col_gap_explicit = given[1]; }
        break;
    }
    case PropId::ColumnCount:
        if (ascii_ieq(val, "auto")) {
            st.column_count = 0;
        } else {
            int n = 0;
            if (parse_strict_int(val, n) && n > 0) st.column_count = n;
        }
        break;
    case PropId::ColumnWidth:
        if (ascii_ieq(val, "auto")) {
            st.column_width = Length::auto_len();
        } else {
            Length l;
            if (parse_length(val, l, fp, root_font, vw, vh) && !l.is_auto() &&
                l.unit != Length::Unit::Percent && l.unit != Length::Unit::Fr && l.value >= 0.0f) {
                st.column_width = l;
            }
        }
        break;
    case PropId::Columns: {
        st.column_count = 0;
        st.column_width = Length::auto_len();
        for (auto tok : split_css_tokens(val)) {
            if (ascii_ieq(tok, "auto")) continue;
            int n = 0;
            if (parse_strict_int(tok, n) && n > 0) {
                st.column_count = n;
                continue;
            }
            Length l;
            if (parse_length(tok, l, fp, root_font, vw, vh) && !l.is_auto() &&
                l.unit != Length::Unit::Percent && l.unit != Length::Unit::Fr && l.value >= 0.0f) {
                st.column_width = l;
            }
        }
        break;
    }
    case PropId::ColumnRule: {
        LineParts line;
        if (!parse_line(val, line, fp, root_font, vw, vh, st.color)) break;
        st.column_rule_width = line.width;
        st.column_rule_style = line.style;
        st.column_rule_color = line.color;
        st.column_rule_color_set = line.has_color;
        break;
    }
    case PropId::ColumnRuleWidth: parse_line_width(val, st.column_rule_width, fp, root_font, vw, vh); break;
    case PropId::ColumnRuleStyle: parse_line_style(val, st.column_rule_style); break;
    case PropId::ColumnRuleColor:
        if (ascii_ieq(val, "currentcolor")) {
            st.column_rule_color = Color::clear();
            st.column_rule_color_set = false;
        } else {
            CssColor c;
            if (parse_color_or_current(val, st.color, c)) {
                st.column_rule_color = c;
                st.column_rule_color_set = true;
            }
        }
        break;
    case PropId::ColumnSpan:
        if (ascii_ieq(val, "all")) st.column_span_all = true;
        else if (ascii_ieq(val, "none")) st.column_span_all = false;
        break;
    case PropId::FieldSizing: st.field_by_content = ascii_ieq(val, "content"); break;
    case PropId::EmptyCells: st.hide_empty_cells = ascii_ieq(val, "hide"); break;
    case PropId::Resize: {
        const auto* name = std::find_if(std::begin(kResizeNames), std::end(kResizeNames), [&](std::string_view n) { return ascii_ieq(n, val); });
        if (name != std::end(kResizeNames)) st.resize = static_cast<ComputedStyle::Resize>(name - std::begin(kResizeNames));
        break;
    }
    case PropId::ScrollbarGutter: {
        using Gutter = ComputedStyle::ScrollbarGutter;
        const auto words = split_css_tokens(val);
        if (words.size() == 1 && !ascii_ieq(val, "auto") && !ascii_ieq(val, "stable")) break;
        st.scrollbar_gutter = words.size() > 1 ? Gutter::BothEdges : ascii_ieq(val, "auto") ? Gutter::Auto : Gutter::Stable;
        break;
    }
    case PropId::ScrollbarColor: {
        const SmallTokens<8> toks = split_css_tokens(val);
        ScrollbarColors c;
        if (toks.size() == 1 && ascii_ieq(toks[0], "auto")) st.scrollbar_colors = nullptr;
        else if (toks.size() == 2 && parse_color_or_current(toks[0], st.color, c.thumb) && parse_color_or_current(toks[1], st.color, c.track))
            st.scrollbar_colors = std::make_shared<const ScrollbarColors>(c);
        break;
    }
    case PropId::ScrollbarWidth:
        st.scrollbar_width = ascii_ieq(val, "none") ? ScrollbarWidth::None : ascii_ieq(val, "thin") ? ScrollbarWidth::Thin : ScrollbarWidth::Auto;
        break;
    case PropId::ScrollBehavior: {
        ScrollStyle s = st.scroll ? *st.scroll : ScrollStyle{};
        s.smooth = ascii_ieq(val, "smooth");
        st.scroll = std::make_shared<const ScrollStyle>(std::move(s));
        break;
    }
    case PropId::ScrollTimeline: case PropId::ScrollTimelineName: case PropId::ScrollTimelineAxis: case PropId::TimelineScope:
    case PropId::ViewTimeline: case PropId::ViewTimelineName: case PropId::ViewTimelineAxis: case PropId::ViewTimelineInset: {
        ScrollStyle s = st.scroll ? *st.scroll : ScrollStyle{};
        if (parse_named_timelines(s.timelines, pid, val)) st.scroll = std::make_shared<const ScrollStyle>(std::move(s));
        break;
    }
    case PropId::ScrollSnapType: case PropId::ScrollSnapAlign: case PropId::ScrollSnapStop:
    case PropId::OverscrollBehavior: case PropId::OverscrollBehaviorX: case PropId::OverscrollBehaviorY: set_scroll_words(st, pid, val); break;
    case PropId::ScrollPadding: case PropId::ScrollPaddingTop: case PropId::ScrollPaddingRight: case PropId::ScrollPaddingBottom:
    case PropId::ScrollPaddingLeft: case PropId::ScrollPaddingBlock: case PropId::ScrollPaddingInline:
    case PropId::ScrollMargin: case PropId::ScrollMarginTop: case PropId::ScrollMarginRight: case PropId::ScrollMarginBottom:
    case PropId::ScrollMarginLeft: case PropId::ScrollMarginBlock: case PropId::ScrollMarginInline:
        if (Edges e; parse_scroll_edges(pid, val, e, fp, root_font, vw, vh)) set_scroll_edges(st, pid, e);
        break;
    case PropId::BreakInside:
        if (ascii_ieq(val, "avoid") || ascii_ieq(val, "avoid-column") || ascii_ieq(val, "avoid-page")) {
            st.break_inside_avoid = true;
        } else if (ascii_ieq(val, "auto")) {
            st.break_inside_avoid = false;
        }
        break;
    case PropId::GridTemplateColumns: {
        auto toks = split_css_tokens(val);
        if (ascii_ieq(val, "none")) {
            apply_css_wide_keyword(st, parent, pid, CssWideKw::Initial);
        } else if (!toks.empty() && ascii_ieq(toks[0], "subgrid")) {
            GridStyle& g = st.grid.edit();
            g.subgrid_cols = true;
            g.cols.clear();
            g.col_lines = subgrid_line_names(toks);
            g.cols_repeat = {};
        } else {
            std::vector<GridTrack> tracks;
            GridLineNameList lines;
            GridAutoRepeat repeat;
            if (parse_grid_tracks(val, fp, root_font, vw, vh, budget, tracks, &lines, &repeat)) {
                GridStyle& g = st.grid.edit();
                g.subgrid_cols = false;
                g.cols = std::move(tracks);
                g.col_lines = std::move(lines);
                g.cols_repeat = std::move(repeat);
            }
        }
        break;
    }
    case PropId::GridTemplateRows: {
        auto toks = split_css_tokens(val);
        if (ascii_ieq(val, "none")) {
            apply_css_wide_keyword(st, parent, pid, CssWideKw::Initial);
        } else if (!toks.empty() && ascii_ieq(toks[0], "subgrid")) {
            GridStyle& g = st.grid.edit();
            g.subgrid_rows = true;
            g.rows.clear();
            g.row_lines = subgrid_line_names(toks);
            g.rows_repeat = {};
        } else {
            std::vector<GridTrack> tracks;
            GridLineNameList lines;
            GridAutoRepeat repeat;
            if (parse_grid_tracks(val, fp, root_font, vw, vh, budget, tracks, &lines, &repeat)) {
                GridStyle& g = st.grid.edit();
                g.subgrid_rows = false;
                g.rows = std::move(tracks);
                g.row_lines = std::move(lines);
                g.rows_repeat = std::move(repeat);
            }
        }
        break;
    }
    case PropId::GridTemplateAreas: parse_grid_areas(val, st.grid.edit().areas); break;
    case PropId::Grid:
    case PropId::GridTemplate: {
        auto set = [&](PropId id, std::string_view v) { apply_decl(st, parent, id, v, parent_font, root_font, vw, vh, nullptr, budget); };
        std::vector<std::string_view> toks;
        for (size_t i = 0, n = val.size(); i < n;) {
            const size_t start = i;
            const char c = val[i++];
            if (is_ascii_space(c)) continue;
            if (c == '"' || c == '\'' || c == '[') {
                while (i < n && val[i] != (c == '[' ? ']' : c)) ++i;
                i = std::min(n, i + 1);
            } else if (c != '/') {
                int depth = c == '(';
                for (; i < n && (depth || (!is_ascii_space(val[i]) && val[i] != '/' && val[i] != '[' && val[i] != '"' && val[i] != '\'')); ++i)
                    depth += val[i] == '(' ? 1 : val[i] == ')' ? -1 : 0;
            }
            toks.push_back(val.substr(start, i - start));
        }
        std::string part[2], areas; // before and after the slash
        int side = 0, flow = -1;
        bool auto_size = false; // the size of the row before is still open
        for (auto tok : toks) {
            if (tok == "/") { side = 1; continue; }
            if (tok.front() == '"' || tok.front() == '\'') {
                if (auto_size) part[0] += "auto ";
                areas.append(tok).append(" ");
                auto_size = true;
            } else if (pid == PropId::Grid && (ascii_ieq(tok, "auto-flow") || ascii_ieq(tok, "dense"))) {
                flow = side;
            } else {
                if (auto_size && side == 0 && tok.front() == '[') part[0] += "auto ";
                if (side == 0) auto_size = false;
                part[side].append(tok).append(" ");
            }
        }
        if (auto_size) part[0] += "auto";
        if (side == 0 && areas.empty() && !ascii_ieq(val, "none")) break;
        if (GridAreas named; !areas.empty() && !parse_grid_areas(areas, named)) break;
        for (PropId id : {PropId::GridTemplateRows, PropId::GridTemplateColumns, PropId::GridTemplateAreas}) apply_css_wide_keyword(st, parent, id, CssWideKw::Initial);
        if (pid == PropId::Grid)
            for (PropId id : {PropId::GridAutoFlow, PropId::GridAutoColumns, PropId::GridAutoRows}) apply_css_wide_keyword(st, parent, id, CssWideKw::Initial);
        if (flow == 1) set(PropId::GridAutoFlow, "column");
        set(flow == 0 ? PropId::GridAutoRows : PropId::GridTemplateRows, part[0]);
        set(flow == 1 ? PropId::GridAutoColumns : PropId::GridTemplateColumns, part[1]);
        set(PropId::GridTemplateAreas, areas);
        break;
    }
    case PropId::GridAutoRows: {
        std::vector<GridTrack> tracks;
        if (parse_grid_tracks(val, fp, root_font, vw, vh, budget, tracks) && !tracks.empty()) st.grid.edit().auto_rows = std::move(tracks);
        break;
    }
    case PropId::GridAutoFlow:
        st.grid.edit().auto_flow_col = ascii_icontains(val, "column");
        st.grid.edit().auto_flow_dense = ascii_icontains(val, "dense");
        break;
    case PropId::GridAutoColumns: {
        std::vector<GridTrack> tracks;
        if (parse_grid_tracks(val, fp, root_font, vw, vh, budget, tracks) && !tracks.empty()) st.grid.edit().auto_cols = std::move(tracks);
        break;
    }
    case PropId::GridColumn:
        if (parse_grid_pair(val, st.grid.edit().col_start, st.grid.edit().col_end)) st.grid.edit().area_name.clear();
        break;
    case PropId::GridColumnStart: {
        GridLine gl;
        if (parse_single_grid_line(val, gl)) {
            st.grid.edit().col_start = std::move(gl);
            st.grid.edit().area_name.clear();
        }
        break;
    }
    case PropId::GridColumnEnd: {
        GridLine gl;
        if (parse_single_grid_line(val, gl)) {
            st.grid.edit().col_end = std::move(gl);
            st.grid.edit().area_name.clear();
        }
        break;
    }
    case PropId::GridRow:
        if (parse_grid_pair(val, st.grid.edit().row_start, st.grid.edit().row_end)) st.grid.edit().area_name.clear();
        break;
    case PropId::GridRowStart: {
        GridLine gl;
        if (parse_single_grid_line(val, gl)) {
            st.grid.edit().row_start = std::move(gl);
            st.grid.edit().area_name.clear();
        }
        break;
    }
    case PropId::GridRowEnd: {
        GridLine gl;
        if (parse_single_grid_line(val, gl)) {
            st.grid.edit().row_end = std::move(gl);
            st.grid.edit().area_name.clear();
        }
        break;
    }
    case PropId::GridArea: {
        // CSS Grid L1 §8.4: grid-area: <row-start> [ / <col-start> [ / <row-end> [ / <col-end> ] ] ]
        std::vector<std::string_view> parts;
        size_t s = 0;
        while (s <= val.size()) {
            size_t sl = val.find('/', s);
            if (sl == std::string_view::npos) { parts.push_back(trim_view(val.substr(s))); break; }
            parts.push_back(trim_view(val.substr(s, sl - s)));
            s = sl + 1;
        }
        if (parts.empty() || parts.size() > 4) break;
        GridLine parsed[4];
        bool ok = true;
        for (size_t k = 0; k < parts.size(); ++k) {
            if (!parse_single_grid_line(parts[k], parsed[k])) { ok = false; break; }
        }
        if (!ok) break;
        GridStyle& g = st.grid.edit();
        g.row_start = parsed[0];
        g.col_start = (parts.size() >= 2) ? parsed[1] : (is_bare_grid_ident(g.row_start) ? g.row_start : GridLine{});
        g.row_end   = (parts.size() >= 3) ? parsed[2] : (is_bare_grid_ident(g.row_start) ? g.row_start : GridLine{});
        g.col_end   = (parts.size() >= 4) ? parsed[3] : (is_bare_grid_ident(g.col_start) ? g.col_start : GridLine{});
        g.area_name = (parts.size() == 1 && is_bare_grid_ident(g.row_start)) ? g.row_start.name : std::string{};
        break;
    }
    case PropId::Unknown:
    case PropId::All:
    case PropId::Custom:
    case PropId::SvgStyle:
        break;
    }
}

struct MatchedDecl {
    const Declaration* decl;
    uint8_t origin; // 0=UA, 1=author, 2=inline
    uint32_t layer_rank; // 0 for presentation attributes, then the declared cascade layers, UINT32_MAX for unlayered
    uint32_t specificity;
    uint32_t scope_prox; // @scope root hops (0 = root itself, UINT32_MAX = unscoped)
    uint32_t sheet_idx;
    uint32_t order;
    uint32_t decl_idx;   // monotonic insertion index for allocation-free std::sort tiebreaking
    uint32_t context = kOwnTree; // the tree of the rule: outer ones have larger numbers

    static constexpr uint32_t kOwnTree = 1u << 16;

    bool is_attribute() const { return origin == 1 && layer_rank == 0; }
};

// SVG 2 6.6: attributes of SVG elements that are declarations
bool is_presentation_attribute(std::string_view name) {
    static constexpr std::string_view kNames[] = {
        "alignment-baseline", "baseline-shift", "clip-path", "clip-rule", "color", "color-interpolation", "color-interpolation-filters", "cursor",
        "direction", "display", "dominant-baseline", "fill", "fill-opacity", "fill-rule", "filter", "flood-color", "flood-opacity", "font-family",
        "font-size", "font-size-adjust", "font-stretch", "font-style", "font-variant", "font-weight", "image-rendering", "letter-spacing",
        "lighting-color", "marker-end", "marker-mid", "marker-start", "mask", "mask-type", "opacity", "overflow", "paint-order", "pointer-events",
        "shape-rendering", "stop-color", "stop-opacity", "stroke", "stroke-dasharray", "stroke-dashoffset", "stroke-linecap", "stroke-linejoin",
        "stroke-miterlimit", "stroke-opacity", "stroke-width", "text-anchor", "text-decoration", "text-overflow", "text-rendering", "transform-origin",
        "vector-effect", "visibility", "white-space", "word-spacing", "writing-mode"};
    static_assert(std::is_sorted(std::begin(kNames), std::end(kNames)));
    return std::binary_search(std::begin(kNames), std::end(kNames), name);
}

// CSS Cascade 5 7.3: takes out what `all`, `revert` and `revert-layer` undo. `decls` is in cascade order.
// Returns the keyword of the last `all` that leaves nothing of the origins before it, or nothing
std::string_view undo_reverted(std::vector<MatchedDecl>& decls) {
    std::string_view reset;
    std::vector<const MatchedDecl*> undone_by; // none: no such keyword so far
    for (size_t k = 0; k < decls.size(); ++k) {
        const MatchedDecl& by = decls[k];
        const std::string_view v = trim_view(by.decl->value);
        const bool all = by.decl->prop_id == PropId::All;
        const bool layer = ascii_ieq(v, "revert-layer"), origin = ascii_ieq(v, "revert");
        if (!all && !layer && !origin) continue;
        const bool wide = ascii_ieq(v, "unset") || ascii_ieq(v, "initial") || ascii_ieq(v, "inherit");
        if (all && !wide && !layer && !origin) continue;
        if (undone_by.empty()) undone_by.resize(decls.size());
        const uint8_t from = std::min<uint8_t>(by.origin, 1); // styles of the element are of the author
        undone_by[k] = &by;
        for (size_t i = 0; i < k; ++i) {
            const MatchedDecl& m = decls[i];
            if (all ? m.decl->prop_id == PropId::Custom || m.decl->prop_id == PropId::Direction || m.decl->prop_id == PropId::All
                    : m.decl->prop_id != by.decl->prop_id || m.decl->property != by.decl->property) continue;
            const bool same_layer = m.origin == by.origin && m.context == by.context && m.layer_rank == by.layer_rank;
            if (wide || (origin && (by.origin == 0 || m.origin >= from)) || (layer && same_layer)) {
                undone_by[i] = &by;
            } else if (const MatchedDecl* was = undone_by[i]; was && was->decl != m.decl && (origin || (was->origin == by.origin && was->context == by.context && was->layer_rank == by.layer_rank))) {
                undone_by[i] = nullptr; // what hid it is gone, too
            }
        }
        if (all && (wide || origin)) reset = v;
    }
    if (undone_by.empty()) return reset;
    size_t n = 0;
    for (size_t i = 0; i < decls.size(); ++i)
        if (!undone_by[i]) decls[n++] = decls[i];
    decls.resize(n);
    return reset;
}

// Once the font and the color of the element are known: the values of registered properties as its children inherit them
void compute_registered(ComputedStyle& st, const std::vector<MatchedDecl>& decls, const RegisteredPropMap& reg_props, float root_font, float vw, float vh) {
    const LengthScale unzoomed(1.0f); // what uses them scales
    if (reg_props.empty()) return;
    for (const auto& m : decls) {
        if (!m.decl->property.starts_with("--")) continue;
        const auto it = reg_props.find(m.decl->property);
        const std::string* now = it != reg_props.end() && st.custom_props ? st.custom_props->lookup(it->first) : nullptr;
        if (!now) continue;
        if (std::string text = computed_by_syntax(it->second.syntax, *now, st.color, st.font_size / st.zoom, root_font, vw, vh); text != *now) set_custom_prop(st, it->first, text);
    }
}

// Custom properties by those inherited and the declarations: most elements of a page share both with many others,
// as frameworks declare all theirs for every element
struct CustomPropMemo {
    struct Made {
        std::shared_ptr<const CustomPropMap> from, to;
        std::vector<const Declaration*> decls;
    };
    std::unordered_multimap<size_t, Made> made;
    std::vector<const Declaration*> decls; // of the element at hand
};

// Computes the custom properties of one element from its declarations in cascade order (CSS Variables L1 §2.2-2.3).
// Values are stored with every var() substituted, so descendants inherit what the declaring element saw.
// Properties in a dependency cycle and failed substitutions are invalid at computed-value time.
void compute_custom_props(ComputedStyle& st, const ComputedStyle* parent, const std::vector<MatchedDecl>& decls,
                          const RegisteredPropMap& reg_props, float root_font, float vw, float vh,
                          ExpansionBudget& budget, const Document::CustomValues* animated) {
    struct Winner {
        std::string_view name, value;
        uint32_t index = 0, low = 0; // Tarjan visit order; index 0 = not visited
        bool on_stack = false, self_edge = false, has_var = false;
    };
    std::vector<Winner> props;
    std::unordered_map<std::string_view, uint32_t> by_name;
    bool any_var = false;
    const auto declare = [&](std::string_view name, std::string_view value) {
        auto [it, fresh] = by_name.emplace(name, static_cast<uint32_t>(props.size()));
        if (fresh) props.emplace_back();
        props[it->second].name = name;
        props[it->second].value = trim_view(value);
    };
    for (const bool ua_pass : {true, false})
        for (const auto& m : decls)
            if (m.decl->prop_id == PropId::Custom && (!m.decl->important && m.origin == 0) == ua_pass) declare(m.decl->property, m.decl->value);
    if (animated) for (const auto& [name, value] : *animated) declare(name, value);
    if (props.empty()) return;
    for (auto& w : props) any_var |= (w.has_var = contains_var(w.value));

    auto store = [&](const Winner& w, std::string_view value) {
        const std::string* cur = st.custom_props ? st.custom_props->lookup(w.name) : nullptr;
        if (cur && *cur == value) return true; // shared with the parent
        if (value.size() > w.value.size() && !budget.take(value.size() - w.value.size())) return false;
        set_custom_prop(st, w.name, value);
        return true;
    };
    auto resolve = [&](const Winner& w, bool cyclic) {
        const PropertyRule* reg = nullptr;
        if (auto it = reg_props.find(w.name); it != reg_props.end()) reg = &it->second;
        auto set_initial = [&] {
            if (reg && !reg->initial_value.empty()) set_custom_prop(st, w.name, reg->initial_value);
            else erase_custom_prop(st, w.name);
        };
        if (ascii_ieq(w.value, "initial")) return set_initial();
        if (ascii_ieq(w.value, "unset") || ascii_ieq(w.value, "revert") || ascii_ieq(w.value, "revert-layer")) return;
        if (ascii_ieq(w.value, "inherit")) {
            if (!reg || reg->inherits) return;
            const std::string* pv = parent && parent->custom_props ? parent->custom_props->lookup(w.name) : nullptr;
            if (pv) set_custom_prop(st, w.name, *pv);
            else set_initial();
            return;
        }
        std::string buf;
        std::string_view value = w.value;
        bool ok = !cyclic;
        if (ok && w.has_var) {
            ok = substitute_vars(w.value, st.custom_props.get(), buf);
            value = trim_view(buf);
        }
        if (ok && reg) ok = validate_property_syntax(reg->syntax, value, st.color, st.font_size, root_font, vw, vh);
        if (ok) ok = store(w, value);
        // Invalid values compute to `unset` when registered with a syntax, else to the guaranteed-invalid value
        if (!ok && (!reg || trim_view(reg->syntax) == "*")) set_initial();
    };

    if (!any_var) {
        for (const auto& w : props) resolve(w, false);
        return;
    }

    // Dependency edges in compressed rows; references to anything not declared here read the inherited value.
    std::vector<uint32_t> edges, row(props.size() + 1, 0);
    for (uint32_t v = 0; v < props.size(); ++v) {
        Winner& w = props[v];
        size_t pos = w.has_var ? 0 : std::string_view::npos;
        while (pos != std::string_view::npos && (pos = find_var_open(w.value, pos)) != std::string_view::npos) {
            const size_t end = std::min(w.value.find_first_of(",)", pos), w.value.size());
            if (auto it = by_name.find(trim_view(w.value.substr(pos, end - pos))); it != by_name.end()) {
                edges.push_back(it->second);
                w.self_edge |= it->second == v;
            }
        }
        row[v + 1] = static_cast<uint32_t>(edges.size());
    }

    // Tarjan emits each strongly connected component after everything it depends on.
    std::vector<uint32_t> scc_stack;
    std::vector<std::pair<uint32_t, uint32_t>> calls; // node, next edge
    uint32_t counter = 0;
    auto enter = [&](uint32_t v) {
        props[v].index = props[v].low = ++counter;
        props[v].on_stack = true;
        scc_stack.push_back(v);
        calls.emplace_back(v, row[v]);
    };
    for (uint32_t start = 0; start < props.size(); ++start) {
        if (props[start].index != 0) continue;
        enter(start);
        while (!calls.empty()) {
            const uint32_t v = calls.back().first;
            if (calls.back().second < row[v + 1]) {
                const uint32_t to = edges[calls.back().second++];
                if (props[to].index == 0) enter(to);
                else if (props[to].on_stack) props[v].low = std::min(props[v].low, props[to].index);
                continue;
            }
            calls.pop_back();
            if (!calls.empty()) {
                Winner& up = props[calls.back().first];
                up.low = std::min(up.low, props[v].low);
            }
            if (props[v].low != props[v].index) continue;
            const bool cyclic = scc_stack.back() != v || props[v].self_edge;
            uint32_t member;
            do {
                member = scc_stack.back();
                scc_stack.pop_back();
                props[member].on_stack = false;
                resolve(props[member], cyclic);
            } while (member != v);
        }
    }
}

void resolve_custom_props(ComputedStyle& st, const ComputedStyle* parent, const std::vector<MatchedDecl>& decls,
                          const RegisteredPropMap& reg_props, float root_font, float vw, float vh,
                          ExpansionBudget& budget, CustomPropMemo& memo, const Document::CustomValues* animated = nullptr) {
    memo.decls.clear();
    bool keeps = !animated;
    size_t hash = std::hash<const void*>{}(st.custom_props.get());
    for (const MatchedDecl& m : decls) {
        if (m.decl->prop_id != PropId::Custom) continue;
        memo.decls.push_back(m.decl);
        // Style attributes live as long as their element is at hand, and `from` has nothing that does not inherit
        keeps &= m.origin != 2 && !(ascii_ieq(trim_view(m.decl->value), "inherit") && reg_props.count(m.decl->property));
        hash = (hash ^ std::hash<const void*>{}(m.decl)) * 1099511628211ull;
    }
    if (memo.decls.empty() && !animated) return;
    if (!keeps) return compute_custom_props(st, parent, decls, reg_props, root_font, vw, vh, budget, animated);
    const std::shared_ptr<const CustomPropMap> from = st.custom_props;
    const auto [first, last] = memo.made.equal_range(hash);
    for (auto it = first; it != last; ++it)
        if (it->second.from == from && it->second.decls == memo.decls) return void(st.custom_props = it->second.to);
    compute_custom_props(st, parent, decls, reg_props, root_font, vw, vh, budget, nullptr);
    memo.made.emplace(hash, CustomPropMemo::Made{from, st.custom_props, memo.decls});
}

using HostSheetsMap = std::unordered_map<const Node*, std::vector<const Stylesheet*>>;
using SheetLayerRanks = std::vector<std::vector<uint32_t>>;

struct SlotProjection {
    const Node* slot_node = nullptr;
    const Node* shadow_host = nullptr;
};

std::string disambiguate_anon_layer(const std::string& name, size_t sheet_idx) {
    if (name.find("#anon") == std::string::npos) return name;
    std::string out;
    out.reserve(name.size() + 8);
    size_t pos = 0;
    while (pos < name.size()) {
        size_t hit = name.find("#anon", pos);
        if (hit == std::string::npos) {
            out.append(name, pos, std::string::npos);
            break;
        }
        out.append(name, pos, hit - pos);
        out += "#s" + std::to_string(sheet_idx) + "_anon";
        pos = hit + 5;
    }
    return out;
}

void merge_layer_name(std::vector<std::string>& merged, const std::string& full_name) {
    if (full_name.empty()) return;
    if (std::find(merged.begin(), merged.end(), full_name) != merged.end()) return;
    size_t dot = full_name.rfind('.');
    if (dot != std::string::npos) {
        std::string parent = full_name.substr(0, dot);
        merge_layer_name(merged, parent);
        auto it = std::find(merged.begin(), merged.end(), parent);
        if (it != merged.end()) {
            merged.insert(it, full_name);
            return;
        }
    }
    merged.push_back(full_name);
}

SheetLayerRanks build_layer_ranks(const std::vector<const Stylesheet*>& sheets, size_t first_author = 1) {
    std::vector<std::string> merged;
    for (size_t s_idx = first_author; s_idx < sheets.size(); ++s_idx) {
        for (const auto& lname : sheets[s_idx]->layer_order) {
            merge_layer_name(merged, disambiguate_anon_layer(lname, s_idx));
        }
    }
    std::unordered_map<std::string, uint32_t> rank_map;
    rank_map.reserve(merged.size());
    for (size_t i = 0; i < merged.size(); ++i)
        rank_map.emplace(merged[i], static_cast<uint32_t>(i));

    SheetLayerRanks out(sheets.size());
    for (size_t s_idx = 0; s_idx < sheets.size(); ++s_idx) {
        const auto& rules = sheets[s_idx]->rules;
        out[s_idx].assign(rules.size(), UINT32_MAX);
        if (s_idx < first_author || rank_map.empty()) continue;
        for (size_t r_idx = 0; r_idx < rules.size(); ++r_idx) {
            if (rules[r_idx].layer.empty()) continue;
            auto it = rank_map.find(disambiguate_anon_layer(rules[r_idx].layer, s_idx));
            if (it != rank_map.end()) out[s_idx][r_idx] = it->second;
        }
    }
    return out;
}

// Only for the start of a restyle, as it may drop sheets
ShadowSheetStore& shadow_sheet_store(const Document& doc, const MediaEnv& env) {
    constexpr size_t kMaxSheets = 4096; // kept though their trees may be gone
    std::shared_ptr<ShadowSheetStore>& store = doc.shadow_sheet_store;
    if (!store) store = std::make_shared<ShadowSheetStore>();
    const MediaEnv& was = store->env;
    const bool same = was.vw == env.vw && was.vh == env.vh && was.dpr == env.dpr && was.coarse_pointer == env.coarse_pointer && was.frame == env.frame;
    if (!same || store->sheets.size() > kMaxSheets) store->sheets.clear();
    store->env = env;
    return *store;
}

void collect_shadow_styles(const Node* host, ShadowSheetStore& cache, const MediaEnv& env,
                           std::vector<const Stylesheet*>& out_sheets, SelectorDeps* deps) {
    if (!host) return;
    auto add_css = [&](const std::string& css) {
        if (css.empty()) return;
        std::shared_ptr<const Stylesheet>& sheet = cache.sheets[css];
        if (!sheet) sheet = std::make_shared<const Stylesheet>(parse_css(css, env));
        if (deps) deps->add_shadow_sheet(*sheet);
        out_sheets.push_back(sheet.get());
    };
    const Node* sroot = host->shadow_root.get();
    walk_nodes(sroot, false, [&](const Node* n) {
        if (n == sroot) return true;
        if (!n->is_element()) return false;
        if (const auto it = cache.loaded.find(n->id); it != cache.loaded.end()) {
            for (const auto& sheet : it->second.sheets) {
                if (deps) deps->add_shadow_sheet(*sheet);
                out_sheets.push_back(sheet.get());
            }
        } else if (is_css_style(*n) && (!n->has_attr("media") || eval_media_query(n->attr("media"), env))) {
            add_css(n->style_text());
        }
        return n->tag != "template" && n->tag != "style";
    });
    for (const auto& sheet : host->adopted_sheets) add_css(sheet->text());
}

struct RuleEntry {
    SelectorKeys ancestor_keys;
    uint64_t subject_bloom;
    uint32_t sheet_idx;
    uint32_t rule_idx;
    uint32_t sel_idx;
    uint32_t specificity;
    PseudoElement pe;
    bool has_scope_pseudo;
};

struct RuleHit {
    uint32_t sheet_idx;
    uint32_t rule_idx;
    uint32_t specificity;
    uint32_t scope_prox;
};

using RuleBucketMap = std::unordered_map<std::string, std::vector<RuleEntry>, StringViewHash, StringViewEq>;

struct RuleIndex {
    RuleBucketMap by_id;
    RuleBucketMap by_class;
    RuleBucketMap by_tag;
    RuleBucketMap by_attr;
    uint64_t by_attr_bloom = 0; // 64-bit fast-reject mask for attribute names present in by_attr
    std::vector<RuleEntry> universal_elem;   // pe == PseudoElement::None
    std::vector<RuleEntry> universal_pseudo; // pe != PseudoElement::None
    std::vector<RuleEntry> transition;       // PseudoElement::ViewTransition
    std::vector<RuleEntry> parts;            // ::part()
    bool has_nth_of_type = false;
    bool has_counters = false;
};

struct SheetSig {
    uint64_t sheet_id = 0;
    const StyleRule* rules_ptr = nullptr;
    size_t rules_size = 0;
    size_t props_size = 0;
    size_t layers_size = 0;
    bool operator==(const SheetSig& o) const {
        return sheet_id == o.sheet_id && rules_ptr == o.rules_ptr &&
               rules_size == o.rules_size && props_size == o.props_size &&
               layers_size == o.layers_size;
    }
};

struct ShadowCompiled {
    std::vector<const Stylesheet*> key_sheets;
    SheetLayerRanks ranks;
    RuleIndex index;
};

// Entries are heap-allocated: walk frames keep pointers into them while the cache grows.
using ShadowRuleCache = std::unordered_map<uint64_t, std::vector<std::unique_ptr<ShadowCompiled>>>;

// The pseudo-elements with a style of their own
constexpr size_t pseudo_index(PseudoElement pe) { return static_cast<size_t>(pe) - static_cast<size_t>(PseudoElement::Before); }
constexpr size_t part_of(PseudoElement pe) { // kElement for those that do not move
    switch (pe) {
    case PseudoElement::Marker: return kMarker;
    case PseudoElement::Before: return kBefore;
    case PseudoElement::Backdrop: return kBackdrop;
    case PseudoElement::FileButton: return kFileButton;
    case PseudoElement::Placeholder: return kPlaceholder;
    case PseudoElement::After: return kAfter;
    default: return kElement;
    }
}
constexpr size_t kStyledPseudos = pseudo_index(PseudoElement::Scrollbar) + 1;
constexpr bool is_styled_pseudo(PseudoElement pe) { return pe != PseudoElement::None && pseudo_index(pe) < kStyledPseudos; }

struct StyleScratch {
    std::vector<RuleHit> hits_none;
    std::vector<RuleHit> hits_pseudo[kStyledPseudos];
    std::vector<MatchedDecl> matched;
    std::vector<MatchedDecl> matched_pseudo[kStyledPseudos];
};

// Bucket each selector by its rightmost SimpleSelector (#id > .class > tag > :root > :is/:where > [attr] > universal)
// to turn O(N*R) rule matching into O(N*k) while preserving exact CSS Cascade L5 semantics.
RuleIndex build_rule_index(const std::vector<const Stylesheet*>& sheets) {
    RuleIndex idx;
    auto push_unique_bucket = [](std::vector<RuleEntry>& vec, const RuleEntry& e) {
        if (!vec.empty()) {
            const auto& b = vec.back();
            if (b.sheet_idx == e.sheet_idx && b.rule_idx == e.rule_idx && b.sel_idx == e.sel_idx)
                return;
        }
        vec.push_back(e);
    };
    auto has_root_pseudo = [](const SimpleSelector& ss) -> bool {
        if (ss.parsed_pseudos.size() == ss.pseudos.size()) {
            for (const auto& pp : ss.parsed_pseudos)
                if (pp.kind == ParsedPseudo::Kind::Root) return true;
            return false;
        }
        for (const auto& p : ss.pseudos)
            if (p == "root") return true;
        return false;
    };
    auto try_unpack_is_where = [&](const SimpleSelector& ss, const RuleEntry& e) -> bool {
        for (size_t pi = 0; pi < ss.pseudos.size(); ++pi) {
            const bool is_iw = (pi < ss.parsed_pseudos.size())
                ? (ss.parsed_pseudos[pi].kind == ParsedPseudo::Kind::IsOrWhere)
                : (ss.pseudos[pi].rfind("is(", 0) == 0 || ss.pseudos[pi].rfind("where(", 0) == 0);
            if (!is_iw || pi >= ss.pseudo_selectors.size() || !ss.pseudo_selectors[pi]) continue;
            const auto& inner = *ss.pseudo_selectors[pi];
            if (inner.empty()) continue;
            bool all_bucketable = true;
            for (const auto& isel : inner) {
                if (isel.parts.empty()) { all_bucketable = false; break; }
                const SimpleSelector& ib = isel.parts.back();
                if (ib.host_only) continue; // the host itself is matched separately
                if (ib.has_nth_of_type) idx.has_nth_of_type = true;
                if (!ib.id.empty() || !ib.classes.empty() || (!ib.tag.empty() && ib.tag != "*") ||
                    has_root_pseudo(ib) || !ib.attrs.empty()) {
                    continue;
                }
                all_bucketable = false;
                break;
            }
            if (!all_bucketable) continue;
            for (const auto& isel : inner) {
                const SimpleSelector& ib = isel.parts.back();
                if (ib.host_only) continue;
                if (!ib.id.empty()) {
                    push_unique_bucket(idx.by_id[ib.id], e);
                } else if (!ib.classes.empty()) {
                    const std::string* best_cls = &ib.classes[0];
                    for (size_t ci = 1; ci < ib.classes.size(); ++ci) {
                        if (ib.classes[ci].size() > best_cls->size()) best_cls = &ib.classes[ci];
                    }
                    push_unique_bucket(idx.by_class[*best_cls], e);
                } else if (!ib.tag.empty() && ib.tag != "*") {
                    push_unique_bucket(idx.by_tag[ib.tag], e);
                } else if (has_root_pseudo(ib)) {
                    push_unique_bucket(idx.by_tag["html"], e);
                } else if (!ib.attrs.empty()) {
                    const std::string& an = ib.attrs[0].name;
                    idx.by_attr_bloom |= selector_bloom_bits('a', an);
                    push_unique_bucket(idx.by_attr[an], e);
                }
            }
            return true;
        }
        return false;
    };

    for (size_t s_idx = 0; s_idx < sheets.size(); ++s_idx) {
        const auto& rules = sheets[s_idx]->rules;
        for (size_t r_idx = 0; r_idx < rules.size(); ++r_idx) {
            const auto& rule = rules[r_idx];
            if (!idx.has_counters) {
                for (const auto& d : rule.declarations) {
                    if (d.prop_id == PropId::CounterReset || d.prop_id == PropId::CounterIncrement || d.prop_id == PropId::CounterSet) {
                        idx.has_counters = true;
                        break;
                    }
                }
            }
            for (size_t sel_idx = 0; sel_idx < rule.selectors.size(); ++sel_idx) {
                const auto& sel = rule.selectors[sel_idx];
                if (sel.parts.empty()) continue;
                const SimpleSelector& back = sel.parts.back();
                const PseudoElement pe = back.pseudo_element;
                if (pe != PseudoElement::None && pe != PseudoElement::ViewTransition && !is_styled_pseudo(pe))
                    continue;
                // :host / :host(...) on the rightmost compound only matches the shadow host itself
                // (handled separately in the own_shadow_sheets loop), never light/shadow descendants.
                if (back.host_only) continue;
                if (back.has_nth_of_type) idx.has_nth_of_type = true;

                const RuleEntry entry{
                    sel.ancestor_keys, sel.subject_bloom,
                    static_cast<uint32_t>(s_idx),
                    static_cast<uint32_t>(r_idx),
                    static_cast<uint32_t>(sel_idx),
                    sel.specificity.packed(),
                    pe,
                    back.has_scope_pseudo,
                };

                if (pe == PseudoElement::ViewTransition) {
                    idx.transition.push_back(entry);
                } else if (!back.part_names.empty()) {
                    idx.parts.push_back(entry);
                } else if (!back.id.empty()) {
                    idx.by_id[back.id].push_back(entry);
                } else if (!back.classes.empty()) {
                    const std::string* best_cls = &back.classes[0];
                    for (size_t ci = 1; ci < back.classes.size(); ++ci) {
                        if (back.classes[ci].size() > best_cls->size()) best_cls = &back.classes[ci];
                    }
                    idx.by_class[*best_cls].push_back(entry);
                } else if (!back.tag.empty() && back.tag != "*") {
                    idx.by_tag[back.tag].push_back(entry);
                } else if (has_root_pseudo(back)) {
                    idx.by_tag["html"].push_back(entry);
                } else if (!back.attrs.empty()) {
                    const std::string& an = back.attrs[0].name;
                    idx.by_attr_bloom |= selector_bloom_bits('a', an);
                    idx.by_attr[an].push_back(entry);
                } else if (try_unpack_is_where(back, entry)) {
                    // Unpacked single-level :is()/:where() into concrete buckets above
                } else if (pe == PseudoElement::None) {
                    idx.universal_elem.push_back(entry);
                } else {
                    idx.universal_pseudo.push_back(entry);
                }
            }
        }
    }
    return idx;
}

const ShadowCompiled& get_or_build_shadow_compiled(const std::vector<const Stylesheet*>& scoped,
                                                   ShadowRuleCache& cache) {
    uint64_t h = 14695981039346656037ull;
    for (const Stylesheet* ss : scoped) {
        uint64_t v = ss->sheet_id ? ss->sheet_id : static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ss));
        h ^= v;
        h *= 1099511628211ull;
    }
    auto& bucket = cache[h];
    for (const auto& entry : bucket) {
        if (entry->key_sheets == scoped) return *entry;
    }
    auto sc = std::make_unique<ShadowCompiled>();
    sc->key_sheets = scoped;
    sc->ranks = build_layer_ranks(scoped, 1);
    sc->index = build_rule_index(scoped);
    bucket.push_back(std::move(sc));
    return *bucket.back();
}

// Rules that apply inside one tree: the light document or a single shadow tree.
struct TreeRules {
    const std::vector<const Stylesheet*>* sheets = nullptr;
    const SheetLayerRanks* ranks = nullptr;
    const RuleIndex* index = nullptr;
    const Node* shadow_host = nullptr;
};

// The rules of one tree for a part: of the element and of its pseudo-elements
struct PartHits {
    TreeRules tree;
    uint32_t context;
    std::vector<RuleHit> own, pseudo[kStyledPseudos];
};

// CSS Shadow Parts 1: the names under which `exportparts` shows the parts of an inner tree
std::vector<std::string_view> exported_parts(std::string_view map, const std::vector<std::string_view>& names) {
    std::vector<std::string_view> out;
    for (const std::string_view entry : split_top_level(map, ',')) {
        const size_t colon = entry.find(':');
        const std::string_view inner = trim_view(entry.substr(0, colon)), outer = colon == std::string_view::npos ? inner : trim_view(entry.substr(colon + 1));
        if (!outer.empty() && std::find(names.begin(), names.end(), inner) != names.end()) out.push_back(outer);
    }
    return out;
}

struct TagCounters {
    std::unordered_map<std::string_view, std::pair<int, int>> tags; // tag -> {total, seen}

    void add_total(std::string_view tag) { ++tags[tag].first; }
    void next_seen(std::string_view tag, int& out_seen, int& out_total) {
        auto& kv = tags[tag];
        out_seen = ++kv.second;
        out_total = kv.first;
    }
};

// Explicit stack entry for the children of one styled node, so DOM depth never uses the call stack.
const Node* style_parent(const Node* n) {
    return n->parent && n->parent->shadow_host ? n->parent->shadow_host : n->parent;
}

using AncestorFilterPtr = std::shared_ptr<const AncestorFilter>; // null: no ancestors

AncestorFilterPtr filter_below(const AncestorFilterPtr& above, const Node* n) {
    auto f = above ? std::make_shared<AncestorFilter>(*above) : std::make_shared<AncestorFilter>();
    f->add(n);
    return f;
}

struct WalkFrame {
    const Node* node = nullptr;
    const ComputedStyle* style = nullptr;
    const decltype(Node::children)* list = nullptr;
    TreeRules rules;
    float root_font = 16.0f;
    AncestorFilterPtr filter;
    size_t next = 0;
    int elem_idx = 0;
    int total_elems = 0;
    bool check_slots = false;
    bool only_dirty = false; // passes by those that are neither dirty nor have rules about their place
    std::unique_ptr<TagCounters> tag_counts; // only when :*-of-type rules exist
    std::vector<CounterSave> saves;
    int quotes_after = -1; // open quotes behind the element; -1: another frame of it tells
};

// The id that :target stands for: the fragment as it is written, or else what it encodes
std::string target_id(const Document& doc) {
    return doc.get_element_by_id(doc.url_hash) ? doc.url_hash : Url::percent_decode(doc.url_hash);
}

struct StyleWalker {
    const RegisteredPropMap& reg_props;
    const std::shared_ptr<const CustomPropMap>& root_custom_props;
    StyleMap& out;
    const MediaEnv& env;
    std::string_view doc_hash;
    SelectorDeps& deps;
    ShadowSheetStore& shadow_cache;
    StyleScratch scratch;
    ShadowRuleCache shadow_rule_cache;
    HostSheetsMap host_sheets;
    CounterEnv counters;
    std::vector<WalkFrame> stack;
    ExpansionBudget budget;
    const StyleObserver* before_replace = nullptr;
    // Content with counters or quotes. A restyle of a part of the page does not know them, but what has the same text as before is the same
    void set_content(std::string_view raw, const Node* node, ComputedStyle& st, float root_font, std::shared_ptr<ComputedStyle> ComputedStyle::*pseudo) {
        const bool asked = std::exchange(counters.asked, false);
        eval_content_value(raw, counters, node, st, {st.color, st.font_size, root_font, env.vw, env.vh});
        if (std::exchange(counters.asked, asked) && !sprites) {
            node->owner_doc->orders_content = true;
            std::string text(raw);
            if (text.find("quote") != std::string::npos) {
                if (st.quotes) for (const std::string& q : *st.quotes) text.append(1, '\n').append(q);
                else for (const int level : {0, 1}) text.append(1, '\n').append(quote_mark(st, node, level, false)).append(quote_mark(st, node, level, true));
            }
            const auto it = out.find(node);
            const ComputedStyle* was = it == out.end() ? nullptr : pseudo ? (it->second.*pseudo).get() : &it->second;
            if (was && was->counted_content && *was->counted_content == text && text.find("attr(") == std::string::npos) {
                st.content = was->content;
                st.content_parts = was->content_parts;
            } else {
                counters.asked = true;
            }
            st.counted_content = std::make_shared<const std::string>(std::move(text));
        }
    }

    CustomPropMemo custom_memo{};
    bool counters_touched = false; // counters of an element (or its old style) reach past its subtree
    bool sprites = false;          // styles only what <use> may refer to
    bool hidden_too = false;       // goes on below display: none
    bool self_only = false;        // the next node alone is dirty; then whether it went on below it
    bool went_below = false;
    std::vector<Restyled>* restyled = nullptr; // children that were styled without their parent
    bool boxless_too = false;      // ::before and ::after have a style also if they make no box
    StartingStyles* starting = nullptr;    // gets the styles where transitions of new elements start
    // Set: the next node gets another style, which goes here and changes nothing else
    struct Apart {
        ComputedStyle out;
        const ComputedStyle* own; // that its parts inherit from
        bool starting;            // the rules of @starting-style count
    };
    Apart* apart = nullptr;
    bool starting_rules = false;           // there are some for the element
    std::deque<ComputedStyle> sprite_styles = {};
    std::unordered_map<const Node*, TreeRules> tree_rules = {}; // by host, null is the document

    const TreeRules& rules_of(const Node* host, const Stylesheet& ua);
    void match_transition(const Node* part, const TreeRules& rules, std::vector<RuleHit>& out) const;
    void match_parts(const Node* node, const TreeRules& own, float root_font, std::vector<PartHits>& out);

    // Finds the rules for the parts of each <svg> with ids in a subtree that is not displayed.
    void style_sprites(const Node* root, float root_font, const TreeRules& rules);

    // The children of `parent` that came, and those whose rules ask for their place
    void run_kids(const Node* parent, const ComputedStyle* st, float root_font, const TreeRules& rules, const AncestorFilterPtr& above);
    void run_stack();
    // Styles `root` and all its descendants.
    void run(const Node* root, const ComputedStyle* parent, float root_font, const TreeRules& rules,
             const AncestorFilterPtr& above, const SiblingInfo* sib_info);
    void style_node(const Node* node, const ComputedStyle* parent, float root_font, const TreeRules& rules,
                    std::vector<CounterSave>& parent_saves, const AncestorFilterPtr& above,
                    const std::vector<SlotProjection>* slotted_chain, const SiblingInfo* sib_info);
    void push_children(const Node* node, const ComputedStyle* st, const decltype(Node::children)& list,
                       const TreeRules& rules, float root_font, const AncestorFilterPtr& above, bool check_slots);

    // Calls `use(container, style)` for the containers around a node, the nearest first, until it returns true.
    // `own` is the style of the node, for its pseudo-elements, which it contains itself
    template <typename F>
    bool each_container(const Node* node, const ComputedStyle* own, F&& use) const {
        if (own && use(node, *own)) return true;
        for (const Node* n = node; (n = n->parent ? n->parent : n->shadow_host);) {
            if (!n->is_element()) continue;
            if (const auto it = out.find(n); it != out.end() && use(n, it->second)) return true;
        }
        return false;
    }
    bool in_containers(const Node* node, const ComputedStyle* own, const ContainerConditions& conditions, float root_font) const;
    // Whether the blocks around a rule let it count for an element
    bool in_force(const Node* node, const StyleRule& rule, float root_font) {
        if (!in_containers(node, nullptr, rule.containers, root_font)) return false;
        return in_time(rule);
    }
    // Those of @starting-style count only for the style where a transition starts
    bool in_time(const StyleRule& rule) {
        starting_rules |= rule.starting;
        return !rule.starting || (apart && apart->starting);
    }
    void unit_sizes(const Node* node, const ComputedStyle* own, float& w, float& h) const;
};

// CSS Containment 3: the nearest container that has the name and the asked size decides; without a layout yet nothing matches
bool StyleWalker::in_containers(const Node* node, const ComputedStyle* own, const ContainerConditions& conditions, float root_font) const {
    return std::all_of(conditions.begin(), conditions.end(), [&](const auto& c) {
        bool ok = false;
        each_container(node, own, [&](const Node* n, const ComputedStyle& cst) {
            if ((c->needs_block && cst.container_type != ContainerType::Size) || (c->needs_inline && cst.container_type == ContainerType::Normal)) return false;
            if (!c->name.empty() && (!cst.container_names || std::find(cst.container_names->begin(), cst.container_names->end(), c->name) == cst.container_names->end())) return false;
            MediaEnv size;
            size.em = cst.font_size;
            size.rem = root_font;
            if (c->needs_inline || c->needs_block) {
                const auto& known = n->owner_doc->containers;
                const auto it = known.find(n);
                if (it == known.end()) return true;
                size.vw = it->second.w;
                size.vh = it->second.h;
            }
            ok = eval_container_condition(*c, size, [&](std::string_view name) -> const std::string* {
                if (!cst.custom_props) return nullptr;
                const auto it = cst.custom_props->find(std::string(name));
                return it != cst.custom_props->end() ? &it->second : nullptr;
            });
            return true;
        });
        return ok;
    });
}

void StyleWalker::unit_sizes(const Node* node, const ComputedStyle* own, float& w, float& h) const {
    if (!node->owner_doc || !node->owner_doc->has_containers) return;
    const auto& known = node->owner_doc->containers;
    bool have_w = false;
    each_container(node, own, [&](const Node* n, const ComputedStyle& cst) {
        if (cst.container_type == ContainerType::Normal) return false;
        const auto it = known.find(n);
        if (it == known.end()) return false;
        if (!std::exchange(have_w, true)) w = it->second.w;
        if (cst.container_type != ContainerType::Size) return false;
        h = it->second.h;
        return true;
    });
}

const TreeRules& StyleWalker::rules_of(const Node* host, const Stylesheet& ua) {
    const auto known = tree_rules.find(host);
    if (known != tree_rules.end()) return known->second;
    std::vector<const Stylesheet*> scoped{&ua};
    collect_shadow_styles(host, shadow_cache, env, scoped, &deps);
    if (scoped.size() > 1) host_sheets[host] = {scoped.begin() + 1, scoped.end()};
    const ShadowCompiled& sc = get_or_build_shadow_compiled(scoped, shadow_rule_cache);
    return tree_rules[host] = {&sc.key_sheets, &sc.ranks, &sc.index, host};
}

// The tree of the element, where the host is :host, and those around it as far as the names are exported
void StyleWalker::match_parts(const Node* node, const TreeRules& own, float root_font, std::vector<PartHits>& out) {
    std::vector<std::string_view> names = split_ws(node->attr_lower("part"));
    const Node* host = own.shadow_host;
    TreeRules tree = own;
    for (uint32_t context = MatchedDecl::kOwnTree; !names.empty(); ++context) {
        PartHits found{tree, context, {}, {}};
        bool any = false;
        for (const RuleEntry& e : tree.index->parts) {
            const StyleRule& rule = (*tree.sheets)[e.sheet_idx]->rules[e.rule_idx];
            const ComplexSelector& sel = rule.selectors[e.sel_idx];
            const std::vector<std::string>& wanted = sel.parts.back().part_names;
            if (!std::all_of(wanted.begin(), wanted.end(), [&](const std::string& name) { return std::find(names.begin(), names.end(), name) != names.end(); })) continue;
            const Node* scope_root = nullptr;
            uint32_t scope_prox = UINT32_MAX;
            if (!rule.scopes.empty() && !matches_rule_scopes(host, rule.scopes, scope_root, scope_prox, doc_hash)) continue;
            if (!matches_part_selector(node, host, sel, scope_root, tree.shadow_host, e.pe, doc_hash)) continue;
            if (e.pe == PseudoElement::None ? !in_force(node, rule, root_font) : !in_time(rule)) continue;
            (e.pe == PseudoElement::None ? found.own : found.pseudo[pseudo_index(e.pe)]).push_back({e.sheet_idx, e.rule_idx, e.specificity, scope_prox});
            any = true;
        }
        if (any) out.push_back(std::move(found));
        if (context > MatchedDecl::kOwnTree) { // one tree further out
            names = exported_parts(host->attr_lower("exportparts"), names);
            host = tree.shadow_host;
        }
        if (!host) return;
        tree = rules_of(host->tree_root()->shadow_host, *own.sheets->front());
    }
}

// The rules for a pseudo-element of a view transition; the rest of their selectors is about the document element
void StyleWalker::match_transition(const Node* part, const TreeRules& rules, std::vector<RuleHit>& out) const {
    const Node* const root = part->owner_doc ? part->owner_doc->document_element() : nullptr;
    for (const RuleEntry& e : rules.index->transition) {
        const StyleRule& rule = (*rules.sheets)[e.sheet_idx]->rules[e.rule_idx];
        const ComplexSelector& sel = rule.selectors[e.sel_idx];
        const Node* scope_root = nullptr;
        uint32_t scope_prox = UINT32_MAX;
        if (!matches_transition_part(*part, *sel.parts.back().transition) || (!rule.scopes.empty() && !matches_rule_scopes(root, rule.scopes, scope_root, scope_prox, doc_hash))) continue;
        if (matches_selector_scoped(root, sel, scope_root, nullptr, e.pe, doc_hash)) out.push_back({e.sheet_idx, e.rule_idx, e.specificity, scope_prox});
    }
}

// Shown for missing pictures
constexpr std::string_view kNoPicture = "data:image/svg+xml,%3Csvg xmlns=%27http://www.w3.org/2000/svg%27 width=%2716%27 height=%2716%27%3E%3Cpath fill=%27%23fff%27 stroke=%27%23999%27 d=%27M1.5 1.5h9l4 4v9h-13z%27/%3E%3Cpath fill=%27none%27 stroke=%27%23999%27 d=%27M10.5 1.5v4h4%27/%3E%3Cpath fill=%27%2374b566%27 d=%27M3 12l3-4 2 2 2-2 3 4z%27/%3E%3Ccircle cx=%275%27 cy=%275%27 r=%271.5%27 fill=%27%23e0c34c%27/%3E%3C/svg%3E";

// HTML 15.4.2: whether a missing picture is a box with ordinary content, its text and the icon. Else it has a size of its own
static bool show_missing_picture(const Node& node, ComputedStyle& st, const ComputedStyle* parent) {
    if (!node.lacks_picture() || st.content_image()) return false;
    const std::string_view text = node.attr("alt");
    const bool alt = !text.empty(), named = node.has_attr("alt");
    if (!alt && !node.img_failed && (named || !node.has_attr("src"))) return false;
    std::vector<ComputedStyle::ContentPart> shown;
    if (alt || (!named && !node.attr("src").empty())) shown.push_back({{}, std::string(kNoPicture)});
    if (alt) shown.push_back({std::string(text), {}});
    const auto set_content = [&] { if (!shown.empty()) st.content_parts = std::make_shared<const std::vector<ComputedStyle::ContentPart>>(std::move(shown)); };
    if (!alt && !st.width.is_auto() && !st.height.is_auto()) {
        const auto small = [](const Length& l) { return l.unit == Length::Unit::Px && l.value < 20.0f; }; // no room for the icon and the frame
        if (named || node.attr("src").empty() || small(st.width) || small(st.height)) return false;
        set_content();
        st.object_fit = ObjectFit::None;
        st.object_x = st.object_y = Length::px(2.0f);
        return false;
    }
    set_content();
    const bool block = st.float_mode != FloatMode::None || st.position == Position::Absolute || st.position == Position::Fixed ||
                       (parent && (parent->display == Display::Flex || parent->display == Display::InlineFlex || parent->display == Display::Grid || parent->display == Display::InlineGrid));
    if (!alt && !block && st.display == Display::Inline) { // only as large as the icon
        st.display = Display::InlineBlock;
        st.width = st.height = Length::auto_len();
        return true;
    }
    float w = 0.0f, h = 0.0f;
    const auto pixels = [&](const char* name, float& out) { return node.attr(name).find('%') == std::string::npos && parse_float(node.attr(name), out) && out > 0.0f; };
    if (st.aspect_ratio <= 0.0f && pixels("width", w) && pixels("height", h)) {
        st.aspect_ratio = w / h;
        st.aspect_ratio_auto = true;
    }
    return true;
}

// Those that may be written in the size of the font or in percent
template <typename F>
void each_length(ComputedStyle& st, F&& f) {
    for (Length* l : {&st.width, &st.height, &st.min_width, &st.min_height, &st.max_width, &st.max_height, &st.top, &st.right, &st.bottom, &st.left, &st.margin.top, &st.margin.right,
                      &st.margin.bottom, &st.margin.left, &st.padding.top, &st.padding.right, &st.padding.bottom, &st.padding.left, &st.text_indent, &st.vertical_align_len, &st.flex_basis,
                      &st.row_gap, &st.col_gap, &st.column_width}) f(*l);
    if (CornerStyle c = st.corners.get(); st.corners) {
        for (size_t i = 0; i < 4; ++i) f(c.x[i]), f(c.y[i]);
        st.corners.set(c);
    }
    if (const GridStyle& g = *st.grid; !g.cols.empty() || !g.rows.empty() || !g.auto_cols.empty() || !g.auto_rows.empty()) {
        GridStyle& own = st.grid.edit();
        for (std::vector<GridTrack>* list : {&own.cols, &own.rows, &own.cols_repeat.tracks, &own.rows_repeat.tracks, &own.auto_cols, &own.auto_rows})
            for (GridTrack& t : *list) f(t.min_len), f(t.max_len);
    }
}

// For a style that is inherited from into another zoom
void scale_lengths(ComputedStyle& st, float by) {
    const auto scale = [&](Length& l) {
        const Length::Unit u = l.unit;
        if (u == Length::Unit::Px || u == Length::Unit::Rem || u == Length::Unit::Vw || u == Length::Unit::Vh || (u == Length::Unit::Calc && !l.math)) l.value *= by;
    };
    each_length(st, scale);
    for (float* f : {&st.font_size, &st.letter_spacing, &st.word_spacing, &st.border_spacing, &st.border_spacing_y, &st.border_top, &st.border_right, &st.border_bottom, &st.border_left,
                     &st.outline_width, &st.outline_offset, &st.column_rule_width}) *f *= by;
    if (st.line_height_px > 0.0f) st.line_height_px *= by;
    if (st.tab_size_px) st.tab_size *= by;
    for (float* f : {&st.underline_offset, &st.decoration_thickness}) if (*f != TextLines::kAuto) *f *= by;
    for (BoxShadow& s : st.shadows) for (float* f : {&s.offset_x, &s.offset_y, &s.blur, &s.spread}) *f *= by;
    if (st.text_ink) {
        auto ink = std::make_shared<TextInk>(*st.text_ink);
        ink->stroke *= by;
        for (TextInk::Shadow& s : ink->shadows) for (float* f : {&s.x, &s.y, &s.blur}) *f *= by;
        st.text_ink = std::move(ink);
    }
}

// Sets the zoom of a style that has only inherited values, and brings those to it. Gives such a copy of the parent, if it differs
std::unique_ptr<ComputedStyle> enter_zoom(ComputedStyle& st, const ComputedStyle* parent, const std::vector<MatchedDecl>& decls) {
    const float outer = parent ? parent->zoom : 1.0f;
    const bool in_picture = parent && parent->in_svg; // which is scaled as a whole
    const auto last = zoom_seen() ? std::find_if(decls.rbegin(), decls.rend(), [](const MatchedDecl& m) { return m.decl->prop_id == PropId::Zoom; }) : decls.rend();
    float own = 1.0f;
    if (last != decls.rend()) {
        std::string text;
        if (substitute_vars(last->decl->value, st.custom_props.get(), text)) {
            const std::string_view val = trim_view(text);
            if (ascii_ieq(val, "inherit")) own = parent ? parent->own_zoom : 1.0f;
            else if (Length l; parse_length(val, l) && l.unit == Length::Unit::Percent) own = l.value * 0.01f;
            else if (!parse_number(val, own)) own = 1.0f;
        }
        if (!(own > 0.0f) || !std::isfinite(own)) own = 1.0f;
    }
    st.own_zoom = own;
    st.zoom = in_picture ? 1.0f : std::clamp(outer * own, 1e-4f, 1e4f);
    const float by = st.zoom / outer;
    if (by == 1.0f) return nullptr;
    scale_lengths(st, by);
    if (!parent) return nullptr;
    auto seen = std::make_unique<ComputedStyle>(*parent);
    scale_lengths(*seen, by);
    return seen;
}

bool same_custom_props(const CustomPropMap* a, const CustomPropMap* b) {
    for (; a != b; a = a->parent.get(), b = b->parent.get()) {
        if (!a || !b || a->non_inheriting_defaults != b->non_inheriting_defaults || a->depth != b->depth || a->has_non_inheriting_local != b->has_non_inheriting_local ||
            !a->large != !b->large || a->local.size() != b->local.size() || (a->large && a->large->size() != b->large->size())) return false;
        const auto same = [b](const CustomPropMap::Entry& e) {
            const CustomPropMap::Entry* o = b->find_local(e.kv.first);
            return o && o->removed == e.removed && o->kv.second == e.kv.second;
        };
        if (!std::all_of(a->local.begin(), a->local.end(), same)) return false;
        if (a->large && !std::all_of(a->large->begin(), a->large->end(), [&](const auto& kv) { return same(kv.second); })) return false;
    }
    return true;
}

// Whether the elements inside see that the style changed; `all`: also what is not inherited by itself
bool gives_else(const ComputedStyle& was, const ComputedStyle& now, bool all) {
    if (was.display != now.display || was.in_svg != now.in_svg || was.zoom != now.zoom || was.own_zoom != now.own_zoom || was.container_type != now.container_type ||
        !was.container_names != !now.container_names || (was.container_names && *was.container_names != *now.container_names) ||
        !same_custom_props((all ? was.custom_props : passed_on(was.custom_props)).get(), (all ? now.custom_props : passed_on(now.custom_props)).get())) return true;
    if (all) return was.scroll != now.scroll || !(was.transition == now.transition) || !(was.animation == now.animation) || compare_styles(was, now) != StyleChange::None;
    ComputedStyle a, b;
    inherit_style(a, was);
    inherit_style(b, now);
    return compare_styles(a, b) != StyleChange::None;
}

void StyleWalker::style_node(const Node* node, const ComputedStyle* parent, float root_font, const TreeRules& rules,
                             std::vector<CounterSave>& parent_saves, const AncestorFilterPtr& above,
                             const std::vector<SlotProjection>* slotted_chain, const SiblingInfo* sib_info) {
    int quotes_after = counters.quotes;
    const auto& sheets = *rules.sheets;
    const auto& rule_index = *rules.index;
    const Node* const shadow_host = rules.shadow_host;
    const bool alone = std::exchange(self_only, false), kids = node->dirty_style_kids;
    if (!apart && node->owner_doc && node->owner_doc->awaits_style(node)) {
        Node& n = const_cast<Node&>(*node);
        n.dirty_style_subtree = n.dirty_style_self = n.dirty_style_kids = false;
    }
    const MatchSubject subject(node);
    // Skip Text & Comment nodes in StyleMap (40-50% RAM reduction; layout reads parent style for text)
    if (!node->is_element() && !node->is_document()) return;

    const float vw = env.vw, vh = env.vh;
    const float outer_root_font = root_font;
    starting_rules = false;
    ComputedStyle st;
    // CSS Sizing L3 §3.1 / CSS Flexbox L1 §4.5: initial value of min-width / min-height is `auto`.
    st.min_width = Length::auto_len();
    st.min_height = Length::auto_len();
    if (parent) inherit_style(st, *parent);
    st.custom_props = inherit_custom_props(parent, root_custom_props);
    const bool below_svg = parent && parent->in_svg && !node->is_transition_part();
    st.in_svg = node->tag == "svg" || (below_svg && node->tag != "foreignobject");
    const bool svg_part = st.in_svg || below_svg; // also a <foreignObject>, whose content is HTML
    if (node->is_element()) {
        const DirAttr dir = dir_attr(*node);
        if (dir == DirAttr::Auto) note_auto_direction(*node);
        if (dir != DirAttr::None) st.direction = right_to_left(node) ? Direction::Rtl : Direction::Ltr;
    }

    std::vector<const Stylesheet*> own_shadow_sheets;
    if (node->is_element() && node->shadow_root) {
        collect_shadow_styles(node, shadow_cache, env, own_shadow_sheets, &deps);
        if (!own_shadow_sheets.empty()) host_sheets[node] = own_shadow_sheets;
    }

    ContainerUnits unit_scope{this, node, nullptr, [](const ContainerUnits& u, float& w, float& h) { static_cast<const StyleWalker*>(u.walker)->unit_sizes(u.node, u.own, w, h); }};
    const ContainerUnitsScope use_units(node->is_element() ? &unit_scope : nullptr);
    const UnitFont unit_font{&env, nullptr};
    const UnitFontScope use_font(&unit_font);
    if (node->is_element()) {
        auto& matched = scratch.matched;
        auto& matched_pseudo = scratch.matched_pseudo;
        matched.clear();
        for (auto& m : matched_pseudo) m.clear();

        // CSS Scoping L1 §3.1: `:host` / `:host(...)` rules inside the element's own shadow tree
        // apply at author origin with lower cascade precedence than outer document author rules.
        for (const Stylesheet* ssheet : own_shadow_sheets) {
            for (const auto& rule : ssheet->rules) {
                std::array<int64_t, kStyledPseudos + 1> best; // specificity for each pseudo-element, the last one is the host
                best.fill(-1);
                for (const auto& sel : rule.selectors) {
                    if (sel.parts.empty() || !sel.parts.back().has_host_pseudo) continue;
                    const PseudoElement pe = sel.parts.back().pseudo_element;
                    if (pe != PseudoElement::None && !is_styled_pseudo(pe)) continue;
                    if (!matches_selector_in_shadow(node, sel, node, pe, doc_hash) || !in_force(node, rule, root_font)) continue;
                    int64_t& spec = best[pe == PseudoElement::None ? kStyledPseudos : pseudo_index(pe)];
                    spec = std::max<int64_t>(spec, sel.specificity.packed());
                }
                for (size_t i = 0; i < best.size(); ++i) {
                    if (best[i] < 0) continue;
                    auto& to = i == kStyledPseudos ? matched : matched_pseudo[i];
                    for (const auto& d : rule.declarations)
                        to.push_back({&d, 1, UINT32_MAX, static_cast<uint32_t>(best[i]), UINT32_MAX, 0u, rule.order, static_cast<uint32_t>(to.size()), 0u});
                }
            }
        }

        // CSS Scoping L1 §3.2: `::slotted(...)` rules from ALL shadow trees whose <slot> this node
        // passes through (including multi-level nested slot forwarding), innermost to outermost.
        if (slotted_chain && !slotted_chain->empty()) {
            for (size_t si = slotted_chain->size(); si > 0; --si) {
                const auto& sp = (*slotted_chain)[si - 1];
                auto hs_it = host_sheets.find(sp.shadow_host);
                if (hs_it == host_sheets.end()) continue;
                for (const Stylesheet* ssheet : hs_it->second) {
                    for (const auto& rule : ssheet->rules) {
                        bool hit = false;
                        uint32_t best_spec = 0;
                        for (const auto& sel : rule.selectors) {
                            if (sel.parts.empty() || sel.parts.back().pseudo_element != PseudoElement::Slotted) continue;
                            if (matches_slotted_selector(node, sp.slot_node, sel, sp.shadow_host, doc_hash) && in_force(node, rule, root_font)) {
                                hit = true;
                                best_spec = std::max(best_spec, sel.specificity.packed());
                            }
                        }
                        if (hit) {
                            for (const auto& d : rule.declarations)
                                matched.push_back({&d, 1, UINT32_MAX, best_spec, UINT32_MAX, 0u, rule.order, static_cast<uint32_t>(matched.size()), MatchedDecl::kOwnTree - static_cast<uint32_t>(si)});
                        }
                    }
                }
            }
        }

        scratch.hits_none.clear();
        for (auto& hits : scratch.hits_pseudo) hits.clear();

        const uint64_t own_bits = node_bloom_bits(node);
        auto eval_bucket = [&](const std::vector<RuleEntry>& bucket) {
            for (const auto& e : bucket) {
                // Most rules end here, without a look at the StyleRule
                if ((e.subject_bloom & ~own_bits) != 0 || !e.ancestor_keys.may_match(above.get())) continue;
                const auto& rule = sheets[e.sheet_idx]->rules[e.rule_idx];
                const auto& sel = rule.selectors[e.sel_idx];
                const Node* scope_root = nullptr;
                uint32_t scope_prox = UINT32_MAX;
                if (!rule.scopes.empty()) {
                    // Check rightmost simple selector BEFORE expensive @scope ancestor walk
                    if (!e.has_scope_pseudo &&
                        !matches_rightmost_simple(node, sel, e.pe, shadow_host, doc_hash, sib_info)) {
                        continue;
                    }
                    if (!matches_rule_scopes(node, rule.scopes, scope_root, scope_prox, doc_hash))
                        continue;
                }
                bool ok = matches_selector_ex(node, sel, scope_root, shadow_host, e.pe, doc_hash, sib_info);
                if (!ok) continue;
                if (e.pe == PseudoElement::None ? !in_force(node, rule, root_font) : !in_time(rule)) continue;
                if (e.pe == PseudoElement::None)
                    scratch.hits_none.push_back({e.sheet_idx, e.rule_idx, e.specificity, scope_prox});
                else
                    scratch.hits_pseudo[pseudo_index(e.pe)].push_back({e.sheet_idx, e.rule_idx, e.specificity, scope_prox});
            }
        };

        const bool transition_part = node->is_transition_part();
        if (transition_part) match_transition(node, rules, scratch.hits_none);
        if (!rule_index.universal_elem.empty() && !transition_part) eval_bucket(rule_index.universal_elem);
        if (!rule_index.by_tag.empty() && !transition_part) {
            if (auto tit = rule_index.by_tag.find(node->tag); tit != rule_index.by_tag.end())
                eval_bucket(tit->second);
            if (node->tag != "html" && node->is_document_element()) { // those of :root are there too
                if (auto tit = rule_index.by_tag.find(std::string_view("html")); tit != rule_index.by_tag.end()) eval_bucket(tit->second);
            }
        }
        bool seen_id = false, seen_class = false;
        const uint64_t attr_bloom = rule_index.by_attr_bloom;
        if (!transition_part) for (const auto& kv : node->attrs) {
            std::string_view aname = kv.first;
            std::string low_aname;
            bool has_upper = false;
            for (char c : aname) {
                if (c >= 'A' && c <= 'Z') { has_upper = true; break; }
            }
            if (has_upper) {
                low_aname = ascii_lower(aname);
                aname = low_aname;
            }
            if (attr_bloom != 0) {
                const uint64_t abits = selector_bloom_bits('a', aname);
                if ((abits & ~attr_bloom) == 0) {
                    if (auto ait = rule_index.by_attr.find(aname); ait != rule_index.by_attr.end())
                        eval_bucket(ait->second);
                }
            }
            if (!seen_id && aname == "id") {
                seen_id = true;
                if (!kv.second.empty() && !rule_index.by_id.empty()) {
                    if (auto iit = rule_index.by_id.find(kv.second); iit != rule_index.by_id.end())
                        eval_bucket(iit->second);
                }
            } else if (!seen_class && aname == "class") {
                seen_class = true;
                if (!kv.second.empty() && !rule_index.by_class.empty()) {
                    std::string_view cls_str = kv.second;
                    size_t ci = 0, cn = cls_str.size();
                    while (ci < cn) {
                        while (ci < cn && is_ascii_space(cls_str[ci])) ++ci;
                        size_t cs = ci;
                        while (ci < cn && !is_ascii_space(cls_str[ci])) ++ci;
                        if (ci > cs) {
                            std::string_view tok = cls_str.substr(cs, ci - cs);
                            if (auto cit = rule_index.by_class.find(tok); cit != rule_index.by_class.end())
                                eval_bucket(cit->second);
                        }
                    }
                }
            }
        }

        auto emit_hits = [](std::vector<RuleHit>& hits, std::vector<MatchedDecl>& dst, const TreeRules& tree, uint32_t context) {
            if (hits.empty()) return;
            if (hits.size() > 1) {
                std::sort(hits.begin(), hits.end(), [](const RuleHit& a, const RuleHit& b) {
                    if (a.sheet_idx != b.sheet_idx) return a.sheet_idx < b.sheet_idx;
                    if (a.rule_idx != b.rule_idx) return a.rule_idx < b.rule_idx;
                    if (a.specificity != b.specificity) return a.specificity > b.specificity;
                    return a.scope_prox < b.scope_prox;
                });
            }
            uint32_t prev_s = UINT32_MAX, prev_r = UINT32_MAX;
            for (const auto& h : hits) {
                if (h.sheet_idx == prev_s && h.rule_idx == prev_r) continue;
                prev_s = h.sheet_idx;
                prev_r = h.rule_idx;
                const uint8_t origin = (h.sheet_idx == 0) ? 0 : 1;
                const uint32_t rank = (*tree.ranks)[h.sheet_idx][h.rule_idx], lrank = rank == UINT32_MAX ? rank : rank + 1;
                const auto& rule = (*tree.sheets)[h.sheet_idx]->rules[h.rule_idx];
                const uint32_t eff_sheet = h.sheet_idx + 1u;
                for (const auto& d : rule.declarations) {
                    dst.push_back({&d, origin, lrank, h.specificity, h.scope_prox, eff_sheet, rule.order, static_cast<uint32_t>(dst.size()), context});
                }
            }
        };
        emit_hits(scratch.hits_none, matched, rules, MatchedDecl::kOwnTree);
        if (transition_part && node->owner_doc->transition && node->owner_doc->transition->sheet) { // after those of the browser for all
            for (const StyleRule& rule : node->owner_doc->transition->sheet->rules)
                if (matches_transition_part(*node, *rule.selectors[0].parts.back().transition))
                    for (const Declaration& d : rule.declarations)
                        matched.push_back({&d, 0, UINT32_MAX, rule.selectors[0].specificity.packed(), UINT32_MAX, 2, rule.order, static_cast<uint32_t>(matched.size()), MatchedDecl::kOwnTree});
        }
        std::vector<PartHits> parts;
        if (shadow_host && node->has_attr_lower("part")) match_parts(node, rules, root_font, parts);
        for (PartHits& part : parts) emit_hits(part.own, matched, part.tree, part.context);

        std::vector<Declaration> attribute_decls;
        if (svg_part) {
            for (const auto& kv : node->attrs) {
                if (!is_presentation_attribute(kv.first)) continue;
                Declaration& d = attribute_decls.emplace_back();
                d.property = kv.first;
                d.value = trim_view(kv.second);
                d.prop_id = lookup_prop_id(kv.first);
                float number = 0.0f; // stands for px
                if (kv.first == "font-size" || kv.first.ends_with("-spacing"))
                    if (const size_t n = scan_css_number(d.value, number); n != 0 && n == d.value.size()) d.value += "px";
            }
            for (const Declaration& d : attribute_decls) matched.push_back({&d, 1, 0, 0, 0, 0, 0, static_cast<uint32_t>(matched.size())});
        }
        std::vector<Declaration> inline_decls;
        if (const std::string* sval = node->find_attr_lower("style")) {
            inline_decls = parse_inline_style(*sval, /*drop_unknown=*/true);
            for (const auto& d : inline_decls)
                matched.push_back({&d, 2, UINT32_MAX, 0xFFFFFFFFu, 0u, 0xFFFFFFFFu, 0xFFFFFFFFu, static_cast<uint32_t>(matched.size())});
        }

        // CSS Cascade L5/L6 §6.1: !important > origin > cascade layer (inverted for !important) > specificity > scope proximity > order > decl_idx
        auto sort_decls = [](std::vector<MatchedDecl>& v) {
            if (v.size() <= 1) return;
            std::sort(v.begin(), v.end(), [](const MatchedDecl& a, const MatchedDecl& b) {
                if (a.decl->important != b.decl->important) return !a.decl->important && b.decl->important;
                if ((a.origin == 0) != (b.origin == 0)) return a.origin == 0;
                if (a.context != b.context) return a.decl->important ? a.context > b.context : a.context < b.context;
                if (a.origin != b.origin) return a.origin < b.origin;
                if (a.layer_rank != b.layer_rank)
                    return a.decl->important ? (a.layer_rank > b.layer_rank) : (a.layer_rank < b.layer_rank);
                if (a.specificity != b.specificity) return a.specificity < b.specificity;
                if (a.scope_prox != b.scope_prox) return a.scope_prox > b.scope_prox;
                if (a.sheet_idx != b.sheet_idx) return a.sheet_idx < b.sheet_idx;
                if (a.order != b.order) return a.order < b.order;
                return a.decl_idx < b.decl_idx;
            });
        };
        sort_decls(matched);
        // CSS Scoping 3.3: a name of @keyframes counts in the tree of the rule that has it
        const auto set_animation_tree = [&](ComputedStyle& s, const std::vector<MatchedDecl>& decls) {
            if (!s.animation) return;
            const auto by = std::find_if(decls.rbegin(), decls.rend(), [](const MatchedDecl& m) { return m.decl->prop_id == PropId::Animation || m.decl->prop_id == PropId::AnimationName; });
            if (by == decls.rend() || by->context == MatchedDecl::kOwnTree) return;
            const Node* host = node;
            if (by->context > MatchedDecl::kOwnTree) host = std::find_if(parts.begin(), parts.end(), [&](const PartHits& p) { return p.context == by->context; })->tree.shadow_host;
            else if (by->context > 0) host = (*slotted_chain)[MatchedDecl::kOwnTree - by->context - 1].shadow_host;
            AnimationStyle a = *s.animation.p;
            a.tree = host ? host->id : 0;
            s.animation.p = std::make_shared<const AnimationStyle>(std::move(a));
        };
        // Starts over for all: initial and all: inherit; unset is what a style begins with
        auto start_over = [](ComputedStyle& s, const ComputedStyle* par, std::string_view all) {
            const bool inherit = ascii_ieq(all, "inherit") && par;
            if (!inherit && !ascii_ieq(all, "initial")) return;
            auto custom = std::move(s.custom_props);
            const auto direction = s.direction;
            const float zoom = s.zoom;
            s = inherit ? *par : ComputedStyle{};
            if (!inherit) {
                s.zoom = zoom;
                s.font_size *= zoom;
                s.min_width = s.min_height = Length::auto_len();
                begin_borders(s);
            }
            s.custom_props = std::move(custom);
            s.direction = direction;
            s.before_style = s.after_style = s.marker_style = nullptr;
            s.pseudos = PseudoStyles{};
            s.has_content = false;
            s.content.clear();
            s.content_parts.reset();
        };
        const std::string_view all_reset = undo_reverted(matched);
        begin_borders(st);
        start_over(st, parent, all_reset);
        if (ascii_ieq(all_reset, "inherit")) note_inherit(node);
        const bool hints = all_reset.empty();

        const auto animated_of = [&](size_t part) -> const Document::CustomValues* {
            if (!node->owner_doc || node->owner_doc->animated_custom.empty()) return nullptr;
            const auto it = node->owner_doc->animated_custom.find(node);
            return it != node->owner_doc->animated_custom.end() ? &it->second[part] : nullptr;
        };
        resolve_custom_props(st, parent, matched, reg_props, root_font, vw, vh, budget, custom_memo, animated_of(0));
        const std::unique_ptr<ComputedStyle> zoomed_parent = enter_zoom(st, parent, matched);
        if (zoomed_parent) parent = zoomed_parent.get();
        unit_scope.parent = parent;
        const LengthScale use_zoom(st.zoom);
        float pfont = parent ? parent->font_size : 16.0f * st.zoom;
        if (svg_part) st.svg_rules = note_svg_rules(node, matched, st.custom_props.get(), parent && parent->in_svg);
        else if (node->svg_css) {
            node->svg_css.reset();
            if (node->owner_doc) node->owner_doc->svg_changed(node);
        }
        auto is_pass1 = [](PropId pid) {
            return pid == PropId::FontSize || pid == PropId::Font || pid == PropId::WritingMode || pid == PropId::Direction || pid == PropId::Color;
        };
        // `font` runs again in pass 2 for its other parts; the size of pass 1 stays, whichever came last
        auto is_done = [&](PropId pid) { return pid == PropId::ColorScheme || (pid != PropId::Font && is_pass1(pid)); };
        auto apply_rest = [&](ComputedStyle& s, const ComputedStyle* par, const Declaration& d, float par_font, std::string* content) {
            const float size = s.font_size;
            const bool absolute = s.font_size_absolute;
            if (d.prop_id == PropId::Font) g_final_font_px = size;
            apply_decl(s, par, d.prop_id, d.value, par_font, root_font, vw, vh, content, &budget);
            if (d.prop_id != PropId::Font) return;
            g_final_font_px = -1.0f;
            s.font_size = size;
            s.font_size_absolute = absolute;
        };
        // CSS Anchor Positioning 1 5.4: the rules that position-try-fallbacks names, in the tree of its rule
        const auto set_position_tries = [&](ComputedStyle& s, const std::vector<MatchedDecl>& decls) {
            const auto by = std::find_if(decls.rbegin(), decls.rend(), [](const MatchedDecl& m) { return m.decl->prop_id == PropId::PositionTry || m.decl->prop_id == PropId::PositionTryFallbacks; });
            const std::vector<const Stylesheet*>* from = &sheets;
            std::vector<const Stylesheet*> of_slot;
            if (by == decls.rend() || by->context == MatchedDecl::kOwnTree) {
            } else if (by->context > MatchedDecl::kOwnTree) {
                from = std::find_if(parts.begin(), parts.end(), [&](const PartHits& p) { return p.context == by->context; })->tree.sheets;
            } else if (by->context > 0) {
                collect_shadow_styles((*slotted_chain)[MatchedDecl::kOwnTree - by->context - 1].shadow_host, shadow_cache, env, of_slot, &deps);
                from = &of_slot;
            } else {
                from = &own_shadow_sheets;
            }
            AnchorStyle a = *s.anchor;
            a.rules.assign(a.tries.size(), nullptr);
            for (size_t i = 0; i < a.tries.size(); ++i) {
                const std::string_view name = try_name(a.tries[i]);
                const PositionTryRule* rule = nullptr; // the last one counts
                if (!name.empty()) for (const Stylesheet* sheet : *from) for (const PositionTryRule& r : sheet->position_tries) if (r.name == name) rule = &r;
                if (!rule) continue;
                ComputedStyle t = s;
                for (const Declaration& d : rule->declarations) apply_rest(t, parent, d, pfont, nullptr);
                a.rules[i] = std::make_shared<const PositionTry>(t);
            }
            s.anchor = std::make_shared<const AnchorStyle>(std::move(a));
        };
        // Before all colors: what light-dark() and the colors of the system are depends on it
        auto set_scheme = [&](ComputedStyle& s, const ComputedStyle* par, const std::vector<MatchedDecl>& decls, bool anew) {
            const bool page = node->owner_doc && node->owner_doc->page_dark;
            if (anew) s.dark = page;
            for (const auto& m : decls) {
                if (m.decl->prop_id != PropId::ColorScheme) continue;
                apply_decl(s, par, m.decl->prop_id, m.decl->value, 16.0f, root_font, vw, vh, nullptr, &budget);
                s.dark = uses_dark(s.color_scheme.get(), page);
            }
            if (anew && s.dark) s.color = Color::white();
            return s.dark;
        };
        // `monospace` alone has 13 px where others have 16; sizes in px or relative to such stay
        auto select_mono = [&](ComputedStyle& s, const std::vector<MatchedDecl>& decls, float& par_font) {
            const bool before = s.font_mono_only;
            for (const auto& m : decls) {
                const std::string_view v = trim_view(m.decl->value);
                if (m.decl->prop_id == PropId::FontFamily && !ascii_ieq(v, "inherit") && !ascii_ieq(v, "unset")) s.font_mono_only = ascii_ieq(v, "monospace");
                else if (m.decl->prop_id == PropId::Font && !ascii_ieq(v, "inherit") && !ascii_ieq(v, "unset"))
                    s.font_mono_only = v.size() > 10 && ascii_ieq(v.substr(v.size() - 10), " monospace") && v.find(',') == std::string_view::npos;
            }
            if (s.font_mono_only == before || s.font_size_absolute) return;
            par_font *= s.font_mono_only ? 13.0f / 16.0f : 16.0f / 13.0f;
            s.font_size = par_font;
        };
        // HTML 15.3.10: tables start over in quirks mode
        if (node->tag == "table" && node->owner_doc && node->owner_doc->quirks) {
            const ComputedStyle initial;
            st.font_size = initial.font_size * st.zoom;
            st.font_size_absolute = st.font_mono_only = false;
            st.font_weight = initial.font_weight;
            st.font_italic = initial.font_italic;
            st.white_space = initial.white_space;
            st.text_balance = initial.text_balance;
            st.line_height = initial.line_height;
            st.line_height_px = initial.line_height_px;
            st.text_align = initial.text_align;
            st.text_align_last = initial.text_align_last;
            st.block_align = BlockAlign::None;
        }
        const bool top = node->parent && node->parent->is_document();
        const DarkScheme use_scheme(set_scheme(st, parent, matched, top || ascii_ieq(all_reset, "initial")));
        select_mono(st, matched, pfont);
        // Pass 1: font-size, writing-mode & color (UA -> HTML5 §15 <font>/<body text> hints -> author/inline)
        // Applying `color` before Pass 2 ensures `currentColor` in background/border/outline/shadow always
        // sees the element's final computed `color` regardless of declaration order (CSS Color 4 §4.4).
        for (const auto& m : matched) {
            if (m.decl->important || m.origin != 0) continue;
            if (is_pass1(m.decl->prop_id))
                apply_decl(st, parent, m.decl->prop_id, m.decl->value, pfont, root_font, vw, vh, nullptr, &budget);
        }
        auto parse_html_color_hint = [&](std::string_view raw, Color& out) -> bool {
            raw = trim_view(raw);
            if (raw.empty()) return false;
            if (parse_css_color_with_current(raw, st.color, out)) return true;
            if ((raw.size() == 6 || raw.size() == 3) && raw[0] != '#') {
                std::string prefixed;
                prefixed.reserve(raw.size() + 1);
                prefixed.push_back('#');
                prefixed.append(raw);
                return parse_css_color_with_current(prefixed, st.color, out);
            }
            return false;
        };
        if (node->tag == "font" && hints) {
            if (node->has_attr("size")) {
                static constexpr float kFontSizes[7] = {10.0f, 13.0f, 16.0f, 18.0f, 24.0f, 32.0f, 48.0f};
                std::string_view sv = trim_view(node->attr("size"));
                int v = 0;
                if (!sv.empty() && (sv[0] == '+' || sv[0] == '-')) {
                    if (parse_int(sv, v)) st.font_size = kFontSizes[std::clamp(3 + v, 1, 7) - 1] * st.zoom;
                } else if (parse_int(sv, v)) {
                    st.font_size = kFontSizes[std::clamp(v, 1, 7) - 1] * st.zoom;
                }
            }
            if (node->has_attr("color")) {
                CssColor c;
                if (parse_html_color_hint(node->attr("color"), c)) st.color = c;
            }
        } else if (node->tag == "body" && hints && node->has_attr("text")) {
            CssColor c;
            if (parse_html_color_hint(node->attr("text"), c)) st.color = c;
        }
        for (const auto& m : matched) {
            if (!m.decl->important && m.origin == 0) continue;
            if (is_pass1(m.decl->prop_id))
                apply_decl(st, parent, m.decl->prop_id, m.decl->value, pfont, root_font, vw, vh, nullptr, &budget);
        }
        if (node->is_document_element()) root_font = st.root_size();
        compute_registered(st, matched, reg_props, root_font, vw, vh);

        unit_scope.style = &st;
        unit_scope.rules = &matched;
        // Pass 2a: non-important UA declarations (origin == 0)
        std::string content_expr;
        for (const auto& m : matched) {
            if (m.decl->important || m.origin != 0) continue;
            if (is_done(m.decl->prop_id)) continue;
            if (m.decl->prop_id == PropId::SvgStyle)
                apply_mask_decl(st, parent, m.decl->property, m.decl->value, root_font, vw, vh, &budget);
            else
                apply_rest(st, parent, *m.decl, pfont, &content_expr);
        }

        // Pass 2b: HTML5 §15 Rendering — Presentational Hints (specificity 0, start of author origin)
        if (hints) {
            const std::string_view tag = node->tag;
            // HTML 2.4.4.4: what follows the number is ignored, unless it is a percent sign
            auto parse_html_dim = [&](std::string_view raw, Length& out, bool zero = true) {
                raw = trim_view(raw);
                size_t end = 0;
                while (end < raw.size() && is_ascii_digit(raw[end])) ++end;
                if (end == 0) return false;
                if (end < raw.size() && raw[end] == '.') while (++end < raw.size() && is_ascii_digit(raw[end])) {}
                float v = 0.0f;
                scan_css_number(raw.substr(0, end), v);
                if (v == 0.0f && !zero) return false;
                v = limit_length(v);
                out = end < raw.size() && raw[end] == '%' ? Length::pct(v) : Length::px(v * st.zoom);
                return true;
            };
            if (tag == "svg") { // the attributes of SVG are lengths of CSS or numbers
                const UnitlessScope unitless(true);
                parse_length(node->attr("width"), st.width, st.font_size, root_font, vw, vh);
                parse_length(node->attr("height"), st.height, st.font_size, root_font, vw, vh);
            } else if (tag == "img" || tag == "video" || (tag == "input" && ascii_ieq(node->attr("type"), "image")) ||
                tag == "iframe" || tag == "object" || tag == "embed" ||
                tag == "table" || tag == "td" || tag == "th" || tag == "tr" || tag == "hr" || tag == "col" || tag == "colgroup") {
                const bool zero = tag == "tr" || tag == "hr" || tag[0] != 't' ? !tag.starts_with("col") : false; // tables ignore 0
                parse_html_dim(node->attr("width"), st.width, zero);
                parse_html_dim(node->attr("height"), st.height, zero);
            }
            if (node->has_attr("align")) {
                std::string_view al = trim_view(node->attr("align"));
                if (tag == "img" || tag == "table" || tag == "iframe" || tag == "object" || tag == "embed" ||
                    (tag == "input" && ascii_ieq(node->attr("type"), "image"))) {
                    if (ascii_ieq(al, "left")) st.float_mode = FloatMode::Left;
                    else if (ascii_ieq(al, "right")) st.float_mode = FloatMode::Right;
                    else if (tag == "table" && ascii_ieq(al, "center")) {
                        st.margin.left = Length::auto_len();
                        st.margin.right = Length::auto_len();
                    }
                } else if (tag == "legend") {
                    parse_alignment(al, AlignItems::Auto, true, st.justify_self);
                } else if (tag == "div" || tag == "p" || tag == "h1" || tag == "h2" || tag == "h3" ||
                           tag == "h4" || tag == "h5" || tag == "h6" || tag == "td" || tag == "th" ||
                           tag == "tr" || tag == "thead" || tag == "tbody" || tag == "tfoot" ||
                           tag == "caption" || tag == "hr") {
                    const bool blocks = tag == "div" || tag == "td" || tag == "th" || tag == "tr" || tag == "thead" || tag == "tbody" || tag == "tfoot";
                    if (ascii_ieq(al, "left")) { st.text_align = TextAlign::Left; st.block_align = blocks ? BlockAlign::Left : BlockAlign::None; }
                    else if (ascii_ieq(al, "center") || ascii_ieq(al, "middle")) { st.text_align = TextAlign::Center; st.block_align = blocks ? BlockAlign::Center : BlockAlign::None; }
                    else if (ascii_ieq(al, "right")) { st.text_align = TextAlign::Right; st.block_align = blocks ? BlockAlign::Right : BlockAlign::None; }
                    else if (ascii_ieq(al, "justify")) { st.text_align = TextAlign::Justify; st.block_align = BlockAlign::None; }
                }
            }
            if ((tag == "td" || tag == "th" || tag == "tr" || tag == "thead" || tag == "tbody" || tag == "tfoot") &&
                node->has_attr("valign")) {
                std::string_view va = trim_view(node->attr("valign"));
                if (ascii_ieq(va, "top")) st.vertical_align = VerticalAlign::Top;
                else if (ascii_ieq(va, "middle")) st.vertical_align = VerticalAlign::Middle;
                else if (ascii_ieq(va, "bottom")) st.vertical_align = VerticalAlign::Bottom;
                else if (ascii_ieq(va, "baseline")) st.vertical_align = VerticalAlign::Baseline;
            }
            auto parse_html_color = [&](std::string_view raw, Color& out) -> bool {
                raw = trim_view(raw);
                if (raw.empty()) return false;
                if (parse_css_color_with_current(raw, st.color, out)) return true;
                // HTML5 §2.4.6 legacy hex color without leading '#' (e.g. bgcolor="FFFFFF")
                if ((raw.size() == 6 || raw.size() == 3) && raw[0] != '#') {
                    std::string prefixed;
                    prefixed.reserve(raw.size() + 1);
                    prefixed.push_back('#');
                    prefixed.append(raw);
                    return parse_css_color_with_current(prefixed, st.color, out);
                }
                return false;
            };
            auto set_border = [&](float w, BorderStyle style) {
                w *= st.zoom;
                for (const BorderSide& side : kBorderSides) { st.*side.width = w; st.*side.style = style; }
            };
            auto set_border_color = [&](Color c) {
                for (const BorderSide& side : kBorderSides) st.*side.color = c;
                st.border_color_unset = 0;
            };
            if ((tag == "body" || tag == "table" || tag == "tr" || tag == "td" || tag == "th" ||
                 tag == "thead" || tag == "tbody" || tag == "tfoot") && node->has_attr("bgcolor")) {
                CssColor c;
                if (parse_html_color(node->attr("bgcolor"), c)) st.background = c;
            }
            if (tag == "body") {
                if (node->has_attr("marginwidth")) {
                    parse_html_dim(node->attr("marginwidth"), st.margin.left);
                    st.margin.right = st.margin.left;
                }
                if (node->has_attr("marginheight")) {
                    parse_html_dim(node->attr("marginheight"), st.margin.top);
                    st.margin.bottom = st.margin.top;
                }
                if (node->has_attr("leftmargin")) parse_html_dim(node->attr("leftmargin"), st.margin.left);
                if (node->has_attr("rightmargin")) parse_html_dim(node->attr("rightmargin"), st.margin.right);
                if (node->has_attr("topmargin")) parse_html_dim(node->attr("topmargin"), st.margin.top);
                if (node->has_attr("bottommargin")) parse_html_dim(node->attr("bottommargin"), st.margin.bottom);
            } else if (tag == "font") {
                if (node->has_attr("face")) apply_decl(st, parent, PropId::FontFamily, node->attr("face"), pfont, root_font, vw, vh);
            } else if (tag == "table") {
                if (node->has_attr("cellspacing")) {
                    float cs = 0.0f;
                    if (parse_float(node->attr("cellspacing"), cs) && cs >= 0.0f) st.border_spacing = st.border_spacing_y = cs * st.zoom;
                }
                if (node->has_attr("border")) {
                    float bw = 0.0f;
                    std::string_view bv = trim_view(node->attr("border"));
                    if (!bv.empty() && parse_float(bv, bw) && bw <= 0.0f) set_border(0.0f, BorderStyle::None);
                    else set_border(bw > 0.0f ? bw : 1.0f, BorderStyle::Outset);
                }
                if (Color c; node->has_attr("bordercolor") && parse_html_color(node->attr("bordercolor"), c)) {
                    set_border_color(c);
                    for (const BorderSide& side : kBorderSides) st.*side.style = BorderStyle::Solid;
                }
            } else if (tag == "td" || tag == "th") {
                if (node->has_attr("nowrap")) st.white_space = WhiteSpace::NoWrap;
                // Inherit HTML4 cellpadding & border from enclosing <table>
                const Node* tbl = node->parent;
                for (int up = 0; tbl && up < 3 && tbl->tag != "table"; ++up) tbl = tbl->parent;
                if (tbl && tbl->tag == "table") {
                    if (tbl->has_attr("cellpadding")) {
                        Length cp;
                        if (parse_html_dim(tbl->attr("cellpadding"), cp))
                            st.padding.top = st.padding.right = st.padding.bottom = st.padding.left = cp;
                    }
                    if (tbl->has_attr("border")) {
                        float bw = 0.0f;
                        std::string_view bv = trim_view(tbl->attr("border"));
                        if (bv.empty() || (parse_float(bv, bw) && bw > 0.0f)) {
                            set_border(1.0f, tbl->has_attr("bordercolor") ? BorderStyle::Solid : BorderStyle::Inset);
                            if (parent) set_border_color(parent->border_top_color);
                        }
                    }
                }
            } else if (tag == "img") {
                if (node->has_attr("hspace")) {
                    parse_html_dim(node->attr("hspace"), st.margin.left);
                    st.margin.right = st.margin.left;
                }
                if (node->has_attr("vspace")) {
                    parse_html_dim(node->attr("vspace"), st.margin.top);
                    st.margin.bottom = st.margin.top;
                }
                if (node->has_attr("border")) {
                    float bw = 0.0f;
                    if (parse_float(node->attr("border"), bw) && bw >= 0.0f) {
                        set_border(bw, BorderStyle::Solid);
                    }
                }
            } else if (tag == "iframe") {
                float w = 1.0f;
                const std::string_view v = trim_view(node->attr("frameborder"));
                if (node->has_attr("frameborder") && (!parse_float(v, w) || w == 0.0f)) set_border(0.0f, BorderStyle::Inset);
            } else if (tag == "hr") {
                if (node->has_attr("noshade") || node->has_attr("color")) for (const BorderSide& side : kBorderSides) st.*side.style = BorderStyle::Solid;
                if (Color c; node->has_attr("color") && parse_html_color(node->attr("color"), c)) set_border_color(c);
                else if (node->has_attr("noshade")) st.background = Color::rgb(128, 128, 128);
                if (float size = 0.0f; node->has_attr("size") && scan_css_number(trim_view(node->attr("size")), size) > 0) { // HTML 15.3.7: with both lines
                    st.height = Length::px(std::max(0.0f, size - 2.0f) * st.zoom);
                    if (size <= 1.0f) st.border_bottom = 0.0f;
                }
                if (node->has_attr("color")) { Color c; if (parse_html_color(node->attr("color"), c)) st.background = c; }
            } else if (tag == "br" && node->has_attr("clear")) {
                std::string_view cl = trim_view(node->attr("clear"));
                if (ascii_ieq(cl, "left")) st.clear_mode = ClearMode::Left;
                else if (ascii_ieq(cl, "right")) st.clear_mode = ClearMode::Right;
                else if (ascii_ieq(cl, "all") || ascii_ieq(cl, "both")) st.clear_mode = ClearMode::Both;
            }
        }

        // Pass 2c: author, inline, and !important declarations
        for (const auto& m : matched) {
            if (!m.decl->important && m.origin == 0) continue;
            if (is_done(m.decl->prop_id)) continue;
            if (m.decl->prop_id == PropId::SvgStyle)
                apply_mask_decl(st, parent, m.decl->property, m.decl->value, root_font, vw, vh, &budget);
            else
                apply_rest(st, parent, *m.decl, pfont, &content_expr);
        }
        if (node->tag == "table" && st.block_align != BlockAlign::None) { // stays outside of the table
            st.text_align = TextAlign::Start;
            st.block_align = BlockAlign::None;
        }
        // CSS Overflow L3 §3.1: computed values of overflow-x/overflow-y.
        auto finalize_overflow = [](ComputedStyle& s) {
            auto is_scroll_val = [](Overflow ov) {
                return ov == Overflow::Hidden || ov == Overflow::Scroll || ov == Overflow::Auto;
            };
            if (is_scroll_val(s.overflow_x) || is_scroll_val(s.overflow_y)) {
                if (s.overflow_x == Overflow::Visible) s.overflow_x = Overflow::Auto;
                else if (s.overflow_x == Overflow::Clip) s.overflow_x = Overflow::Hidden;
                if (s.overflow_y == Overflow::Visible) s.overflow_y = Overflow::Auto;
                else if (s.overflow_y == Overflow::Clip) s.overflow_y = Overflow::Hidden;
            }
            s.overflow = (s.overflow_x != Overflow::Visible) ? s.overflow_x : s.overflow_y;
            if (s.skips_contents_by_display()) { // CSS Containment 2 4: layout, style and paint containment
                s.contain_layout = s.isolate = s.flat_group = true;
                if (s.overflow == Overflow::Visible) s.overflow = Overflow::Clip;
            }
            const std::string* c = s.contain_layout ? s.svg.find("contain") : nullptr;
            if (!c) return;
            if (s.display == Display::TableRow || s.display == Display::TableRowGroup) { // CSS Containment 2 3: not for these
                const std::string* own = s.svg.find("isolation");
                s.contain_layout = false;
                s.isolate = s.flat_group = own && *own == "isolate";
            } else if (s.overflow == Overflow::Visible && (*c == "strict" || *c == "content" || c->find("paint") != std::string::npos)) {
                s.overflow = Overflow::Clip; // 3.5: paint containment clips as well, the computed overflow stays
            }
        };
        // The boxes of 2009 (css-flexbox of 23 July 2009): flex boxes that obey these old properties only.
        // A vertical one with -webkit-line-clamp is a block, and only there lines are clamped (CSS Overflow 4, appendix A)
        auto finalize_old_box = [&](ComputedStyle& s, const ComputedStyle* around) {
            const auto is_old = [](const ComputedStyle& b) {
                const std::string* shown = b.svg.find("display");
                return shown && shown->starts_with("-webkit-");
            };
            const auto said = [&](std::string_view name) {
                const std::string* v = s.svg.find(name);
                return v ? std::string_view(*v) : svg_initial_value(name);
            };
            if (around && is_old(*around) && !around->clamps_lines) {
                float flex = 0.0f;
                if (const std::string_view v = said("-webkit-box-flex"); v != "0") parse_number(v, flex);
                s.flex_grow = s.flex_shrink = flex;
                s.order = 1;
                parse_integer(said("-webkit-box-ordinal-group"), s.order);
                s.align_self = AlignItems::Auto;
                for (Length* l : {&s.min_width, &s.min_height}) if (l->is_auto()) *l = Length::px(0); // no automatic minimum
            }
            if (!is_old(s)) return;
            const std::string_view orient = said("-webkit-box-orient"), align = said("-webkit-box-align"), pack = said("-webkit-box-pack");
            const bool column = orient == "vertical" || orient == "block-axis", reverse = said("-webkit-box-direction") == "reverse";
            if (column && s.line_clamp > 0) {
                const bool in_line = *s.svg.find("display") == "-webkit-inline-box";
                s.display = in_line ? Display::InlineBlock : Display::Block;
                s.flow_root = s.clamps_lines = true;
                const std::string root = "flow-root";
                s.svg.set("display", in_line ? nullptr : &root);
                return;
            }
            s.flex_dir = column ? (reverse ? FlexDir::ColumnReverse : FlexDir::Column) : reverse ? FlexDir::RowReverse : FlexDir::Row;
            s.flex_wrap = FlexWrap::NoWrap;
            s.justify_content = pack == "center" ? JustifyContent::Center : pack == "end" ? JustifyContent::FlexEnd : pack == "justify" ? JustifyContent::SpaceBetween : JustifyContent::FlexStart;
            s.align_items = align == "center" ? AlignItems::Center : align == "start" ? AlignItems::FlexStart : align == "end" ? AlignItems::FlexEnd : align == "baseline" ? AlignItems::Baseline : AlignItems::Stretch;
        };
        const auto system_frame = [](const ComputedStyle& s, const std::vector<MatchedDecl>& decls, bool background) {
            return !s.appearance_none && std::none_of(decls.begin(), decls.end(), [&](const MatchedDecl& m) { return m.origin != 0 && is_frame_prop(m.decl->prop_id, background); });
        };
        if (has_native_frame(*node)) {
            const bool lines = node->tag == "hr" || node->tag == "iframe";
            st.native_frame = system_frame(st, matched, !lines);
        }
        // No frame of the page around these
        if (node->tag == "input" && !st.appearance_none && (ascii_ieq(node->attr("type"), "checkbox") || ascii_ieq(node->attr("type"), "radio"))) {
            st.padding = {};
            st.border_top_style = st.border_right_style = st.border_bottom_style = st.border_left_style = BorderStyle::None;
            st.box_sizing = BoxSizing::BorderBox;
        }
        // CSS Position 4 4.1
        if (node->top_layer && st.position != Position::Fixed) st.position = Position::Absolute;
        finalize_borders(st, env);
        finalize_overflow(st);
        finalize_old_box(st, parent);
        finalize_line_height(st);
        finalize_clip(st);
        finalize_font_list(st, env);
        set_animation_tree(st, matched);
        // CSS View Transitions 1, 2.1.1; the document element has a group of its own anyway
        if (st.transition_name && !st.transition_name->name.empty() && !node->is_document_element()) st.isolate = st.flat_group = true;
        if (st.anchor && !st.anchor->tries.empty()) set_position_tries(st, matched);
        if (!apart && st.in_svg && (node->tag == "text" || node->tag == "tspan" || node->tag == "textpath" || node->tag == "a")) {
            if (const SvgFont font(st); !node->svg_font || !node->svg_font->same(font)) {
                node->svg_font = std::make_shared<const SvgFont>(font);
                if (node->owner_doc) node->owner_doc->svg_changed(node);
            }
        }
        if (!apart && (node->svg_mask || (svg_part && st.mask))) note_svg_mask(*node, st, svg_part);
        const bool has_box = st.display != Display::None || boxless_too;
        if (has_box && !sprites && !apart) {
            if (rule_index.has_counters || !st.counters->reset.empty() || !st.counters->increment.empty() || !st.counters->set.empty())
                apply_counters(st, counters, parent_saves);
            if (!content_expr.empty())
                set_content(content_expr, node, st, root_font, nullptr);
            static constexpr std::array<std::string_view, 12> kOwnContent = {"img", "svg", "video", "audio", "canvas", "iframe", "object", "embed", "input", "button", "select", "textarea"};
            if (node->tag != "object" && node->tag != "embed" && !transition_part) node->shows_image = st.content_image() && !st.in_svg && std::find(kOwnContent.begin(), kOwnContent.end(), node->tag) == kOwnContent.end();
            node->shows_alt = show_missing_picture(*node, st, parent);
        }
        if ((has_box || stays_shown(st)) && !sprites) {
            const ComputedStyle& own = apart ? *apart->own : st;
            if (!rule_index.universal_pseudo.empty()) eval_bucket(rule_index.universal_pseudo);
            // The element itself is a container for them
            unit_scope.own = &own;
            for (size_t i = 0; i < kStyledPseudos; ++i) {
                auto& hits = scratch.hits_pseudo[i];
                const auto show = [&](std::vector<RuleHit>& of, const TreeRules& tree, uint32_t context) {
                    of.erase(std::remove_if(of.begin(), of.end(), [&](const auto& h) { return !in_containers(node, &own, (*tree.sheets)[h.sheet_idx]->rules[h.rule_idx].containers, root_font); }), of.end());
                    emit_hits(of, matched_pseudo[i], tree, context);
                };
                show(hits, rules, MatchedDecl::kOwnTree);
                for (PartHits& part : parts) show(part.pseudo[i], part.tree, part.context);
            }

            auto build_pseudo = [&](PseudoElement pe) -> std::shared_ptr<ComputedStyle> {
                auto& pdecls = matched_pseudo[pseudo_index(pe)];
                const bool keep = boxless_too && (pe == PseudoElement::Before || pe == PseudoElement::After);
                if (pdecls.empty() && !keep) return nullptr;
                sort_decls(pdecls);
                const std::string_view pseudo_reset = undo_reverted(pdecls);
                auto ps = std::make_shared<ComputedStyle>();
                ps->min_width = Length::auto_len();
                ps->min_height = Length::auto_len();
                inherit_style(*ps, own);
                if (pe == PseudoElement::Placeholder) ps->color = kPlaceholderColor;
                if (pe == PseudoElement::Marker) ps->white_space = WhiteSpace::Pre, ps->text_transform = TextTransform::None;
                ps->custom_props = inherit_custom_props(&own, root_custom_props);
                begin_borders(*ps);
                start_over(*ps, &own, pseudo_reset);
                const size_t part = part_of(pe);
                resolve_custom_props(*ps, &own, pdecls, reg_props, root_font, vw, vh, budget, custom_memo, part ? animated_of(part) : nullptr);
                const std::unique_ptr<ComputedStyle> own_zoomed = enter_zoom(*ps, &own, pdecls);
                const ComputedStyle* const from = own_zoomed ? own_zoomed.get() : &own;
                const LengthScale use_own_zoom(ps->zoom);
                ContainerUnits units = unit_scope;
                units.style = ps.get();
                units.parent = from;
                units.rules = &pdecls;
                const ContainerUnitsScope use_own_units(&units);
                float own_font = from->font_size;
                const DarkScheme use_own_scheme(set_scheme(*ps, from, pdecls, ascii_ieq(pseudo_reset, "initial")));
                select_mono(*ps, pdecls, own_font);
                for (const auto& m : pdecls) {
                    if (is_pass1(m.decl->prop_id))
                        apply_decl(*ps, from, m.decl->prop_id, m.decl->value, own_font, root_font, vw, vh, nullptr, &budget);
                }
                compute_registered(*ps, pdecls, reg_props, root_font, vw, vh);
                std::string pcontent_expr;
                for (const auto& m : pdecls) {
                    if (is_done(m.decl->prop_id)) continue;
                    if (m.decl->prop_id == PropId::SvgStyle)
                        apply_mask_decl(*ps, from, m.decl->property, m.decl->value, root_font, vw, vh, &budget);
                    else
                        apply_rest(*ps, from, *m.decl, own_font, &pcontent_expr);
                }
                finalize_borders(*ps, env);
                finalize_overflow(*ps);
                finalize_old_box(*ps, &own);
                finalize_line_height(*ps);
                finalize_clip(*ps);
                finalize_font_list(*ps, env);
                set_animation_tree(*ps, pdecls);
                if (ps->display == Display::Inline && node->tag == "input" && ascii_ieq(node->attr("type"), "range")) ps->display = Display::InlineBlock; // beside the track
                if (pe == PseudoElement::FileButton) ps->native_frame = system_frame(*ps, pdecls, true);
                if (apart) return ps;
                if (pe == PseudoElement::Marker) {
                    set_content(pcontent_expr, node, *ps, root_font, &ComputedStyle::marker_style);
                    ps->display = ascii_ieq(trim_view(pcontent_expr), "none") ? Display::None : Display::Inline;
                }
                if (pe != PseudoElement::Before && pe != PseudoElement::After) return ps;
                if (ps->display == Display::None && !keep && !stays_shown(*ps)) return nullptr;
                const auto place = pe == PseudoElement::Before ? &ComputedStyle::before_style : &ComputedStyle::after_style;
                if (ps->display != Display::None && has_box && (rule_index.has_counters || !ps->counters->reset.empty() || !ps->counters->increment.empty() || !ps->counters->set.empty())) {
                    std::vector<CounterSave> pseudo_saves;
                    apply_counters(*ps, counters, pseudo_saves);
                    if (!pcontent_expr.empty())
                        set_content(pcontent_expr, node, *ps, root_font, place);
                    if (!pseudo_saves.empty()) restore_counters(counters, pseudo_saves);
                } else if (!pcontent_expr.empty()) {
                    set_content(pcontent_expr, node, *ps, root_font, place);
                }
                return ps->has_content || keep ? ps : nullptr;
            };
            const auto set_pseudo = [&](auto part, PseudoElement pe) { if (auto ps = build_pseudo(pe)) st.pseudos.edit().*part = std::move(ps); };
            if (node->tag == "input" || node->tag == "textarea") set_pseudo(&PseudoStyles::placeholder, PseudoElement::Placeholder);
            set_pseudo(&PseudoStyles::first_letter, PseudoElement::FirstLetter);
            if (own.display == Display::ListItem) st.marker_style = build_pseudo(PseudoElement::Marker);
            if (node->top_layer) set_pseudo(&PseudoStyles::backdrop, PseudoElement::Backdrop);
            if (node->tag == "input" && ascii_ieq(node->attr("type"), "file")) set_pseudo(&PseudoStyles::file_button, PseudoElement::FileButton);
            if (const auto bar = st.scrollbar_colors || st.scrollbar_width != ScrollbarWidth::Auto ? nullptr : build_pseudo(PseudoElement::Scrollbar)) { // the standard has precedence
                const auto none = [](const Length& l) { return !l.is_auto() && l.value == 0.0f; };
                st.scrollbar_hidden = bar->display == Display::None || none(bar->width) || none(bar->height);
            }
            st.before_style = build_pseudo(PseudoElement::Before);
            const int inside = counters.quotes;
            st.after_style = build_pseudo(PseudoElement::After);
            quotes_after = std::exchange(counters.quotes, inside);
        }
        matched.clear();
        for (auto& m : matched_pseudo) m.clear();
    } else if (node->is_document()) {
        st.display = Display::Block;
    }

    if (apart) {
        apart->out = std::move(st);
        return;
    }
    if (starting && starting_rules && !sprites && st.display != Display::None) {
        // For the parts with a transition that were not shown
        bool fresh[kStyleParts] = {}, any = false;
        for (size_t i = 0; i < kStyleParts; ++i) {
            const ComputedStyle* const s = part_style(st, i);
            any |= fresh[i] = s && s->transition.p && s->display != Display::None && !starting->shown(node, i, out);
        }
        if (any) {
            Apart from{{}, &st, true};
            apart = &from;
            style_node(node, parent, outer_root_font, rules, parent_saves, above, slotted_chain, sib_info);
            apart = nullptr;
            for (size_t i = 1; i < kStyleParts; ++i) if (!fresh[i]) set_part_style(from.out, i, nullptr);
            starting->of.insert_or_assign(node, StartingStyle{std::move(from.out), fresh[kElement]});
        }
    }

    if (sprites) {
        const ComputedStyle* own = &sprite_styles.emplace_back(std::move(st));
        if (!node->children.empty())
            push_children(node, own, node->children, rules, root_font, above, false);
        return;
    }

    if (st.container_type != ContainerType::Normal) node->owner_doc->has_containers = true;
    if (st.content_visibility == ContentVisibility::Auto) node->owner_doc->has_auto_content = true;
    if (st.zoom != 1.0f) node->owner_doc->has_zoom = true;
    if (st.scroll && (st.scroll->snap_x || st.scroll->snap_y)) node->owner_doc->has_snap = true;
    const auto at = out.find(node);
    const bool fresh = at == out.end();
    const StyleRef old_style = fresh ? StyleRef() : at.ref();
    if (before_replace && *before_replace) (*before_replace)(node, fresh ? nullptr : &*old_style, &st);
    if (rule_index.has_counters && !counters_touched) {
        auto uses = [](const ComputedStyle& s) {
            auto own = [](const ComputedStyle* c) { return c && !(c->counters->reset.empty() && c->counters->increment.empty() && c->counters->set.empty()); };
            return own(&s) || own(s.before_style.get()) || own(s.after_style.get());
        };
        counters_touched = uses(st) || uses(old_style);
        if (counters_touched) node->owner_doc->orders_content = true;
    }
    if (!fresh && st.display == Display::None && (old_style->display != Display::None || !node->not_shown)) { // a transition may have shown it
        // Nothing below has a style any more
        walk_nodes(node, true, [&](const Node* n) {
            const auto old = n != node ? out.find(n) : out.end();
            if (old == out.end()) return;
            if (before_replace && *before_replace) (*before_replace)(n, &old->second, nullptr);
            out.erase(n);
        });
    }
    const ComputedStyle* self_st = &out.set(node, std::move(st));
    node->not_shown = self_st->display == Display::None;
    node->left_page = false;
    went_below = !alone || fresh || gives_else(*old_style, *self_st, node->gives_all);
    if (self_st->display == Display::None && !hidden_too) { // nothing below gets a style
        style_sprites(node, root_font, rules);
        return;
    }
    // Beside its children: the pseudo-elements of a view transition
    const auto push_transition = [&] {
        if (node->is_document_element() && node->owner_doc && node->owner_doc->transition_root()) push_children(node, self_st, node->owner_doc->transition->holder->children, rules, root_font, nullptr, false);
    };
    if (!went_below) {
        counters.quotes = quotes_after;
        push_transition();
        if (kids) {
            push_children(node, self_st, node->children, rules, root_font, above, false);
            stack.back().only_dirty = true;
        }
        return;
    }
    const size_t outer_frames = stack.size();

    push_transition();
    if (!node->children.empty())
        push_children(node, self_st, node->children, rules, root_font, above, node->shadow_root != nullptr);
    if (node->shadow_root) {
        std::vector<const Stylesheet*> scoped;
        scoped.reserve(1 + own_shadow_sheets.size());
        if (!sheets.empty()) scoped.push_back(sheets[0]); // UA stylesheet
        for (const Stylesheet* ss : own_shadow_sheets) scoped.push_back(ss);
        const ShadowCompiled& sc = get_or_build_shadow_compiled(scoped, shadow_rule_cache);
        // Shadow tree ancestors start at the shadow host itself; it is styled before the light children.
        const TreeRules inside = tree_rules[node] = {&sc.key_sheets, &sc.ranks, &sc.index, node};
        push_children(node, self_st, node->shadow_root->children, inside, root_font, nullptr, false);
    }
    if (stack.size() > outer_frames) stack[outer_frames].quotes_after = quotes_after;
    else counters.quotes = quotes_after;
}

void StyleWalker::push_children(const Node* node, const ComputedStyle* st, const decltype(Node::children)& list,
                                const TreeRules& rules, float root_font, const AncestorFilterPtr& above, bool check_slots) {
    WalkFrame f;
    f.node = node;
    f.style = st;
    f.list = &list;
    f.rules = rules;
    f.root_font = root_font;
    f.check_slots = check_slots;
    for (const auto& ch : list)
        if (ch->is_element()) ++f.total_elems;
    if (f.total_elems > 0) f.filter = filter_below(above, node);
    if (rules.index->has_nth_of_type && f.total_elems > 1) {
        f.tag_counts = std::make_unique<TagCounters>();
        for (const auto& ch : list)
            if (ch->is_element()) f.tag_counts->add_total(ch->tag);
    }
    stack.push_back(std::move(f));
}

void StyleWalker::style_sprites(const Node* root, float root_font, const TreeRules& rules) {
    std::vector<const Node*> svgs;
    walk_nodes(root, false, [&](const Node* n) {
        if (n->tag != "svg" || !n->is_element()) return;
        bool ids = false;
        walk_nodes(n, false, [&](const Node* part) { ids = ids || (part != n && !part->id_attr().empty()); });
        if (ids) svgs.push_back(n);
    });
    if (svgs.empty()) return;
    std::vector<WalkFrame> outer = std::move(stack);
    stack.clear();
    const Node* done = nullptr;
    for (const Node* svg : svgs) {
        // One inside of another is styled already
        bool nested = false;
        for (const Node* p = svg->parent; p && !nested; p = p->parent) nested = p == done;
        if (nested) continue;
        done = svg;
        auto filter = std::make_shared<AncestorFilter>();
        for (const Node* p = style_parent(svg); p && p != rules.shadow_host; p = style_parent(p)) filter->add(p);
        if (rules.shadow_host) filter->add(rules.shadow_host);
        sprites = true;
        run(svg, nullptr, root_font, rules, filter, nullptr);
        sprites = false;
        sprite_styles.clear();
    }
    stack = std::move(outer);
}

void StyleWalker::run(const Node* root, const ComputedStyle* parent, float root_font, const TreeRules& rules,
                      const AncestorFilterPtr& above, const SiblingInfo* sib_info) {
    std::vector<CounterSave> root_saves;
    style_node(root, parent, root_font, rules, root_saves, above, nullptr, sib_info);
    const bool below = went_below;
    run_stack();
    went_below = below;
}

void StyleWalker::run_kids(const Node* parent, const ComputedStyle* st, float root_font, const TreeRules& rules, const AncestorFilterPtr& above) {
    push_children(parent, st, parent->children, rules, root_font, above, false);
    stack.back().only_dirty = true;
    run_stack();
}

void StyleWalker::run_stack() {
    while (!stack.empty()) {
        WalkFrame& f = stack.back();
        if (f.next == f.list->size()) {
            if (!f.saves.empty()) restore_counters(counters, f.saves);
            if (f.quotes_after >= 0) counters.quotes = f.quotes_after;
            stack.pop_back();
            continue;
        }
        const Node* ch = (*f.list)[f.next++].get();
        if (!ch->is_element() && !ch->is_document()) {
            if (ch->dirty_style_subtree) const_cast<Node*>(ch)->dirty_style_subtree = false;
            continue;
        }
        SiblingInfo sinfo;
        if (ch->is_element()) {
            sinfo.node = ch;
            sinfo.elem_index = ++f.elem_idx;
            sinfo.total_elems = f.total_elems;
            if (f.tag_counts) f.tag_counts->next_seen(ch->tag, sinfo.of_type_index, sinfo.total_of_type);
        }
        if (f.only_dirty) {
            if (!ch->dirty_style_subtree && !ch->place_matters && !ch->place_matters_below) continue;
            self_only = !ch->dirty_style_subtree && !ch->place_matters_below;
            if (restyled) restyled->push_back({const_cast<Node*>(ch), true});
        }
        std::vector<SlotProjection> slot_chain;
        const ComputedStyle* parent_st = f.style;
        if (f.check_slots) {
            // WHATWG DOM §4.2.2.3: follow multi-level <slot> forwarding chain across nested shadow roots
            const Node* cur_host = f.node;
            const Node* cur_child = ch;
            for (int depth = 0; depth < 16; ++depth) {
                const Node* slot = find_assigned_slot(cur_host, cur_child);
                if (!slot) break;
                slot_chain.push_back({slot, cur_host});
                const Node* sp = slot->parent;
                if (!sp || !sp->is_element() || !sp->shadow_root) break;
                cur_host = sp;
                cur_child = slot;
            }
            // CSS Scoping L1: slotted nodes inherit styles & custom properties from their innermost flat-tree parent (<slot>)
            for (size_t si = slot_chain.size(); si > 0; --si) {
                auto sit = out.find(slot_chain[si - 1].slot_node);
                if (sit != out.end()) {
                    parent_st = &sit->second;
                    break;
                }
            }
        }
        // style_node() may grow the stack and move the frame, so the counter saves travel separately.
        std::vector<CounterSave> saves = std::move(f.saves);
        const TreeRules child_rules = f.rules;
        const AncestorFilterPtr filter = f.filter;
        const size_t self = stack.size() - 1;
        style_node(ch, parent_st, f.root_font, child_rules, saves, filter,
                   slot_chain.empty() ? nullptr : &slot_chain, sinfo.node ? &sinfo : nullptr);
        stack[self].saves = std::move(saves);
    }
}

// CSS Values 4 6.1.3: 1lh of the element, wherever its line height is declared
[[gnu::noinline]] float line_unit(float font_px, float root_px, float vw, float vh) {
    const ContainerUnits* u = g_container_units;
    auto probe = std::make_unique<ComputedStyle>();
    if (u && u->parent) {
        probe->line_height = u->parent->line_height;
        probe->line_height_px = u->parent->line_height_px;
    }
    if (u && u->style) probe->custom_props = u->style->custom_props;
    probe->font_size = font_px;
    for (size_t i = 0; u && u->rules && i < u->rules->size(); ++i) {
        const Declaration& d = *(*u->rules)[i].decl;
        if (d.prop_id != PropId::LineHeight && d.prop_id != PropId::Font) continue;
        apply_decl(*probe, u->parent, d.prop_id, d.value, font_px, root_px, vw, vh);
        probe->font_size = font_px;
    }
    return probe->line_height_px >= 0.0f ? probe->line_height_px : font_px * (probe->line_height >= 0.0f ? probe->line_height : kLineHeightGuess);
}

// CSS Values 4 6.1.1: in the font of the element, wherever it is declared
[[gnu::noinline]] bool glyph_units(float font_px, float root_px, float vw, float vh, GlyphUnits& out) {
    if (!g_unit_font || !g_unit_font->env->glyphs) return false;
    const ContainerUnits* u = g_container_units;
    auto probe = std::make_unique<ComputedStyle>();
    if (g_unit_font->style) {
        inherit_style(*probe, *g_unit_font->style);
    } else if (u) {
        if (u->parent) inherit_style(*probe, *u->parent);
        if (u->style) probe->custom_props = u->style->custom_props;
        for (size_t i = 0; u->rules && i < u->rules->size(); ++i) {
            const Declaration& d = *(*u->rules)[i].decl;
            using P = PropId;
            const P p = d.prop_id;
            if (p == P::Font || p == P::FontFamily || p == P::FontWeight || p == P::FontStyle || p == P::FontStretch || p == P::FontVariationSettings || p == P::FontOpticalSizing)
                apply_decl(*probe, u->parent, p, d.value, font_px, root_px, vw, vh);
        }
    }
    probe->font_size = font_px;
    finalize_font_list(*probe, *g_unit_font->env);
    out = g_unit_font->env->glyphs->of(*probe);
    return true;
}

} // namespace

void font_lengths_in_px(ComputedStyle& st) {
    const auto in_px = [&](Length& l) { if (l.unit == Length::Unit::Em) l = Length::px(l.value * st.font_size); };
    each_length(st, in_px);
    for (Length* l : {&st.transform_origin_x, &st.transform_origin_y, &st.perspective_origin_x, &st.perspective_origin_y}) in_px(*l);
    for (FillStyleRef* fill : {&st.bg, &st.mask}) {
        if (!fill->p) continue;
        FillStyle own = *fill->p;
        for (std::vector<Length>* list : {&own.pos_x, &own.pos_y}) for (Length& l : *list) in_px(l);
        for (FillSize& size : own.sizes) in_px(size.w), in_px(size.h);
        if (!(own == *fill->p)) fill->p = std::make_shared<const FillStyle>(std::move(own));
    }
}

// CSS Content 3: strings and attributes that follow each other are one string, the other functions stay
std::string content_text(const ComputedStyle& st, const Node* node) {
    if (!st.written_content) return css_string_text(st.content);
    const std::string_view v = *st.written_content;
    std::string out, text;
    size_t part = 0;
    bool has_text = false;
    const auto add = [&](std::string_view part) { out.append(out.empty() ? "" : " ").append(part); };
    const auto end_text = [&] {
        if (std::exchange(has_text, false)) add(css_string_text(std::exchange(text, {})));
    };
    for (size_t i = 0; i < v.size();) {
        const std::string_view rest = v.substr(i);
        if (is_ascii_space(v[i])) {
            ++i;
        } else if (v[i] == '"' || v[i] == '\'') {
            size_t end = 1;
            while (end < rest.size() && rest[end] != v[i]) end += rest[end] == '\\' ? 2 : 1;
            end = std::min(end, rest.size());
            text += unescape_css_string(rest.substr(1, end - 1));
            has_text = true;
            i += end + 1;
        } else if (v[i] == '/') {
            end_text();
            add("/");
            ++i;
        } else {
            const size_t name_end = std::min(rest.size(), rest.find_first_of(" \t\n\f\r\"'/("));
            const std::string name = ascii_lower(rest.substr(0, name_end));
            const size_t len = name_end < rest.size() && rest[name_end] == '(' ? function_length(rest) : name_end;
            i += std::max<size_t>(len, 1);
            if (len > name_end && name == "attr") {
                text += attr_text(rest, len, node);
                has_text = true;
                continue;
            }
            end_text();
            if (len == name_end) {
                add(name);
            } else if (name == "url") {
                add("url(" + css_string_text(extract_css_url(rest.substr(0, len))) + ")");
            } else if (is_gradient(rest) && st.content_parts) {
                while (part < st.content_parts->size() && !(*st.content_parts)[part].fill) ++part;
                if (part < st.content_parts->size()) add(gradient_text((*st.content_parts)[part++].fill->images[0].gradient, st.font_size));
            } else if (name == "counter" || name == "counters") {
                const auto args = split_top_level(rest.substr(name_end + 1, len - name_end - 2), ',');
                const size_t style = name == "counter" ? 1 : 2;
                const std::string between = style == 2 && args.size() > 1 ? std::string(trim_view(args[1])) : std::string();
                const std::string shown = between.size() > 1 ? unescape_css_string(std::string_view(between).substr(1, between.size() - 2)) : std::string();
                std::string one = shown.empty() ? "counter(" : "counters(";
                if (!args.empty()) one += trim_view(args[0]);
                if (!shown.empty()) one += ", " + css_string_text(shown);
                if (const std::string_view type = args.size() > style ? trim_view(args[style]) : std::string_view(); !type.empty() && !ascii_ieq(type, "decimal")) one.append(", ").append(type);
                add(one + ")");
            } else {
                add(rest.substr(0, len));
            }
        }
    }
    end_text();
    return out;
}

bool shows_missing_icon(const ComputedStyle& st) { return st.content_parts && !st.content_parts->empty() && st.content_parts->front().url == kNoPicture; }

ComputedStyle style_without_rules(const ComputedStyle& parent) {
    ComputedStyle st;
    inherit_style(st, parent);
    st.custom_props = parent.custom_props;
    st.border_color_unset = 15 | kOutlineColorUnset;
    return st;
}

// All inherited properties but the custom ones
void inherit_style(ComputedStyle& st, const ComputedStyle& from) {
    st.color = from.color;
    st.svg_fill = from.svg_fill;
    st.svg_fill_current = from.svg_fill_current;
    st.svg = from.svg.inherited();
    st.zoom = from.zoom;
    st.font_size = from.font_size;
    st.font_size_absolute = from.font_size_absolute;
    st.font_mono_only = from.font_mono_only;
    st.font_weight = from.font_weight;
    st.font_italic = from.font_italic;
    st.font_family = from.font_family;
    st.font_families = from.font_families;
    st.line_height = from.line_height;
    st.line_height_px = from.line_height_px;
    st.text_align = from.text_align;
    st.text_align_last = from.text_align_last;
    st.block_align = from.block_align;
    st.border_collapse = from.border_collapse;
    st.border_spacing = from.border_spacing;
    st.border_spacing_y = from.border_spacing_y;
    st.text_transform = from.text_transform;
    st.text_indent = from.text_indent;
    st.tab_size = from.tab_size;
    st.tab_size_px = from.tab_size_px;
    st.caption_below = from.caption_below;
    st.underline_offset = from.underline_offset;
    st.skip_ink = from.skip_ink;
    st.color_scheme = from.color_scheme;
    st.dark = from.dark;
    st.text_ink = from.text_ink;
    st.text_box_edge = from.text_box_edge;
    st.white_space = from.white_space;
    st.text_balance = from.text_balance;
    st.letter_spacing = from.letter_spacing;
    st.word_spacing = from.word_spacing;
    st.no_ligatures = from.no_ligatures;
    st.font_ligatures = from.font_ligatures;
    st.no_synthesis = from.no_synthesis;
    st.font_numeric = from.font_numeric;
    st.font_caps = from.font_caps;
    st.font_east_asian = from.font_east_asian;
    st.font_kerning = from.font_kerning;
    st.font_features = from.font_features;
    st.font_axes = from.font_axes;
    st.word_break = from.word_break;
    st.overflow_wrap = from.overflow_wrap;
    st.direction = from.direction;
    st.writing_mode = from.writing_mode;
    st.visible = from.visible;
    st.pointer_events_none = from.pointer_events_none;
    st.list_style = from.list_style;
    st.list_style_inside = from.list_style_inside;
    st.list_string = from.list_string;
    st.list_image = from.list_image;
    st.quotes = from.quotes;
    st.hyphens = from.hyphens;
    st.hyphen = from.hyphen;
    st.scrollbar_colors = from.scrollbar_colors;
    st.hide_empty_cells = from.hide_empty_cells;
}

std::string color_scheme_text(std::string_view val) {
    std::string out;
    const auto words = split_css_tokens(val);
    bool only = false;
    for (size_t i = 0; i < words.size(); ++i) {
        const std::string w = ascii_lower(words[i]);
        if (w == "only" && !only && words.size() > 1 && (i == 0 || i + 1 == words.size())) { only = true; continue; }
        if (w == "normal" && words.size() == 1) return w;
        const bool name = !w.empty() && std::all_of(w.begin(), w.end(), [](char c) { return is_ascii_alpha(c) || is_ascii_digit(c) || c == '-' || c == '_' || (c & 0x80); }) && !is_ascii_digit(w[0]);
        if (!name || w == "only" || w == "normal" || w == "default" || w == "initial" || w == "inherit" || w == "unset" || w == "revert" || w == "revert-layer") return {};
        out += (out.empty() ? "" : " ") + (w == "light" || w == "dark" ? w : std::string(words[i]));
    }
    return only ? out + " only" : out;
}

constexpr std::pair<const char*, uint8_t> kSynthNames[] = {{"weight", kSynthWeight}, {"style", kSynthStyle}, {"small-caps", kSynthSmallCaps}};

bool parse_font_synthesis(std::string_view val, uint8_t& off) {
    off = kSynthWeight | kSynthStyle | kSynthSmallCaps;
    if (ascii_ieq(val, "none")) return true;
    const auto words = split_css_tokens(val);
    for (std::string_view w : words) {
        uint8_t bit = 0;
        for (const auto& [name, b] : kSynthNames) if (ascii_ieq(w, name)) bit = b;
        if (!(off & bit)) return false;
        off = static_cast<uint8_t>(off & ~bit);
    }
    return !words.empty();
}

static constexpr std::pair<std::string_view, float> kFontStretch[] = {
    {"ultra-condensed", 50.0f}, {"extra-condensed", 62.5f}, {"condensed", 75.0f}, {"semi-condensed", 87.5f}, {"normal", 100.0f},
    {"semi-expanded", 112.5f}, {"expanded", 125.0f}, {"extra-expanded", 150.0f}, {"ultra-expanded", 200.0f}};

std::string_view font_stretch_word(float percent) {
    for (const auto& [name, v] : kFontStretch) if (v == percent) return name;
    return {};
}

bool parse_font_stretch(std::string_view val, float& percent) {
    for (const auto& [name, v] : kFontStretch) if (ascii_ieq(val, name)) { percent = v; return true; }
    Length l;
    if (!parse_length(val, l) || (l.unit != Length::Unit::Percent && l.unit != Length::Unit::Calc) || l.resolve(0.0f, 0.0f, 0.0f, 0.0f, 0.0f) != 0.0f) return false;
    const float v = l.resolve(100.0f, 0.0f, 0.0f, 0.0f, 0.0f);
    if (!std::isfinite(v) || (v < 0.0f && l.unit == Length::Unit::Percent)) return false;
    percent = std::max(0.0f, v);
    return true;
}

// CSS Fonts 4 7.2: [ <string> <number> ]#, the string has four characters
bool parse_font_variations(std::string_view val, std::vector<std::pair<uint32_t, float>>& out) {
    std::vector<std::pair<uint32_t, float>> settings;
    if (!ascii_ieq(val, "normal")) {
        for (const std::string_view item : split_top_level(val, ',')) {
            const std::string_view s = trim_view(item);
            if (s.size() < 7 || (s[0] != '"' && s[0] != '\'') || s[5] != s[0]) return false;
            uint32_t tag = 0;
            for (const char c : s.substr(1, 4)) {
                if (c < 0x20 || c > 0x7E) return false;
                tag = tag << 8 | static_cast<uint32_t>(c);
            }
            float v = 0.0f;
            if (!parse_number(trim_view(s.substr(6)), v) || !std::isfinite(v)) return false;
            settings.emplace_back(tag, v);
        }
        if (settings.empty()) return false;
    }
    out = std::move(settings);
    return true;
}

std::string font_synthesis_text(uint8_t off) {
    std::string out;
    for (const auto& [name, bit] : kSynthNames) if (!(off & bit)) out += (out.empty() ? "" : " ") + std::string(name);
    return out.empty() ? "none" : out;
}

bool parse_css_length(std::string_view s, Length& out) { return parse_length(s, out); }

void apply_declarations(ComputedStyle& st, const ComputedStyle* parent, const std::vector<const Declaration*>& decls, float root_font, const MediaEnv& env) {
    const DarkScheme use_scheme(st.dark);
    std::unique_ptr<ComputedStyle> zoomed_parent;
    if (parent && parent->zoom != st.zoom) {
        zoomed_parent = std::make_unique<ComputedStyle>(*parent);
        scale_lengths(*zoomed_parent, st.zoom / parent->zoom);
        parent = zoomed_parent.get();
    }
    const LengthScale use_zoom(st.zoom);
    const UnitFont unit_font{&env, &st};
    const UnitFontScope use_font(&unit_font);
    const float pfont = parent ? parent->font_size : 16.0f * st.zoom;
    // As in the cascade: first what other values are computed from
    for (const bool first : {true, false}) {
        for (const Declaration* d : decls) {
            const bool early = d->prop_id == PropId::FontSize || d->prop_id == PropId::WritingMode || d->prop_id == PropId::Direction || d->prop_id == PropId::Color;
            if (early != first) continue;
            if (d->prop_id == PropId::ColorScheme) continue;
            if (d->prop_id == PropId::SvgStyle) apply_mask_decl(st, parent, d->property, d->value, root_font, env.vw, env.vh, nullptr);
            else apply_decl(st, parent, d->prop_id, d->value, pfont, root_font, env.vw, env.vh);
        }
    }
    finalize_borders(st, env);
    finalize_line_height(st);
    finalize_font_list(st, env);
}

bool contains_var(std::string_view val) { return find_var_open(val, 0) != std::string_view::npos; }

bool replace_vars(std::string_view val, const CustomPropMap* props, std::string& out) {
    return substitute_vars(val, props, out);
}

struct CompiledRuleSet {
    std::vector<SheetSig> sigs;
    SheetLayerRanks ranks;
    RuleIndex rule_index;
    RegisteredPropMap reg_props;
    std::shared_ptr<const CustomPropMap> default_root_custom_props;
};

namespace {

#ifndef BRWSR_KRNL
std::mutex g_compiled_cache_mu;
#endif
std::deque<std::shared_ptr<const CompiledRuleSet>>* g_compiled_cache = nullptr;
constexpr size_t kMaxCompiledRuleSets = 8;

std::shared_ptr<const CompiledRuleSet> get_or_build_compiled(const std::vector<const Stylesheet*>& all,
                                                             StyleRuleCache* explicit_cache) {
    bool cacheable = true;
    std::vector<SheetSig> sigs;
    sigs.reserve(all.size());
    for (const Stylesheet* s : all) {
        if (s->sheet_id == 0) cacheable = false;
        sigs.push_back({s->sheet_id, s->rules.data(), s->rules.size(), s->properties.size(), s->layer_order.size()});
    }

    if (cacheable && explicit_cache && explicit_cache->compiled && explicit_cache->compiled->sigs == sigs) {
        return explicit_cache->compiled;
    }

    if (cacheable) {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(g_compiled_cache_mu);
#endif
        if (g_compiled_cache) {
            for (const auto& entry : *g_compiled_cache) {
                if (entry->sigs == sigs) {
                    if (explicit_cache) explicit_cache->compiled = entry;
                    return entry;
                }
            }
        }
    }

    auto compiled = std::make_shared<CompiledRuleSet>();
    compiled->sigs = std::move(sigs);
    for (size_t i = 1; i < all.size(); ++i) {
        for (const auto& pr : all[i]->properties) {
            PropertyRule& known = compiled->reg_props[pr.name] = pr;
            // In vw and the like it stays as it is: these rules outlive a change of the window
            const auto in_window = [&](float w) { return computed_by_syntax(pr.syntax, pr.initial_value, Color(), 16.0f, 16.0f, w, w); };
            if (std::string text = in_window(1000.0f); text == in_window(500.0f)) known.initial_value = std::move(text);
        }
    }
    if (!compiled->reg_props.empty()) {
        auto non_inh = std::make_shared<CustomPropMap::NonInheritingDefaults>();
        auto root_map = std::make_shared<CustomPropMap>();
        for (const auto& [name, pr] : compiled->reg_props) {
            if (!pr.inherits) {
                non_inh->emplace(name, std::pair<std::string, std::string>{name, pr.initial_value});
            }
        }
        if (!non_inh->empty()) root_map->non_inheriting_defaults = std::move(non_inh);
        for (const auto& [name, pr] : compiled->reg_props) {
            if (pr.inherits && !pr.initial_value.empty()) {
                root_map->set_local(name, pr.initial_value);
            }
        }
        if (root_map->non_inheriting_defaults || !root_map->local.empty() || root_map->large) {
            compiled->default_root_custom_props = std::move(root_map);
        }
    }
    compiled->ranks = build_layer_ranks(all, 1);
    compiled->rule_index = build_rule_index(all);

    if (cacheable) {
        if (explicit_cache) explicit_cache->compiled = compiled;
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(g_compiled_cache_mu);
#endif
        if (!g_compiled_cache) g_compiled_cache = new std::deque<std::shared_ptr<const CompiledRuleSet>>();
        if (g_compiled_cache->size() >= kMaxCompiledRuleSets) g_compiled_cache->pop_front();
        g_compiled_cache->push_back(compiled);
    }
    return compiled;
}

void clear_dirty_subtree_flags(Node* root) {
    walk_nodes(root, true, [](Node* n) { n->dirty_style_subtree = n->dirty_style_self = n->dirty_style_kids = false; });
}

} // namespace

// HTML 15 "Rendering"; colors of controls as in other browsers
constexpr std::string_view kUaCss = R"CSS(
        :root { view-transition-name: root; }
        :root::view-transition { position: fixed; inset: 0; }
        :root::view-transition-group(*) { position: absolute; top: 0; left: 0; animation-duration: .25s; animation-fill-mode: both; }
        :root::view-transition-image-pair(*) { position: absolute; inset: 0; animation-duration: inherit; animation-timing-function: inherit; animation-delay: inherit; animation-iteration-count: inherit; animation-direction: inherit;
            animation-fill-mode: inherit; animation-play-state: inherit; }
        :root::view-transition-old(*), :root::view-transition-new(*) { position: absolute; inset-block-start: 0; inline-size: 100%; block-size: auto; animation-duration: inherit; animation-timing-function: inherit; animation-delay: inherit; animation-iteration-count: inherit; animation-direction: inherit;
            animation-fill-mode: inherit; animation-play-state: inherit; }
        @keyframes -ua-view-transition-fade-out { to { opacity: 0; } }
        @keyframes -ua-view-transition-fade-in { from { opacity: 0; } }
        @keyframes -ua-mix-blend-mode-plus-lighter { from { mix-blend-mode: plus-lighter } to { mix-blend-mode: plus-lighter } }
        area, base, basefont, datalist, head, link, meta, noembed, noframes, param, rp, script, style, template, title { display: none; }
        noscript, input[type="hidden" i], audio:not([controls]) { display: none !important; }
        [hidden], dialog:not([open]), [popover]:not(:popover-open) { display: none; }
        slot { display: contents; }
        html, body, address, article, aside, blockquote, center, dd, details, dialog, dir, div, dl, dt, fieldset, figcaption, figure,
        footer, form, h1, h2, h3, h4, h5, h6, header, hgroup, hr, legend, listing, main, menu, nav, ol, optgroup, option, p, plaintext,
        pre, search, section, summary, ul, xmp { display: block; }
        address, article, aside, blockquote, center, dd, dir, div, dl, dt, figcaption, figure, footer, form, h1, h2, h3, h4, h5, h6, header, hgroup, hr,
        legend, li, listing, main, menu, nav, ol, p, plaintext, pre, search, section, summary, ul, xmp, table, caption, colgroup, col, thead, tbody, tfoot,
        tr, td, th, bdi, output, [dir="ltr" i], [dir="rtl" i], [dir="auto" i] { unicode-bidi: isolate; }
        bdo, bdo[dir] { unicode-bidi: isolate-override; }
        input[dir="auto" i]:is([type="search" i], [type="tel" i], [type="url" i], [type="email" i]), textarea[dir="auto" i], pre[dir="auto" i] { unicode-bidi: plaintext; }
        body { margin: 8px; }
        p, dl, blockquote, figure, ul, ol, menu, dir, pre, listing, plaintext, xmp { margin-top: 1em; margin-bottom: 1em; }
        blockquote, figure { margin-left: 40px; margin-right: 40px; }
        q::before { content: open-quote; }
        q::after { content: close-quote; }
        dd { margin-inline-start: 40px; }
        ul, ol, menu, dir { padding-inline-start: 40px; }
        :is(ul, ol, menu, dir, dl) :is(ul, ol, menu, dir, dl) { margin-top: 0; margin-bottom: 0; }
        h1 { font-size: 2em; margin: .67em 0; }
        h2 { font-size: 1.5em; margin: .83em 0; }
        h3 { font-size: 1.17em; margin: 1em 0; }
        h4 { margin: 1.33em 0; }
        h5 { font-size: .83em; margin: 1.67em 0; }
        h6 { font-size: .67em; margin: 2.33em 0; }
        h1, h2, h3, h4, h5, h6, b, strong, optgroup { font-weight: bold; }
        b, strong { font-weight: bolder; }
        address, cite, dfn, em, i, var { font-style: italic; }
        code, kbd, listing, plaintext, pre, samp, tt, xmp { font-family: monospace; }
        listing, plaintext, pre, xmp { white-space: pre; }
        center { text-align: -webkit-center; }
        nobr { white-space: nowrap; }
        big { font-size: larger; }
        small, sub, sup { font-size: smaller; }
        sub { vertical-align: sub; }
        sup { vertical-align: super; }
        u, ins, :link { text-decoration: underline; }
        s, strike, del { text-decoration: line-through; }
        :link { color: -webkit-link; cursor: pointer; }
        area { cursor: pointer; }
        mark { background-color: yellow; color: black; }
        :focus-visible { outline: 2px auto -webkit-focus-ring-color; }

        li { display: list-item; text-align: -webkit-match-parent; }
        summary { display: list-item; list-style: disclosure-closed inside; }
        details[open] > summary { list-style-type: disclosure-open; }
        ul, menu, dir { list-style-type: disc; }
        :is(ul, ol, menu, dir) :is(ul, menu, dir) { list-style-type: circle; }
        :is(ul, ol, menu, dir) :is(ul, ol, menu, dir) :is(ul, menu, dir) { list-style-type: square; }
        ol, li[type="1"] { list-style-type: decimal; }
        ol[type="a" s], li[type="a" s] { list-style-type: lower-alpha; }
        ol[type="A" s], li[type="A" s] { list-style-type: upper-alpha; }
        ol[type="i" s], li[type="i" s] { list-style-type: lower-roman; }
        ol[type="I" s], li[type="I" s] { list-style-type: upper-roman; }
        ul[type="none" i], li[type="none" i] { list-style-type: none; }
        ul[type="disc" i], li[type="disc" i] { list-style-type: disc; }
        ul[type="circle" i], li[type="circle" i] { list-style-type: circle; }
        ul[type="square" i], li[type="square" i] { list-style-type: square; }

        table { display: table; box-sizing: border-box; border-color: gray; border-spacing: 2px; border-collapse: separate; text-indent: 0; }
        caption { display: table-caption; text-align: -webkit-center; }
        colgroup, col { display: table-column; }
        thead, tbody, tfoot { display: table-row-group; vertical-align: middle; }
        thead, tbody, tfoot, tr { border-color: inherit; }
        table > tr { vertical-align: middle; }
        tr { display: table-row; vertical-align: inherit; }
        td, th { display: table-cell; padding: 1px; vertical-align: inherit; }
        th { font-weight: bold; text-align: -internal-center; }

        hr { color: gray; border: 1px inset; margin: .5em auto; overflow: hidden; }
        fieldset { margin: 0 2px; border: 2px groove ThreeDFace; padding: .35em .75em .625em; }
        legend { padding: 0 2px; }
        img, video, canvas, iframe, embed, input:not([type="range" i], [type="checkbox" i], [type="radio" i]) { overflow: clip; }
        img, video, canvas, iframe, embed { overflow-clip-margin: content-box; }
        progress, meter { display: inline-block; }
        img:-brwsr-no-picture { display: inline; }
        svg, foreignobject { overflow: hidden; }
        foreignobject { display: block; }
        progress, meter { box-sizing: border-box; width: 10em; height: 1em; vertical-align: -.2em; }
        meter { width: 5em; }
        video { object-fit: contain; }
        iframe { border: 2px inset; }
        audio[controls] { display: inline-block; width: 300px; height: 36px; background-color: #0f172a; border-radius: 6px; }
        dialog { position: absolute; left: 0; right: 0; width: fit-content; height: fit-content; margin: auto; border: 3px solid; padding: 1em; background-color: Canvas; color: CanvasText; }
        dialog:modal { position: fixed; top: 0; bottom: 0; overflow: auto; max-width: calc(100% - 6px - 2em); max-height: calc(100% - 6px - 2em); }
        :fullscreen:not(:root) { position: fixed !important; top: 0 !important; right: 0 !important; bottom: 0 !important; left: 0 !important; margin: 0 !important; box-sizing: border-box !important;
            min-width: 0 !important; max-width: none !important; min-height: 0 !important; max-height: none !important; width: 100% !important; height: 100% !important; transform: none !important; object-fit: contain; }
        iframe:fullscreen { border: none !important; padding: 0 !important; }
        :fullscreen:not(:root)::backdrop { background: black; }
        dialog::backdrop, [popover]::backdrop, :fullscreen::backdrop { display: block; position: fixed; top: 0; right: 0; bottom: 0; left: 0; }
        dialog:modal::backdrop { background-color: rgba(0, 0, 0, .1); }
        [popover] { position: fixed; top: 0; right: 0; bottom: 0; left: 0; width: fit-content; height: fit-content; margin: auto; border: 3px solid; padding: .25em; overflow: auto; background-color: Canvas; color: CanvasText; }

        input, select, button, textarea { display: inline-block; margin: 0; font: 13.3333px Arial; color: FieldText; letter-spacing: normal; word-spacing: normal; line-height: normal; text-transform: none; text-indent: 0; text-align: start; cursor: text; appearance: auto; }
        label, select, option, optgroup, button, input:is([type="button" i], [type="checkbox" i], [type="color" i], [type="date" i], [type="datetime-local" i], [type="file" i], [type="hidden" i], [type="month" i],
            [type="radio" i], [type="range" i], [type="reset" i], [type="submit" i], [type="time" i], [type="week" i]) { cursor: default; }
        input[type="image" i] { cursor: pointer; }
        meter, progress { appearance: auto; }
        input:is([type="file" i], [type="hidden" i], [type="image" i]) { appearance: none; }
        input { padding: 1px 2px; border: 2px inset light-dark(#767676, #858585); background-color: Field; white-space: nowrap; }
        input[type="search" i], input[type="checkbox" i], input[type="radio" i], input[type="color" i], select, button { box-sizing: border-box; }
        button, input:is([type="submit" i], [type="reset" i], [type="button" i]) { box-sizing: border-box; padding: 1px 6px; border: 2px outset ButtonBorder; background-color: ButtonFace; text-align: center; }
        input:is([type="submit" i], [type="reset" i], [type="button" i]) { white-space: pre; }
        input::file-selector-button { display: inline-block; box-sizing: border-box; margin: 0 4px 0 0; padding: 1px 6px; border: 2px outset ButtonBorder; background-color: ButtonFace; color: ButtonText; font-family: Arial;
            font-weight: normal; font-style: normal; line-height: normal; letter-spacing: normal; word-spacing: normal; white-space: pre; text-align: center; text-transform: none; text-indent: 0; }
        input:disabled::file-selector-button { color: light-dark(rgba(16, 16, 16, .3), rgba(255, 255, 255, .3)); background-color: light-dark(rgba(239, 239, 239, .3), rgba(19, 1, 1, .3));
            border-color: light-dark(rgba(118, 118, 118, .3), rgba(195, 195, 195, .3)); }
        input[type="checkbox" i] { margin: 3px 3px 3px 4px; }
        input[type="radio" i] { margin: 3px 3px 0 5px; }
        input:is([type="checkbox" i], [type="radio" i], [type="image" i], [type="file" i], [type="range" i]) { padding: 0; border: 0; background-color: transparent; }
        input[type="range" i] { width: 129px; height: 16px; margin: 2px; color: #9d968e; }
        input[type="color" i] { width: 50px; height: 27px; border: 1px solid ButtonBorder; background-color: ButtonFace; }
        option { padding: 0 2px 1px; }
        select { border: 1px solid light-dark(#767676, #858585); background-color: ButtonFace; white-space: pre; }
        select:is([multiple], [size]:not([size="1"])) { border-radius: 2px; background-color: Field; vertical-align: text-bottom; }
        textarea { font-family: monospace; padding: 2px; border: 1px solid light-dark(#767676, #858585); background-color: Field; white-space: pre-wrap; overflow: auto; resize: both; }
        :is(input, textarea):disabled { cursor: default; color: light-dark(#545454, #aaa); background-color: light-dark(rgba(239, 239, 239, .3), rgba(59, 59, 59, .3)); border-color: rgba(118, 118, 118, .3); }
        input:is([type="checkbox" i], [type="radio" i], [type="image" i], [type="file" i], [type="range" i]):disabled { background-color: transparent; }
        :is(button, select, input:is([type="submit" i], [type="reset" i], [type="button" i])):disabled {
            color: light-dark(rgba(16, 16, 16, .3), rgba(255, 255, 255, .3)); background-color: light-dark(rgba(239, 239, 239, .3), rgba(19, 1, 1, .3));
            border-color: light-dark(rgba(118, 118, 118, .3), rgba(195, 195, 195, .3)); }
)CSS";

constexpr std::string_view kUaQuirksCss = R"CSS(
        form { margin-bottom: 1em; }
        input:not([type="image" i]) { box-sizing: border-box; }
        img:is([align="left" i], [align="right" i]) { margin: 0; }
        img[align="left" i] { margin-right: 3px; }
        img[align="right" i] { margin-left: 3px; }
)CSS";

const Stylesheet& default_ua_stylesheet(bool quirks) {
    static const Stylesheet kStandard = parse_css(kUaCss);
    static const Stylesheet kQuirks = parse_css(std::string(kUaCss) + std::string(kUaQuirksCss));
    return quirks ? kQuirks : kStandard;
}

// CSS Scoping L1 §3: Shadow DOM <style> blocks MUST remain scoped to their own shadow tree
// and must never leak into the outer document cascade even if a caller's author_sheets list
// collected <style> elements across shadow roots.
static uint64_t fnv1a_css_source(std::string_view css) {
    if (css.empty()) return 0;
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : css) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h ? h : 1ULL;
}

// Zero-allocation hash of a <style> element's text_content() without building a temporary std::string.
static uint64_t fnv1a_node_text(const Node* root) {
    uint64_t h = 14695981039346656037ULL;
    bool any = false;
    std::vector<const Node*> stack;
    stack.reserve(8);
    for (size_t i = root->children.size(); i > 0; --i) {
        stack.push_back(root->children[i - 1].get());
    }
    while (!stack.empty()) {
        const Node* cur = stack.back();
        stack.pop_back();
        if (!cur) continue;
        if (cur->type == NodeType::Text) {
            if (!cur->text.empty()) {
                any = true;
                for (unsigned char c : cur->text) {
                    h ^= c;
                    h *= 1099511628211ULL;
                }
            }
        } else {
            for (size_t i = cur->children.size(); i > 0; --i) {
                stack.push_back(cur->children[i - 1].get());
            }
        }
    }
    return any ? (h ? h : 1ULL) : 0ULL;
}

// The sheets for the nodes outside of shadow trees
static void collect_light_doc_sheets(const Document& doc,
                                     const std::vector<Stylesheet>& author_sheets,
                                     std::vector<const Stylesheet*>& out) {
    out.clear();
    out.reserve(1 + author_sheets.size());
    out.push_back(&default_ua_stylesheet(doc.quirks));
    if (author_sheets.empty() || !doc.root) return;

    // Fast path: collect candidate hashes from author_sheets first; if none have a source_hash, skip DOM walk.
    std::unordered_set<uint64_t> author_hashes;
    author_hashes.reserve(author_sheets.size());
    for (const auto& s : author_sheets) {
        if (s.source_hash != 0) author_hashes.insert(s.source_hash);
    }
    if (author_hashes.empty()) {
        for (const auto& s : author_sheets) out.push_back(&s);
        return;
    }

    Document::ShadowSheets& known = doc.shadow_sheets;
    std::vector<uint64_t> hashes;
    hashes.reserve(author_sheets.size());
    for (const auto& s : author_sheets) hashes.push_back(s.source_hash);
    const auto pick = [&] {
        for (size_t i = 0; i < author_sheets.size(); ++i)
            if (!known.shadow_only[i]) out.push_back(&author_sheets[i]);
    };
    if (known.count == doc.stylesheets_dirty.count() && known.hashes == hashes) return pick();
    known.count = doc.stylesheets_dirty.count();
    known.hashes = std::move(hashes);
    known.shadow_only.assign(author_sheets.size(), false);

    std::vector<const Node*> shadow_styles, light_styles;
    // Iterative traversal to avoid std::function recursion overhead across large DOMs.
    std::vector<std::pair<const Node*, bool>> stack;
    stack.reserve(256);
    stack.emplace_back(doc.root.get(), false);
    while (!stack.empty()) {
        const auto [n, in_shadow] = stack.back();
        stack.pop_back();
        if (!n) continue;
        if (n->is_element() && n->tag == "style") {
            (in_shadow ? shadow_styles : light_styles).push_back(n);
        }
        if (n->shadow_root) stack.emplace_back(n->shadow_root.get(), true);
        for (const auto& ch : n->children) stack.emplace_back(ch.get(), in_shadow);
    }

    const auto hashes_of = [&](const std::vector<const Node*>& styles) {
        std::unordered_set<uint64_t> found;
        for (const Node* n : styles)
            if (const uint64_t h = n->sheet_rules && (n->sheet_rules->changed || n->sheet_rules->disabled) ? fnv1a_css_source(n->style_text()) : fnv1a_node_text(n); h != 0 && author_hashes.count(h)) found.insert(h);
        return found;
    };
    const std::unordered_set<uint64_t> shadow_hashes = hashes_of(shadow_styles);
    if (shadow_hashes.empty()) return pick();
    std::unordered_set<uint64_t> light_hashes = hashes_of(light_styles); // long texts: only when it matters
    for (const auto& sheet : doc.adopted_sheets)
        if (const uint64_t h = fnv1a_css_source(sheet->text()); h != 0) light_hashes.insert(h);
    for (size_t i = 0; i < author_sheets.size(); ++i) {
        const uint64_t h = author_sheets[i].source_hash;
        known.shadow_only[i] = h != 0 && shadow_hashes.count(h) && !light_hashes.count(h);
    }
    pick();
}

static void build_light_doc_sheets(const Document& doc, const std::vector<Stylesheet>& author_sheets, std::vector<const Stylesheet*>& out) {
    collect_light_doc_sheets(doc, author_sheets, out);
    if (doc.registered_properties) out.push_back(doc.registered_properties.get()); // stronger than @property
}

// Rules of shadow trees seen since are dropped past this many; they return as their hosts are styled.
static constexpr size_t kMaxShadowDepSheets = 4096;

static SelectorDeps& sync_selector_deps(const Document& doc, const std::vector<const Stylesheet*>& all,
                                        const std::shared_ptr<const CompiledRuleSet>& compiled, bool full) {
    auto& deps = doc.selector_deps;
    if (!deps || (full && (deps->rule_set != compiled || deps->shadow_sheets() > kMaxShadowDepSheets)))
        deps = std::make_shared<SelectorDeps>();
    if (deps->rule_set != compiled) {
        for (const Stylesheet* s : all) deps->add_sheet(*s);
        deps->rule_set = compiled;
    }
    deps->restyled();
    return *deps;
}

std::vector<const Stylesheet*> shadow_tree_sheets(const Document& doc, const Node* host, const MediaEnv& env) {
    std::vector<const Stylesheet*> out;
    if (!doc.shadow_sheet_store) shadow_sheet_store(doc, env);
    collect_shadow_styles(host, *doc.shadow_sheet_store, env, out, nullptr);
    return out;
}

const std::shared_ptr<ComputedStyle>& StyleRef::initial() {
    static const auto st = std::make_shared<ComputedStyle>();
    return st;
}

StyleMap compute_styles(const Document& doc, const std::vector<Stylesheet>& author_sheets,
                        const MediaEnv& env, StyleRuleCache* cache, StartingStyles* starting) {
    std::vector<const Stylesheet*> all;
    build_light_doc_sheets(doc, author_sheets, all);

    auto compiled = get_or_build_compiled(all, cache);
    ScopedMatchMemo match_memo;

    StyleMap out;
    out.reserve(doc.node_count() / 2u + 8u);
    if (doc.root) {
        doc.page_dark = page_wants_dark(doc);
        const std::string target = target_id(doc);
        StyleWalker walker{compiled->reg_props, compiled->default_root_custom_props, out, env, target,
                           sync_selector_deps(doc, all, compiled, true), shadow_sheet_store(doc, env), {}, {}, {}, {}, {}, {}};
        walker.starting = starting;
        const TreeRules of_doc = walker.tree_rules[nullptr] = {&all, &compiled->ranks, &compiled->rule_index, nullptr};
        walker.run(doc.root.get(), nullptr, 16.0f, of_doc, nullptr, nullptr);
    }
    return out;
}

StyleMap compute_styles(const Document& doc, const std::vector<Stylesheet>& author_sheets,
                        const MediaEnv& env) {
    return compute_styles(doc, author_sheets, env, nullptr);
}

// Of the scripts whose letters are not spaced (CSS Text 4, 8.2.1)
static bool joined_letter(uint32_t c) {
    using enum utf8::Script;
    if (c < 0x600u) return false;
    const utf8::Script s = utf8::script(c);
    return s == Arabic || s == Syriac || s == Mongolian || s == Nko || s == Mandaic || s == Phags_Pa || s == Hanifi_Rohingya;
}

float TextSpacing::of(std::string_view text) const {
    float w = 0.0f;
    if (std::none_of(text.begin(), text.end(), [](char c) { return static_cast<uint8_t>(c) >= 0x80u; })) {
        for (const char c : text) w += after(static_cast<uint8_t>(c));
        return w;
    }
    for (size_t i = 0; i < text.size(); i = next_grapheme(text, i)) {
        const char* p = text.data() + i;
        if (const uint32_t c = utf8::take_wtf(p, text.data() + text.size()); !utf8::has(c, utf8::Property::Default_Ignorable)) w += after(c) - (joined_letter(c) ? letter : 0.0f);
    }
    return w;
}

StyleMap compute_styles(const Document& doc, const std::vector<Stylesheet>& author_sheets,
                        float viewport_w, float viewport_h) {
    return compute_styles(doc, author_sheets, MediaEnv{viewport_w, viewport_h, 1.0f, false}, nullptr);
}

namespace {


const Node* enclosing_shadow_host(const Node* n) {
    for (const Node* p = n->parent; p; p = p->parent)
        if (p->shadow_host) return p->shadow_host;
    return nullptr;
}

bool contains_slot(const Node* root) {
    bool hit = false;
    walk_nodes(root, false, [&](const Node* n) { return !(hit = hit || (n->is_element() && n->tag == "slot")); });
    return hit;
}

// Nodes in slots take rules and inherited values from the shadow tree: both are restyled from the host.
std::vector<Node*> collect_restyle_roots(Document& doc) {
    for (;;) {
        std::vector<Node*> roots = doc.dirty_subtrees();
        bool widened = false;
        for (Node* n : roots) {
            const bool own = n->dirty_style_subtree || n->dirty_style_self;
            Node* host = own && n->parent && n->parent->shadow_root ? n->parent : nullptr;
            if (!host) {
                host = const_cast<Node*>(enclosing_shadow_host(n));
                if (host && (host->children.empty() || !contains_slot(n))) host = nullptr;
            }
            if (!host) continue;
            doc.note_dirty_subtree(host);
            widened = true;
        }
        if (widened) continue;
        // Outer ones first: what they give on decides about the inner ones
        std::vector<std::pair<size_t, Node*>> by_depth;
        for (Node* n : roots) {
            size_t depth = 0;
            for (const Node* p = n; p; p = p->parent ? p->parent : p->shadow_host) ++depth;
            by_depth.emplace_back(depth, n);
        }
        std::stable_sort(by_depth.begin(), by_depth.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        std::transform(by_depth.begin(), by_depth.end(), roots.begin(), [](const auto& r) { return r.second; });
        return roots;
    }
}

// The rules for a tree that begins at `root`, in the document or in a shadow tree
TreeRules rules_at(StyleWalker& walker, const Document& doc, const Node* root, const TreeRules& of_doc, AncestorFilterPtr& above) {
    const Node* const host = enclosing_shadow_host(root);
    const auto filter = std::make_shared<AncestorFilter>();
    for (const Node* p = style_parent(root); p; p = style_parent(p)) {
        filter->add(p);
        if (p == host) break;
    }
    above = filter;
    walker.counters = {};
    walker.tree_rules[nullptr] = of_doc;
    return walker.rules_of(host, default_ua_stylesheet(doc.quirks));
}

// Restyles the given subtrees; false when that takes a restyle of the whole document.
bool restyle_subtrees(const Document& doc, const std::vector<Node*>& roots, const std::vector<Stylesheet>& author_sheets,
                      const MediaEnv& env, StyleMap& styles, StyleRuleCache* cache, const StyleObserver* before_replace, std::vector<Restyled>& restyled, StartingStyles* starting) {
    if (styles.empty()) return false;
    for (const Node* r : roots)
        if (r == doc.root.get() || (r->is_root_element() && r->dirty_style_subtree)) return false;
    if (page_wants_dark(doc) != doc.page_dark) return false;

    std::vector<const Stylesheet*> all;
    build_light_doc_sheets(doc, author_sheets, all);
    const auto compiled = get_or_build_compiled(all, cache);
    // Dependencies of rules that are gone are dropped with the next restyle of the whole document
    if (doc.selector_deps && doc.selector_deps->rule_set != compiled) {
        size_t rules = kMaxShadowDepSheets;
        for (const Stylesheet* s : all) rules += s->rules.size();
        if (doc.selector_deps->added_rules() > 2 * rules) return false;
    }
    float root_font = 16.0f;
    if (const Node* doc_el = doc.document_element())
        if (auto rit = styles.find(doc_el); rit != styles.end()) root_font = rit->second.root_size();
    ScopedMatchMemo match_memo;
    const std::string target = target_id(doc);
    StyleWalker walker{compiled->reg_props, compiled->default_root_custom_props, styles, env, target,
                       sync_selector_deps(doc, all, compiled, false), shadow_sheet_store(doc, env), {}, {}, {}, {}, {}, {}, before_replace};
    walker.restyled = &restyled;
    walker.starting = starting;
    for (Node* root : roots) {
        if (!doc.awaits_style(root)) continue; // one around it did that
        if (!root->is_element() && !root->is_document()) {
            root->dirty_style_subtree = root->dirty_style_self = root->dirty_style_kids = false;
            continue;
        }
        // With only other children the element itself keeps its style
        const bool kids_only = !root->dirty_style_subtree && !root->dirty_style_self;
        const Node* parent = kids_only ? root : style_parent(root);
        const auto pit = parent ? styles.find(parent) : styles.end();
        if (pit == styles.end()) {
            // Nothing below display:none has a style; it is computed when that changes
            bool hidden = false;
            for (const Node* p = parent; p && !hidden; p = style_parent(p))
                if (auto it = styles.find(p); it != styles.end()) hidden = it->second.display == Display::None;
            if (!hidden) return false;
        }
        const bool hidden = pit == styles.end() || pit->second.display == Display::None;

        AncestorFilterPtr above;
        const TreeRules rules = rules_at(walker, doc, root, {&all, &compiled->ranks, &compiled->rule_index, nullptr}, above);
        if (hidden) {
            if (root->dirty_style_subtree) clear_dirty_subtree_flags(root);
            root->dirty_style_self = root->dirty_style_kids = false;
            walker.style_sprites(root, root_font, rules);
            continue;
        }
        if (kids_only) {
            root->dirty_style_kids = false;
            walker.run_kids(root, &pit->second, root_font, rules, above);
            if (walker.counters_touched || walker.counters.asked) return false;
            continue;
        }
        walker.self_only = !root->dirty_style_subtree;
        walker.run(root, &pit->second, root_font, rules, above, nullptr);
        if (walker.counters_touched || walker.counters.asked) return false;
        if (root->is_root_element() && styles.at(root).root_size() != root_font) return false; // for rem
        restyled.push_back({root, walker.went_below});
    }
    return true;
}

} // namespace

StyleMap compute_hidden_styles(const Document& doc, const Node* n, const std::vector<Stylesheet>& author_sheets, const MediaEnv& env, const StyleMap& styles, StyleRuleCache* cache) {
    StyleMap out;
    const Node* root = nullptr;
    auto known = styles.end();
    for (const Node* p = n; p && known == styles.end(); p = style_parent(p)) {
        known = styles.find(p);
        if (known == styles.end()) root = p;
    }
    if (known == styles.end() || !root || known->second.display != Display::None) return out;
    std::vector<const Stylesheet*> all;
    build_light_doc_sheets(doc, author_sheets, all);
    const auto compiled = get_or_build_compiled(all, cache);
    float root_font = 16.0f;
    if (const auto it = styles.find(doc.document_element()); it != styles.end()) root_font = it->second.root_size();
    ScopedMatchMemo match_memo;
    const std::string target = target_id(doc);
    StyleWalker walker{compiled->reg_props, compiled->default_root_custom_props, out, env, target,
                       sync_selector_deps(doc, all, compiled, false), shadow_sheet_store(doc, env), {}, {}, {}, {}, {}, {}};
    walker.hidden_too = true;
    AncestorFilterPtr above;
    const TreeRules rules = rules_at(walker, doc, root, {&all, &compiled->ranks, &compiled->rule_index, nullptr}, above);
    walker.run(root, &known->second, root_font, rules, above, nullptr);
    return out;
}

StyleMap compute_boxless_pseudos(const Document& doc, const Node* n, const std::vector<Stylesheet>& author_sheets, const MediaEnv& env, const ComputedStyle* parent, float root_font, StyleRuleCache* cache) {
    StyleMap out;
    std::vector<const Stylesheet*> all;
    build_light_doc_sheets(doc, author_sheets, all);
    const auto compiled = get_or_build_compiled(all, cache);
    ScopedMatchMemo match_memo;
    const std::string target = target_id(doc);
    StyleWalker walker{compiled->reg_props, compiled->default_root_custom_props, out, env, target,
                       sync_selector_deps(doc, all, compiled, false), shadow_sheet_store(doc, env), {}, {}, {}, {}, {}, {}};
    walker.boxless_too = true;
    AncestorFilterPtr above;
    const TreeRules rules = rules_at(walker, doc, n, {&all, &compiled->ranks, &compiled->rule_index, nullptr}, above);
    std::vector<CounterSave> saves;
    walker.style_node(n, parent, root_font, rules, saves, above, nullptr, nullptr); // without its children
    return out;
}

ComputedStyle compute_parts(const Document& doc, const Node* n, const std::vector<Stylesheet>& author_sheets, const MediaEnv& env, StyleMap& styles, const ComputedStyle& own, float root_font, StyleRuleCache* cache) {
    std::vector<const Stylesheet*> all;
    build_light_doc_sheets(doc, author_sheets, all);
    const auto compiled = get_or_build_compiled(all, cache);
    ScopedMatchMemo match_memo;
    const std::string target = target_id(doc);
    StyleWalker walker{compiled->reg_props, compiled->default_root_custom_props, styles, env, target,
                       sync_selector_deps(doc, all, compiled, false), shadow_sheet_store(doc, env), {}, {}, {}, {}, {}, {}};
    StyleWalker::Apart parts{{}, &own, false};
    walker.apart = &parts;
    AncestorFilterPtr above;
    const TreeRules rules = rules_at(walker, doc, n, {&all, &compiled->ranks, &compiled->rule_index, nullptr}, above);
    std::vector<CounterSave> saves;
    const auto around = styles.find(flat_parent(n));
    walker.style_node(n, around != styles.end() ? &around->second : nullptr, root_font, rules, saves, above, nullptr, nullptr);
    return std::move(parts.out);
}

const Node* flat_parent(const Node* n) {
    if (n->parent && n->parent->shadow_root)
        if (const Node* slot = find_assigned_slot(n->parent, n)) return slot;
    return style_parent(n);
}

void compute_styles_subtree(const Document& doc, const Node* subtree_root,
                            const std::vector<Stylesheet>& author_sheets,
                            const MediaEnv& env, StyleMap& styles,
                            StyleRuleCache* cache) {
    if (!doc.root) return;
    std::vector<Restyled> restyled;
    if (subtree_root) const_cast<Node*>(subtree_root)->dirty_style_subtree = true;
    if (!subtree_root || !restyle_subtrees(doc, {const_cast<Node*>(subtree_root)}, author_sheets, env, styles, cache, nullptr, restyled, nullptr))
        styles = compute_styles(doc, author_sheets, env, cache);
}

void update_styles(Document& doc, const std::vector<Stylesheet>& author_sheets,
                   const MediaEnv& env, StyleMap& styles, StyleRuleCache* cache,
                   std::vector<Restyled>* out_restyled, const StyleObserver& before_replace, StartingStyles* starting) {
    if (out_restyled) out_restyled->clear();
    if (!doc.root) return;
    if (!doc.needs_style_recompute() && !styles.empty()) return;
    std::vector<Node*> roots;
    std::vector<Restyled> restyled;
    if (!doc.dirty_style) roots = collect_restyle_roots(doc);
    if (doc.dirty_style || !restyle_subtrees(doc, roots, author_sheets, env, styles, cache, &before_replace, restyled, starting)) {
        if (before_replace)
            for (const auto& [n, st] : styles) before_replace(n, &st, nullptr);
        if (starting) starting->before = &styles;
        styles = compute_styles(doc, author_sheets, env, cache, starting);
        clear_dirty_subtree_flags(doc.root.get());
        restyled.assign(1, {doc.root.get(), true});
    }
    doc.forget_dirty_subtrees();
    doc.dirty_style = false;
    doc.has_subtree_dirty_style = false;
    if (out_restyled) *out_restyled = std::move(restyled);
}

void fit_grid_repeat(std::vector<GridTrack>& tracks, GridAutoRepeat& rep, float size, float gap, size_t needed,
                     float font_px, float root_px, float vw, float vh, GridLineNameList* line_names, bool at_least) {
    if (rep.tracks.empty()) return;
    auto width = [&](const GridTrack& t) {
        auto fixed = [&](const Length& l) {
            return is_fixed_size(l) ? std::max(0.0f, l.resolve(size, font_px, root_px, vw, vh)) : 0.0f;
        };
        return std::max(fixed(t.min_len), fixed(t.max_len));
    };
    const size_t old_count = rep.count;
    const size_t m = rep.tracks.size();
    const size_t old_tracks = tracks.size();
    size_t count = 1;
    if (size >= 0.0f) {
        float others = 0.0f, once = 0.0f;
        for (size_t i = 0; i < old_tracks; ++i)
            if (i < rep.at || i >= rep.at + old_count * m) others += width(tracks[i]) + gap;
        for (const GridTrack& t : rep.tracks) once += width(t) + gap;
        float n = (size + gap - others + 0.01f) / std::max(1.0f, once);
        if (at_least) n = std::ceil(n - 0.02f / std::max(1.0f, once));
        count = static_cast<size_t>(std::clamp(n, 1.0f, static_cast<float>(std::max<size_t>(1, kMaxRepeatTracks / m))));
    }
    if (rep.fit && needed > 0) {
        const size_t fixed = old_tracks - old_count * m;
        const size_t rest = needed > fixed ? needed - fixed : 0;
        count = std::min(count, std::max<size_t>(1, (rest + m - 1) / m));
    }
    const auto first = tracks.begin() + static_cast<std::ptrdiff_t>(rep.at);
    std::vector<GridTrack> out(tracks.begin(), first);
    for (size_t k = 0; k < count; ++k) out.insert(out.end(), rep.tracks.begin(), rep.tracks.end());
    out.insert(out.end(), first + static_cast<std::ptrdiff_t>(old_count * m), tracks.end());
    tracks = std::move(out);

    if (line_names && (!line_names->empty() || !rep.line_names.empty() || !rep.before_names.empty() || !rep.after_names.empty())) {
        const size_t new_tracks = tracks.size();
        GridLineNameList out_lines(new_tracks + 1);
        for (size_t idx = 0; idx < rep.at && idx < line_names->size(); ++idx) {
            out_lines[idx] = (*line_names)[idx];
        }
        out_lines[rep.at] = rep.before_names;
        if (!rep.line_names.empty()) {
            for (size_t k = 0; k < count; ++k) {
                for (size_t j = 0; j < rep.line_names.size() && rep.at + k * m + j < out_lines.size(); ++j) {
                    auto& dst = out_lines[rep.at + k * m + j];
                    dst.insert(dst.end(), rep.line_names[j].begin(), rep.line_names[j].end());
                }
            }
        }
        if (rep.at + count * m < out_lines.size()) {
            auto& dst = out_lines[rep.at + count * m];
            dst.insert(dst.end(), rep.after_names.begin(), rep.after_names.end());
        }
        const size_t old_suffix_start = rep.at + old_count * m + 1;
        const size_t new_suffix_start = rep.at + count * m + 1;
        for (size_t s = 0; old_suffix_start + s < line_names->size() && new_suffix_start + s < out_lines.size(); ++s) {
            out_lines[new_suffix_start + s] = (*line_names)[old_suffix_start + s];
        }
        *line_names = std::move(out_lines);
    }
    rep.count = count;
}

TextLines text_lines(const StyleMap& styles, const Node* node, const ComputedStyle* own) {
    TextLines out;
    // CSS Text Decoration 3 §2: boxes that are out of the flow or atomic in a line are not reached from outside
    auto add = [&](const Node* from, const ComputedStyle& st) {
        if (st.decoration_color_set) from = nullptr;
        const Color c = st.decoration_color_set ? st.decoration_color : st.color;
        if (st.underline && !out.under) {
            out.under = true;
            out.under_style = st.decoration_style;
            out.under_color = c;
            out.under_from = from;
            out.thickness = st.decoration_thickness;
            out.offset = st.underline_offset;
        }
        if (st.line_through && !out.through) {
            if (!out.any()) out.thickness = st.decoration_thickness;
            out.through = true;
            out.through_style = st.decoration_style;
            out.through_color = c;
            out.through_from = from;
        }
        if (st.overline && !out.over) {
            if (!out.any()) out.thickness = st.decoration_thickness;
            out.over = true;
            out.over_style = st.decoration_style;
            out.over_color = c;
            out.over_from = from;
        }
        return st.float_mode == FloatMode::None && st.position != Position::Absolute && st.position != Position::Fixed &&
               st.display != Display::InlineBlock && st.display != Display::InlineFlex && st.display != Display::InlineGrid;
    };
    if (own) out.skip_ink = own->skip_ink;
    if (own && !add(node, *own)) return out;
    for (const Node* n = node; n; n = style_parent(n)) {
        const auto it = styles.find(n);
        if (it == styles.end()) continue;
        if (n == node || (node->is_text() && n == node->parent)) out.skip_ink = own ? out.skip_ink : it->second.skip_ink;
        if (!add(n, it->second)) break;
    }
    return out;
}

void copy_paint_style(ComputedStyle& to, const ComputedStyle& from) {
    to.custom_props = from.custom_props;
    to.color = from.color;
    to.svg_fill = from.svg_fill;
    to.svg_fill_current = from.svg_fill_current;
    to.svg = from.svg;
    to.underline = from.underline;
    to.line_through = from.line_through;
    to.overline = from.overline;
    to.skip_ink = from.skip_ink;
    to.decoration_style = from.decoration_style;
    to.decoration_color_set = from.decoration_color_set;
    to.decoration_color = from.decoration_color;
    to.decoration_thickness = from.decoration_thickness;
    to.underline_offset = from.underline_offset;
    to.text_ink = from.text_ink;
    to.color_scheme = from.color_scheme;
    to.dark = from.dark;
    to.opacity = from.opacity;
    to.shadows = from.shadows;
    to.background = from.background;
    to.bg = from.bg;
    to.mask = from.mask;
    to.scrollbar_colors = from.scrollbar_colors;
    to.scrollbar_gutter = from.scrollbar_gutter;
    to.resize = from.resize;
    to.hide_empty_cells = from.hide_empty_cells;
    to.border_image = from.border_image;
    for (const BorderSide& side : kBorderSides) {
        to.*side.color = from.*side.color;
        to.*side.style = from.*side.style;
    }
    to.native_frame = from.native_frame;
    to.outline_width = from.outline_width;
    to.outline_color = from.outline_color;
    to.outline_style = from.outline_style;
    to.outline_offset = from.outline_offset;
    to.column_rule_width = from.column_rule_width;
    to.column_rule_style = from.column_rule_style;
    to.column_rule_color = from.column_rule_color;
    to.column_rule_color_set = from.column_rule_color_set;
    to.pointer_events_none = from.pointer_events_none;
}

std::string format_counter(int value, ListStyle style) {
    // Digits without a zero: 26 letters give a..z, aa..
    auto alphabetic = [value](unsigned first, unsigned n, unsigned gap) {
        std::vector<unsigned> digits;
        for (unsigned v = static_cast<unsigned>(value); v > 0; v = (v - 1) / n) digits.push_back((v - 1) % n);
        std::string out;
        for (size_t i = digits.size(); i-- > 0;) append_utf8(out, first + digits[i] + (digits[i] >= gap));
        return out;
    };
    switch (style) {
    case ListStyle::None: return {};
    case ListStyle::Disc: return "\xE2\x80\xA2";
    case ListStyle::Circle: return "\xE2\x97\xA6";
    case ListStyle::Square: return "\xE2\x96\xAA";
    case ListStyle::DisclosureOpen: return "\xE2\x96\xBE";
    case ListStyle::DisclosureClosed: return "\xE2\x96\xB8";
    case ListStyle::DecimalLeadingZero:
        if (value > -10 && value < 10) return (value < 0 ? "-0" : "0") + std::to_string(std::abs(value));
        break;
    case ListStyle::LowerAlpha: if (value > 0) return alphabetic('a', 26, 26); break;
    case ListStyle::UpperAlpha: if (value > 0) return alphabetic('A', 26, 26); break;
    case ListStyle::LowerGreek: if (value > 0) return alphabetic(0x3B1, 24, 17); break; // without the final sigma
    case ListStyle::LowerRoman:
    case ListStyle::UpperRoman: {
        if (value <= 0 || value >= 4000) break;
        static constexpr struct { int value; const char* lower; const char* upper; } kRoman[] = {
            {1000, "m", "M"}, {900, "cm", "CM"}, {500, "d", "D"}, {400, "cd", "CD"}, {100, "c", "C"}, {90, "xc", "XC"}, {50, "l", "L"},
            {40, "xl", "XL"}, {10, "x", "X"}, {9, "ix", "IX"}, {5, "v", "V"}, {4, "iv", "IV"}, {1, "i", "I"}};
        std::string out;
        for (const auto& r : kRoman)
            for (; value >= r.value; value -= r.value) out += style == ListStyle::LowerRoman ? r.lower : r.upper;
        return out;
    }
    case ListStyle::Decimal: break;
    }
    return std::to_string(value);
}

std::string list_marker_text(int ordinal, const ComputedStyle& st) {
    return st.list_string ? *st.list_string : format_counter(ordinal, st.list_style) + (st.list_style >= ListStyle::Decimal ? ". " : "");
}

bool has_marker(const ComputedStyle& st) {
    if (st.display != Display::ListItem || (st.marker_style && st.marker_style->display == Display::None)) return false;
    return st.list_style != ListStyle::None || st.list_image || (st.marker_style && st.marker_style->has_content);
}

bool svg_vars_changed(const Node& n, const ComputedStyle& was, const ComputedStyle& now) {
    return n.tag == "svg" && !same_custom_props(was.custom_props.get(), now.custom_props.get());
}

StyleChange compare_styles(const ComputedStyle& a, const ComputedStyle& b) {
    ComputedStyle t = a;
    // Neither layout nor paint reads these
    t.custom_props = b.custom_props;
    t.animation = b.animation;
    t.transition = b.transition;
    t.scroll = b.scroll;
    t.written_content = b.written_content;
    t.counted_content = b.counted_content;
    if (font_family_lists_equal(a.font_families, b.font_families)) t.font_families = b.font_families;
    // Each restyle makes these anew: what they point to counts
    const auto by_value = [](auto& x, const auto& y) { if (x && y && *x == *y) x = y; };
    by_value(t.filters, b.filters);
    by_value(t.backdrop_filters, b.backdrop_filters);
    by_value(t.clip, b.clip);
    by_value(t.text_ink, b.text_ink);
    by_value(t.color_scheme, b.color_scheme);
    by_value(t.container_names, b.container_names);
    by_value(t.transition_name, b.transition_name);
    by_value(t.content_parts, b.content_parts);
    by_value(t.list_string, b.list_string);
    by_value(t.list_image, b.list_image);
    by_value(t.quotes, b.quotes);
    by_value(t.anchor, b.anchor);
    by_value(t.hyphen, b.hyphen);
    by_value(t.font_features, b.font_features);
    by_value(t.scrollbar_colors, b.scrollbar_colors);
    auto same = [](const std::shared_ptr<ComputedStyle>& x, const std::shared_ptr<ComputedStyle>& y) {
        return x == y || (x && y && compare_styles(*x, *y) == StyleChange::None);
    };
    if (same(a.before_style, b.before_style)) t.before_style = b.before_style;
    if (same(a.after_style, b.after_style)) t.after_style = b.after_style;
    if (same(a.marker_style, b.marker_style)) t.marker_style = b.marker_style;
    const PseudoStyles &p = *a.pseudos, &q = *b.pseudos;
    if (same(p.placeholder, q.placeholder) && same(p.first_letter, q.first_letter) && same(p.backdrop, q.backdrop) && same(p.file_button, q.file_button)) t.pseudos = b.pseudos;
    t.scrollbar_width = b.scrollbar_width;
    t.scrollbar_hidden = b.scrollbar_hidden;
    if (t == b) return StyleChange::None;
    copy_paint_style(t, b);
    return t == b ? StyleChange::Paint : StyleChange::Layout;
}

const CustomPropMap::Entry* CustomPropMap::find_local(std::string_view key) const noexcept {
    if (large) {
        auto it = large->find(key);
        return (it != large->end()) ? &it->second : nullptr;
    }
    for (const auto& e : local) {
        if (e.kv.first == key) return &e;
    }
    return nullptr;
}

CustomPropMap::Entry* CustomPropMap::find_local_mut(std::string_view key) noexcept {
    if (large) {
        auto it = large->find(key);
        return (it != large->end()) ? &it->second : nullptr;
    }
    for (auto& e : local) {
        if (e.kv.first == key) return &e;
    }
    return nullptr;
}

const std::pair<std::string, std::string>* CustomPropMap::lookup_pair(std::string_view key) const noexcept {
    if (non_inheriting_defaults) {
        auto nit = non_inheriting_defaults->find(key);
        if (nit != non_inheriting_defaults->end()) {
            if (has_non_inheriting_local) {
                if (const Entry* e = find_local(key)) {
                    return e->removed ? nullptr : &e->kv;
                }
            }
            return nit->second.second.empty() ? nullptr : &nit->second;
        }
    }
    for (const CustomPropMap* cur = this; cur; cur = cur->parent.get()) {
        if (const Entry* e = cur->find_local(key)) {
            return e->removed ? nullptr : &e->kv;
        }
    }
    return nullptr;
}

void CustomPropMap::set_local(std::string_view key, std::string_view value) {
    passes = nullptr;
    if (non_inheriting_defaults && non_inheriting_defaults->find(key) != non_inheriting_defaults->end()) {
        has_non_inheriting_local = true;
    }
    if (Entry* e = find_local_mut(key)) {
        e->kv.second.assign(value.data(), value.size());
        e->removed = false;
        return;
    }
    if (!large && local.size() >= kPromoteThreshold) {
        large = std::make_unique<LargeTable>();
        large->reserve(local.size() * 2 + 8);
        for (auto& e : local) {
            std::string k = e.kv.first;
            large->emplace(std::move(k), std::move(e));
        }
        local.clear();
        local.shrink_to_fit();
    }
    if (large) {
        std::string k(key);
        Entry ent{{k, std::string(value)}, false};
        large->emplace(std::move(k), std::move(ent));
    } else {
        local.push_back({{std::string(key), std::string(value)}, false});
    }
}

void CustomPropMap::erase_local(std::string_view key) {
    passes = nullptr;
    if (non_inheriting_defaults && non_inheriting_defaults->find(key) != non_inheriting_defaults->end()) {
        has_non_inheriting_local = true;
    }
    if (Entry* e = find_local_mut(key)) {
        e->kv.second.clear();
        e->removed = true;
        return;
    }
    if (!large && local.size() >= kPromoteThreshold) {
        large = std::make_unique<LargeTable>();
        large->reserve(local.size() * 2 + 8);
        for (auto& e : local) {
            std::string k = e.kv.first;
            large->emplace(std::move(k), std::move(e));
        }
        local.clear();
        local.shrink_to_fit();
    }
    if (large) {
        std::string k(key);
        Entry ent{{k, {}}, true};
        large->emplace(std::move(k), std::move(ent));
    } else {
        local.push_back({{std::string(key), {}}, true});
    }
}

// A name of font-family as getComputedStyle() gives it: in quotes unless it is one identifier
namespace {
struct FamilyName {
    std::string name; // without quotes and escapes
    bool quoted = false;
};

bool is_one_of(std::string_view word, std::initializer_list<std::string_view> words) {
    return std::any_of(words.begin(), words.end(), [&](std::string_view w) { return ascii_ieq(word, w); });
}

bool is_font_identifier(std::string_view w) {
    size_t i = !w.empty() && w[0] == '-' ? 1 : 0;
    const auto begins = [](char c) { return is_ascii_alpha(c) || c == '_' || c == '\\' || static_cast<unsigned char>(c) >= 0x80; };
    if (i == w.size() || !(begins(w[i]) || (i && w[i] == '-'))) return false;
    for (; i < w.size(); ++i) {
        if (w[i] == '\\' ? ++i == w.size() : !begins(w[i]) && !is_ascii_digit(w[i]) && w[i] != '-') return false;
    }
    return true;
}

// CSS Fonts 4, 2.1: strings, or identifiers with spaces between them; empty if the list is invalid
std::vector<FamilyName> family_names(std::string_view val) {
    std::vector<FamilyName> out;
    for (;;) {
        val = trim_view(val);
        if (val.empty()) return {};
        FamilyName f;
        if (val[0] == '"' || val[0] == '\'') {
            const size_t end = find_unescaped(val, val[0], 1); // the end of the value also ends the string
            f = {unescape_css_string(val.substr(1, end - 1)), true};
            val = trim_view(val.substr(std::min(end + 1, val.size())));
        } else {
            std::string_view first;
            size_t count = 0;
            while (!val.empty() && val[0] != ',') {
                size_t end = 0;
                while (end < val.size() && val[end] != ',' && !is_ascii_space(val[end])) end += val[end] == '\\' ? 2 : 1;
                const std::string_view word = val.substr(0, end);
                if (!is_font_identifier(word)) return {};
                if (count++ == 0) first = word;
                f.name += (f.name.empty() ? "" : " ") + unescape_css_string(word);
                val = trim_view(val.substr(word.size()));
            }
            if (count == 0 || (count == 1 && is_one_of(first, {"inherit", "initial", "unset", "revert", "revert-layer", "default"}))) return {};
            if (count > 1 && is_one_of(first, {"serif", "sans-serif", "monospace", "cursive", "fantasy", "system-ui", "math"})) return {};
        }
        out.push_back(std::move(f));
        if (val.empty()) return out;
        if (val[0] != ',') return {};
        val.remove_prefix(1);
    }
}

// CSSOM: a name that is one identifier loses its quotes, unless it would be a keyword then
std::string family_text(const FamilyName& f) {
    if (is_one_of(f.name, {"sans-serif", "serif", "monospace", "cursive", "fantasy", "math", "system-ui"})) return f.quoted ? '"' + f.name + '"' : ascii_lower(f.name);
    const auto plain = [](char c) { return is_ascii_alpha(c) || is_ascii_digit(c) || c == '-' || c == '_' || static_cast<unsigned char>(c) >= 0x80; };
    if (!f.name.empty() && !is_ascii_digit(f.name[0]) && std::all_of(f.name.begin(), f.name.end(), plain) &&
        !is_one_of(f.name, {"inherit", "initial", "unset", "revert", "revert-layer", "default"})) return f.name;
    std::string text = "\"";
    for (const char c : f.name) (c == '"' || c == '\\' ? text += '\\' : text) += c;
    return text + '"';
}

std::string family_list_text(const std::vector<FamilyName>& families) {
    std::string text;
    for (const FamilyName& f : families) text += (text.empty() ? "" : ", ") + family_text(f);
    return text;
}
} // namespace

std::string font_family_list_text(std::string_view val) { return family_list_text(family_names(val)); }

std::string font_face_family(std::string_view val) {
    const auto families = family_names(val);
    return families.size() == 1 ? normalize_font_family_name(families[0].name) : std::string();
}

bool parse_css_filter(std::string_view val, float font_px, float vw, float vh, FilterList& out) {
    out.clear();
    return !trim_view(val).empty() && parse_filter_list(val, out, Color::black(), font_px, 16.0f, vw, vh);
}

bool parse_css_dimension(std::string_view val, float font_px, float vw, float vh, float& px, std::string& text) {
    val = trim_view(val);
    float number = 0.0f;
    const size_t at = scan_css_number(val, number);
    Length l;
    if (at == 0 || at == val.size() || val[at] == '%' || !parse_length(val, l, font_px, 16.0f, vw, vh) || l.unit == Length::Unit::Fr) return false;
    px = l.resolve(0.0f, font_px, 16.0f, vw, vh);
    char buf[32];
    std::snprintf(buf, sizeof buf, "%g", static_cast<double>(number));
    text = buf + ascii_lower(val.substr(at));
    return true;
}

namespace {
// What a value of font-family gives
struct ParsedFamilies {
    bool valid = false, named = false;
    FontFamily generic{};
    std::shared_ptr<const FontFamilyList> stack;
};

ParsedFamilies parse_families(std::string_view val) {
    ParsedFamilies out;
    const std::vector<FamilyName> families = family_names(val);
    if (families.empty()) return out;
    std::string text = family_list_text(families);
    std::vector<std::string> names;
    auto add = [&](std::string name) { if (std::find(names.begin(), names.end(), name) == names.end()) names.push_back(std::move(name)); };
    for (const FamilyName& f : families) {
        std::string norm = normalize_font_family_name(f.name);
        if (norm.empty()) continue;
        // CSS Fonts 4, 2.1.1. Names like ui-serif that mean nothing on this system are like those of missing fonts, math too.
        // Font configurations know serif, sans and monospace as names as well.
        if (norm == "system-ui" || (!f.quoted && (norm == "sans-serif" || norm == "cursive" || norm == "fantasy"))) norm = generic_font_name(FontFamily::Sans);
        else if (norm == "serif") norm = generic_font_name(FontFamily::Serif);
        else if (norm == "monospace") norm = generic_font_name(FontFamily::Mono);
        else if (!f.quoted && norm == "emoji") norm = kEmojiFontName;
        else if (norm == "sans") add(std::exchange(norm, generic_font_name(FontFamily::Sans)));
        add(std::move(norm));
    }

    // The family after the list: the last one if it is generic, or else the standard font
    FontFamily last{};
    const bool has_generic = !names.empty() && is_generic_font_name(names.back(), last);
    if (!names.empty()) out.generic = has_generic ? last : FontFamily::Serif;
    out.valid = true;
    out.named = !names.empty();
    if (has_generic && (names.size() > 1 || text.find('-') == std::string::npos || ascii_ieq(text, "sans-serif"))) names.pop_back();

    if (!names.empty()) {
        auto list = std::make_shared<FontFamilyList>(*make_font_family_list(std::move(names), has_generic));
        list->text = std::move(text);
        out.stack = std::move(list);
    }
    return out;
}

#ifndef BRWSR_KRNL
std::mutex g_families_mu;
#endif

// Pages have few lists, which all their elements name again and again
ParsedFamilies cached_families(std::string_view val) {
    constexpr size_t kMaxText = 2048, kMaxLists = 1024;
    if (val.size() > kMaxText) return parse_families(val);
    static auto* known = new std::unordered_map<std::string, ParsedFamilies>();
    std::string key(val);
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lock(g_families_mu);
#endif
    if (const auto it = known->find(key); it != known->end()) return it->second;
    if (known->size() >= kMaxLists) known->clear();
    return known->emplace(std::move(key), parse_families(val)).first->second;
}
} // namespace

bool is_font_family_list(std::string_view val) { return cached_families(val).valid; }

void parse_css_font_family(std::string_view val, FontFamily& out_generic,
                           std::shared_ptr<const FontFamilyList>& out_stack) {
    ParsedFamilies got = cached_families(val);
    if (!got.valid) return;
    if (got.named) out_generic = got.generic;
    out_stack = std::move(got.stack);
}

const ComputedStyle* part_style(const ComputedStyle& st, size_t part) {
    switch (part) {
    case kElement: return &st;
    case kMarker: return st.marker_style.get();
    case kBefore: return st.before_style.get();
    case kBackdrop: return st.pseudos->backdrop.get();
    case kFileButton: return st.pseudos->file_button.get();
    case kPlaceholder: return st.pseudos->placeholder.get();
    case kAfter: return st.after_style.get();
    default: return nullptr;
    }
}

void set_part_style(ComputedStyle& st, size_t part, std::shared_ptr<ComputedStyle> style) {
    if (part == kElement || part_style(st, part) == style.get()) return;
    if (part == kMarker) st.marker_style = std::move(style);
    else if (part == kBefore) st.before_style = std::move(style);
    else if (part == kAfter) st.after_style = std::move(style);
    else st.pseudos.edit().*(part == kBackdrop ? &PseudoStyles::backdrop : part == kFileButton ? &PseudoStyles::file_button : &PseudoStyles::placeholder) = std::move(style);
}

const char* part_name(size_t part) {
    static constexpr const char* kNames[kStyleParts] = {"", "::marker", "::before", "::backdrop", "::file-selector-button", "::placeholder", "::after"};
    return kNames[part];
}

size_t part_named(std::string_view pseudo) {
    size_t part = kStyleParts;
    while (--part && !ascii_ieq(pseudo, part_name(part))) {}
    return part;
}

bool has_transitions(const ComputedStyle& st) {
    for (size_t i = 0; i < kStyleParts; ++i) if (const ComputedStyle* const s = part_style(st, i); s && s->transition.p) return true;
    return false;
}

bool stays_shown(const ComputedStyle& st) {
    if (!st.transition.p) return false;
    const TransitionStyle& list = *st.transition.p;
    const auto lasts = [&](size_t i) {
        return AnimationStyle::at(list.discrete, i, false) && std::max(0.0, AnimationStyle::at(list.durations, i, 0.0)) + AnimationStyle::at(list.delays, i, 0.0) > 0.0;
    };
    for (size_t i = list.properties.size(); i-- > 0;) if (list.properties[i] == "display" || list.properties[i] == "all") return lasts(i);
    return list.properties.empty() && lasts(0);
}

bool takes_lengths(PropId id) { return length_use(id) != LengthUse::Other; }
bool has_length_quirk(PropId id) { return length_use(id) == LengthUse::Quirky; }

bool lacks_unit(std::string_view prop, std::string_view val) {
    return length_use(lookup_prop_id(prop)) != LengthUse::Other && !contains_var(val) && has_plain_number(val);
}

// For the grammars; the limits are for plain numbers only, the result of a math function is clamped
static bool is_value_of(const GrammarType& type, std::string_view s) {
    using Name = GrammarType::Name;
    const char c = s[0];
    const bool plain_number = is_ascii_digit(c) || c == '.' || c == '-' || c == '+', math = !plain_number && s.back() == ')' && is_math_function(s), numeric = math || plain_number;
    const auto within = [&](double v) { return math || (v >= type.least && v <= type.most); };
    CssNumber n;
    const auto number = [&](CssNumber::Type t) { return numeric && parse_css_number(s, n) && n.type == t && within(n.value); };
    const auto length = [&](bool percent, bool plain) {
        Length l;
        if (!numeric || !parse_length(s, l) || l.is_auto() || l.is_intrinsic() || l.unit == Length::Unit::Fr) return false;
        if (has_plain_number(s) || (math && parse_css_number(s, n) && n.type == CssNumber::Type::Number)) return false;
        if (math) return percent || (!l.math && l.calc_pct == 0.0f && l.unit != Length::Unit::Percent);
        return (l.unit == Length::Unit::Percent ? percent : plain) && within(l.value);
    };
    switch (type.name) {
    case Name::Anchored: { // takes anchor(), or with 0 anchor-size()
        bool fits = has_anchor_call(s);
        const std::string plain = fits ? replace_anchor_calls(s, [&](const AnchorCall& call) { fits &= call.size || type.least < 0.0; return std::string("1px"); }) : std::string();
        return fits && is_value_of({Name::LengthPercentage, -std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity()}, plain);
    }
    case Name::Area: return !position_area_text(s).empty();
    case Name::NotAuto: return !ascii_ieq(s, "auto") && is_value_of({Name::Ident, -1.0, -1.0}, s);
    case Name::Dashed: return s.size() > 2 && s.starts_with("--") && is_value_of({Name::Ident, -1.0, -1.0}, s);
    case Name::Length: return length(false, true);
    case Name::Percentage: return number(CssNumber::Type::Percent);
    case Name::LengthPercentage: return length(true, true);
    case Name::Number: return number(CssNumber::Type::Number);
    case Name::LineNumber:
    case Name::Integer: return number(CssNumber::Type::Number) && (math || s.find_first_of(".eE") == std::string_view::npos) && (type.name == Name::Integer || n.value != 0.0);
    case Name::Angle: {
        float degrees;
        return type.least == 0.0 ? numeric && parse_degrees(s, degrees) : number(CssNumber::Type::Angle);
    }
    case Name::Time: return number(CssNumber::Type::Time);
    case Name::Flex: {
        float v = 0.0f;
        return numeric && !math && ascii_ieq(s.substr(scan_css_number(s, v)), "fr") && within(v);
    }
    case Name::Resolution: {
        float v = 0.0f;
        const std::string_view unit = numeric && !math ? s.substr(scan_css_number(s, v)) : std::string_view();
        return (ascii_ieq(unit, "x") || ascii_ieq(unit, "dppx") || ascii_ieq(unit, "dpi") || ascii_ieq(unit, "dpcm")) && within(v);
    }
    case Name::Color: {
        Color color;
        return !numeric && parse_css_color_with_current(s, Color::black(), color);
    }
    case Name::Url: return ascii_istarts_with(s, "url(") && s.back() == ')';
    case Name::String: return s.size() > 1 && (c == '"' || c == '\'') && s.back() == c && (type.least < 0.0 || static_cast<double>(s.size() - 2) == type.least);
    case Name::LineIdent:
    case Name::Ident:
        for (const std::string_view word : {"inherit", "initial", "unset", "revert", "revert-layer", "default"}) if (ascii_ieq(s, word)) return false;
        if (type.name == Name::Ident ? ascii_ieq(s, "none") : ascii_ieq(s, "auto") || ascii_ieq(s, "span")) return false;
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '\\') { ++i; continue; }
            if (!is_ascii_alpha(s[i]) && s[i] != '-' && s[i] != '_' && static_cast<unsigned char>(s[i]) < 0x80 && (!is_ascii_digit(s[i]) || !i || (i == 1 && c == '-'))) return false;
        }
        return s != "-";
    case Name::Any: return true;
    case Name::LineName: return c == '[' && s.back() == ']';
    }
    return false;
}

bool supports_declaration(std::string_view prop, std::string_view val) {
    std::string tokens_buf;
    if (!prop.starts_with("--")) val = standard_value(prop, separate_tokens(val, tokens_buf));
    const std::string_view written = prop;
    prop = standard_name(prop);
    if (prop.empty() || val.empty()) return false;
    if (prop.starts_with("--")) return true;
    const PropId pid = lookup_prop_id(prop);
    if (pid == PropId::Unknown || prop.starts_with("-moz-") || prop.starts_with("-ms-")) return false;
    const auto one_of = [&](std::initializer_list<std::string_view> words) { return std::find(words.begin(), words.end(), val) != words.end(); };
    if (one_of({"inherit", "initial", "unset", "revert", "revert-layer"}) || contains_var(val)) return true;
    if (lacks_unit(prop, val)) return false;
    if (pid == PropId::PositionArea) return ascii_ieq(val, "none") || !position_area_text(val).empty();
    GrammarMatch match = match_property(written, val, is_value_of); // a prefixed name can take more
    if (match == GrammarMatch::None && written != prop) match = match_property(prop, val, is_value_of);
    if (match != GrammarMatch::None) return match == GrammarMatch::Yes;
    if (pid == PropId::SvgStyle && (prop == "marker" || is_svg_property(prop))) {
        std::string text;
        return parse_svg_property(prop == "marker" ? "marker-start" : prop, val, 16.0f, 16.0f, 1280.0f, 800.0f, text);
    }
    switch (pid) {
    case PropId::Display:
        return !single_display(val).empty();
    case PropId::Position: return one_of({"static", "relative", "absolute", "fixed", "sticky"});
    case PropId::ZIndex:
    case PropId::Order: {
        int n = 0;
        return (pid == PropId::ZIndex && val == "auto") || parse_integer(val, n);
    }
    case PropId::Fill: {
        std::string text;
        return parse_svg_property("stroke", val, 16.0f, 16.0f, 1280.0f, 800.0f, text); // has the same values
    }
    case PropId::AspectRatio: {
        float ratio;
        bool with_auto;
        return parse_aspect_ratio(val, ratio, with_auto);
    }
    case PropId::BorderRadius:
    case PropId::BorderTopLeftRadius:
    case PropId::BorderTopRightRadius:
    case PropId::BorderBottomLeftRadius:
    case PropId::BorderBottomRightRadius: {
        CornerStyle c;
        return parse_corners(val, pid, 16.0f, 16.0f, 1280.0f, 800.0f, c);
    }
    case PropId::BorderImage:
    case PropId::BorderImageSource:
    case PropId::BorderImageSlice:
    case PropId::BorderImageWidth:
    case PropId::BorderImageOutset:
    case PropId::BorderImageRepeat: {
        BorderImage b;
        return parse_border_image(val, pid, {Color::black(), 16.0f, 16.0f, 1280.0f, 800.0f}, b);
    }
    case PropId::GridTemplateAreas: {
        GridAreas areas;
        return ascii_ieq(val, "none") || parse_grid_areas(val, areas);
    }
    case PropId::GridTemplateColumns:
    case PropId::GridTemplateRows: return val.find("masonry") == std::string_view::npos;
    case PropId::Font: {
        ComputedStyle st;
        return parse_font_shorthand(val, st);
    }
    case PropId::JustifyContent:
    case PropId::AlignContent:
    case PropId::PlaceContent:
    case PropId::AlignItems:
    case PropId::JustifyItems:
    case PropId::AlignSelf:
    case PropId::JustifySelf:
    case PropId::PlaceItems:
    case PropId::PlaceSelf: {
        if (pid != PropId::AlignContent && pid != PropId::PlaceContent && ascii_ieq(val, "anchor-center")) return pid == PropId::AlignSelf || pid == PropId::JustifySelf || pid == PropId::PlaceSelf;
        ComputedStyle st;
        return apply_alignment(pid, val, st);
    }
    default: return known_keyword(pid, val);
    }
}

std::string line_part(std::string_view value, std::string_view part) {
    LineParts line;
    if (!parse_line(value, line, 16.0f, 16.0f, 0.0f, 0.0f, Color::black(), true) && !parse_line(value, line = {}, 16.0f, 16.0f, 0.0f, 0.0f, Color::black())) return {};
    for (std::string_view t : split_css_tokens(value)) {
        BorderStyle style;
        float w;
        const bool is_style = parse_line_style(t, style) || parse_line_style(t, style, true);
        const bool is_width = !is_style && parse_line_width(t, w, 16.0f, 16.0f, 0.0f, 0.0f);
        if (part == (is_style ? "style" : is_width ? "width" : "color")) return std::string(t);
    }
    return "initial";
}

bool media_length(std::string_view s, const MediaEnv& env, float& px) {
    Length len;
    if (!parse_length(s, len, env.em, env.rem, env.vw, env.vh) || !is_fixed_size(len) || len.unit == Length::Unit::Percent) return false;
    px = len.resolve(0.0f, env.em, env.rem, env.vw, env.vh);
    return true;
}

float source_size(std::string_view sizes, const MediaEnv& env) {
    for (size_t i = 0; i < sizes.size();) {
        size_t end = i;
        for (int depth = 0; end < sizes.size() && (depth > 0 || sizes[end] != ','); ++end) depth += sizes[end] == '(' ? 1 : sizes[end] == ')' ? -1 : 0;
        const std::string_view item = trim_view(sizes.substr(i, end - i));
        i = end + 1;
        // The last component is the length, all before it the condition
        size_t at = item.size();
        for (int depth = 0; at > 0 && (depth > 0 || !is_ascii_space(item[at - 1])); --at) depth += item[at - 1] == ')' ? 1 : item[at - 1] == '(' ? -1 : 0;
        const std::string_view condition = trim_view(item.substr(0, at));
        float px = 0.0f;
        if (!media_length(item.substr(at), env, px)) continue;
        if (px >= 0.0f && (condition.empty() || eval_media_query(condition, env))) return px;
    }
    return env.vw;
}


bool parse_font_shorthand(std::string_view val, ComputedStyle& st, const ComputedStyle* parent, float root_px, float vw, float vh) {
    ComputedStyle out = st;
    const ComputedStyle initial;
    if (!parent) parent = &initial;
    out.font_size = -1.0f;
    parse_font(out, parent, trim_view(val), parent->font_size, root_px, vw, vh);
    if (!(out.font_size >= 0.0f)) return false;
    st = std::move(out);
    return true;
}

PropertyRegistration register_property(Document& doc, PropertyRule rule) {
    if (rule.name.size() < 3 || !rule.name.starts_with("--") || !is_property_syntax(rule.syntax)) return PropertyRegistration::Invalid;
    if (trim_view(rule.syntax) != "*") {
        // The same for every element: neither var() nor a font counts
        const auto value = [&](float font) { return computed_by_syntax(rule.syntax, rule.initial_value, Color(), font, font, 1000.0f, 1000.0f); };
        if (rule.initial_value.empty() || contains_var(rule.initial_value) || value(16.0f) != value(32.0f) ||
            !validate_property_syntax(rule.syntax, rule.initial_value, Color(), 16.0f, 16.0f, 1000.0f, 1000.0f)) return PropertyRegistration::Invalid;
    } else if (contains_var(rule.initial_value)) return PropertyRegistration::Invalid;
    auto sheet = std::make_shared<Stylesheet>(parse_css({}));
    if (doc.registered_properties) sheet->properties = doc.registered_properties->properties;
    for (const PropertyRule& known : sheet->properties)
        if (known.name == rule.name) return PropertyRegistration::Known;
    sheet->properties.push_back(std::move(rule));
    doc.registered_properties = std::move(sheet);
    return PropertyRegistration::Done;
}

} // namespace brwsr
