// Computed CSS3/4 style representation, cascade, logical properties & inheritance
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/color.h"
#include "css/filter_ops.h"
#include "css/anchor.h"
#include "css/css.h"
#include "css/length_math.h"
#include "gfx/matrix.h"
#include "html/dom.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace brwsr {

enum class Display : uint8_t {
    None,
    Contents,
    Block,
    Inline,
    InlineBlock,
    Flex,
    InlineFlex,
    Grid,
    InlineGrid,
    Table,
    TableRow,
    TableCell,
    ListItem,
    TableRowGroup,
    TableCaption,
    TableColumn,
};

enum class Position : uint8_t { Static, Relative, Absolute, Fixed, Sticky };
enum class FloatMode : uint8_t { None, Left, Right };
enum class ClearMode : uint8_t { None, Left, Right, Both };
enum class BoxSizing : uint8_t { ContentBox, BorderBox };
enum class FlexDir : uint8_t { Row, RowReverse, Column, ColumnReverse };
enum class FlexWrap : uint8_t { NoWrap, Wrap, WrapReverse };
enum class JustifyContent : uint8_t { FlexStart, FlexEnd, Center, SpaceBetween, SpaceAround, SpaceEvenly, Stretch, Start, End, Left, Right, Baseline, LastBaseline }; // Stretch: the initial value, `normal`; the start in flex boxes. The last two only for align-content
enum class AlignItems : uint8_t { Stretch, FlexStart, FlexEnd, Center, Auto, Baseline, LastBaseline, Start, End, SelfStart, SelfEnd, Left, Right }; // Left and Right only for justify-*
// CSS Align 4.4: `safe` and `unsafe` are bits beside the value
template <typename T> constexpr T safe_align(T v) { return static_cast<T>(static_cast<uint8_t>(v) | 0x80); }
template <typename T> constexpr bool is_safe_align(T v) { return static_cast<uint8_t>(v) & 0x80; }
template <typename T> constexpr T unsafe_align(T v) { return static_cast<T>(static_cast<uint8_t>(v) | 0x40); }
template <typename T> constexpr bool is_unsafe_align(T v) { return static_cast<uint8_t>(v) & 0x40; }
template <typename T> constexpr T plain_align(T v) { return static_cast<T>(static_cast<uint8_t>(v) & 0x3f); }
enum class TextAlign : uint8_t { Left, Center, Right, Justify, Auto, Start, End };
enum class BlockAlign : uint8_t { None, Left, Center, Right }; // of the children, from text-align: -webkit-*
enum class TextTransform : uint8_t { None, Uppercase, Lowercase, Capitalize };
enum class WhiteSpace : uint8_t { Normal, NoWrap, Pre, PreWrap, PreLine };
enum class Overflow : uint8_t { Visible, Hidden, Clip, Scroll, Auto };
enum class FontFamily : uint8_t { Sans, Serif, Mono };

// Radii of the elliptical corners of a box in pixels: top-left, top-right, bottom-right, bottom-left, first along x, then along y
struct CornerRadii {
    float tl = 0.0f, tr = 0.0f, br = 0.0f, bl = 0.0f;
    float tl_y = 0.0f, tr_y = 0.0f, br_y = 0.0f, bl_y = 0.0f;

    constexpr CornerRadii() = default;
    constexpr CornerRadii(float a, float b, float c, float d) : CornerRadii(a, b, c, d, a, b, c, d) {}
    constexpr CornerRadii(float a, float b, float c, float d, float ay, float by, float cy, float dy)
        : tl(a), tr(b), br(c), bl(d), tl_y(ay), tr_y(by), br_y(cy), bl_y(dy) {}
    constexpr bool operator==(const CornerRadii&) const = default;

    static constexpr CornerRadii zero() { return {}; }
    static constexpr CornerRadii uniform(float r) { return {r, r, r, r}; }
    constexpr bool any() const { return (tl > 0.0f && tl_y > 0.0f) || (tr > 0.0f && tr_y > 0.0f) || (br > 0.0f && br_y > 0.0f) || (bl > 0.0f && bl_y > 0.0f); }
    constexpr float max_radius() const { return std::max({tl, tr, br, bl, tl_y, tr_y, br_y, bl_y}); }
    constexpr CornerRadii scaled(float s) const { return {tl * s, tr * s, br * s, bl * s, tl_y * s, tr_y * s, br_y * s, bl_y * s}; }
    // Those of a box whose sides lie further out; a square corner stays one
    constexpr CornerRadii grown(float top, float right, float bottom, float left) const {
        const auto corner = [](float& x, float& y, float dx, float dy) {
            x = x > 0.0f ? x + dx : 0.0f;
            y = y > 0.0f ? y + dy : 0.0f;
            if (!(x > 0.0f && y > 0.0f)) x = y = 0.0f;
        };
        CornerRadii r = *this;
        corner(r.tl, r.tl_y, left, top);
        corner(r.tr, r.tr_y, right, top);
        corner(r.br, r.br_y, right, bottom);
        corner(r.bl, r.bl_y, left, bottom);
        return r;
    }
    constexpr CornerRadii grown(float by) const { return grown(by, by, by, by); }
    // Scaled down together until they fit into w x h (CSS Backgrounds 3, 4.5)
    constexpr CornerRadii fitted(float w, float h) const {
        const CornerRadii r = grown(0.0f);
        float f = 1.0f;
        const auto limit = [&](float sum, float len) {
            if (sum > len) f = std::min(f, len > 0.0f ? len / sum : 0.0f);
        };
        limit(r.tl + r.tr, w);
        limit(r.bl + r.br, w);
        limit(r.tl_y + r.bl_y, h);
        limit(r.tr_y + r.br_y, h);
        return f < 1.0f ? r.scaled(f) : r;
    }
};

// A generic family within a list of names, as no font is called
inline constexpr const char* kEmojiFontName = "\x02""e";
inline std::string generic_font_name(FontFamily f) { return {'\x02', static_cast<char>('0' + static_cast<int>(f))}; }
inline bool is_generic_font_name(std::string_view name, FontFamily& out) {
    if (name.size() != 2 || name[0] != '\x02' || name[1] < '0' || name[1] > '2') return false;
    out = static_cast<FontFamily>(name[1] - '0');
    return true;
}

// What font-synthesis turns off
inline constexpr uint8_t kSynthWeight = 1, kSynthStyle = 2, kSynthSmallCaps = 4;

// The place of text on the axes of a variable font, beside weight and slope
struct FontAxes {
    float stretch = 100.0f; // percent
    bool optical = true;    // font-optical-sizing
    std::vector<std::pair<uint32_t, float>> settings; // font-variation-settings, by tag

    bool operator==(const FontAxes&) const = default;
    uint32_t hash() const {
        uint32_t h = 2166136261u ^ static_cast<uint32_t>(optical);
        const auto mix = [&](const auto& v) {
            uint32_t w;
            static_assert(sizeof v == sizeof w);
            std::memcpy(&w, &v, sizeof w);
            h = (h ^ w) * 16777619u;
            h ^= h >> 15;
        };
        mix(stretch);
        for (const auto& [tag, v] : settings) { mix(tag); mix(v); }
        return h;
    }
};

// Shared by styles and lists of families; empty for the usual place
struct FontAxesRef {
    std::shared_ptr<const FontAxes> p;
    uint32_t hash = 0;

    explicit operator bool() const noexcept { return p != nullptr; }
    FontAxes get() const { return p ? *p : FontAxes{}; }
    void set(FontAxes a) {
        p = a == FontAxes{} ? nullptr : std::make_shared<const FontAxes>(std::move(a));
        hash = p ? p->hash() : 0;
    }
    bool operator==(const FontAxesRef& o) const noexcept { return p == o.p || (p && o.p && hash == o.hash && *p == *o.p); }
};

// OpenType features that are set to other than their default: tag and value, by tag
using FontFeatures = std::vector<std::pair<uint32_t, uint32_t>>;
constexpr uint32_t font_tag(std::string_view t) {
    return static_cast<uint32_t>(static_cast<uint8_t>(t[0])) << 24 | static_cast<uint32_t>(static_cast<uint8_t>(t[1])) << 16 |
           static_cast<uint32_t>(static_cast<uint8_t>(t[2])) << 8 | static_cast<uint8_t>(t[3]);
}

// font-variant-numeric, in the order of the computed value
struct FontNumeric { std::string_view name, tag; };
inline constexpr FontNumeric kFontNumeric[] = {{"lining-nums", "lnum"}, {"oldstyle-nums", "onum"}, {"proportional-nums", "pnum"}, {"tabular-nums", "tnum"},
                                               {"diagonal-fractions", "frac"}, {"stacked-fractions", "afrc"}, {"ordinal", "ordn"}, {"slashed-zero", "zero"}};

// font-variant-east-asian, in the same way
inline constexpr FontNumeric kFontEastAsian[] = {{"jis78", "jp78"}, {"jis83", "jp83"}, {"jis90", "jp90"}, {"jis04", "jp04"}, {"simplified", "smpl"}, {"traditional", "trad"},
                                                 {"full-width", "fwid"}, {"proportional-width", "pwid"}, {"ruby", "ruby"}};

// font-variant-ligatures
inline constexpr FontNumeric kFontLigatures[] = {{"common-ligatures", "liga"}, {"no-common-ligatures", "liga"}, {"discretionary-ligatures", "dlig"}, {"no-discretionary-ligatures", "dlig"},
                                                 {"historical-ligatures", "hlig"}, {"no-historical-ligatures", "hlig"}, {"contextual", "calt"}, {"no-contextual", "calt"}};
inline constexpr uint8_t kNoCommonLigatures = 2, kNoLigatures = 0b10101010; // none

enum class FontCaps : uint8_t { Normal, Small, AllSmall, Petite, AllPetite, Unicase, Titling };
inline constexpr std::string_view kFontCapsNames[] = {"normal", "small-caps", "all-small-caps", "petite-caps", "all-petite-caps", "unicase", "titling-caps"};

// Normalized CSS font-family fallback stack (copy-on-write shared across styles, runs, and draw cmds).

// The last key that a font engine made of a list, for the state of its fonts that `tag` stands for. Threads may
// share a list: halves of two writers do not match. A copy starts without one, as it is there to be changed.
class FontKeyMemo {
public:
    FontKeyMemo() = default;
    FontKeyMemo(const FontKeyMemo&) noexcept {}
    FontKeyMemo& operator=(const FontKeyMemo&) noexcept { return set(0, 0), *this; }
    bool get(uint64_t tag, uint64_t& key) const noexcept {
        key = _key.load(std::memory_order_relaxed);
        return (_check.load(std::memory_order_relaxed) ^ key) == tag;
    }
    void set(uint64_t tag, uint64_t key) const noexcept {
        _key.store(key, std::memory_order_relaxed);
        _check.store(tag ^ key, std::memory_order_relaxed);
    }
private:
    mutable std::atomic<uint64_t> _key{0}, _check{0};
};

// A document for the font engine: the number of its page, and of its <iframe> there, 0 for the page itself
constexpr uint64_t font_scope(uint32_t page, uint32_t frame) { return static_cast<uint64_t>(page) << 32 | frame; }

// 0 without any
inline uint32_t font_feature_hash(const FontFeatures& features, FontCaps caps) {
    uint32_t out = caps == FontCaps::Normal ? 0u : (static_cast<uint32_t>(caps) * 0x9E3779B9u) | 1u;
    for (const auto& [tag, value] : features) out = ((out ^ tag) * 16777619u ^ value) * 16777619u | 1u;
    return out;
}

struct FontFamilyList {
    std::vector<std::string> names; // lowercased, unquoted family names in CSS priority order
    bool generic = false;           // a generic family follows them
    uint32_t hash = 0;              // non-zero FNV-1a hash of `names`
    bool ligatures = true;          // off for spaced letters, so that each keeps its place
    uint8_t no_synthesis = 0;       // kSynth...
    FontAxesRef axes;
    FontFeatures features;
    uint32_t feature_hash = 0;      // 0 without features
    bool kerning = true;
    FontCaps caps = FontCaps::Normal; // part of `feature_hash`
    uint64_t scope = 0;             // font_scope() of the document whose @font-face rules count
    std::string text;               // computed value of font-family
    FontKeyMemo engine_key;

    bool empty() const noexcept { return names.empty(); }
    uint32_t key() const noexcept { return hash ^ no_synthesis ^ axes.hash ^ feature_hash ^ (kerning ? 0u : 0x9E3779B9u) ^ static_cast<uint32_t>(scope ^ scope >> 32) * 0x9E3779B1u; }
    bool operator==(const FontFamilyList& o) const noexcept {
        return hash == o.hash && ligatures == o.ligatures && no_synthesis == o.no_synthesis && axes == o.axes && kerning == o.kerning && caps == o.caps && features == o.features && scope == o.scope && names == o.names;
    }
    bool operator!=(const FontFamilyList& o) const noexcept { return !(*this == o); }
};

inline std::string normalize_font_family_name(std::string_view raw) {
    auto is_ws = [](char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
    };
    size_t a = 0, b = raw.size();
    while (a < b && is_ws(raw[a])) ++a;
    while (b > a && is_ws(raw[b - 1])) --b;
    if (b - a >= 2 && ((raw[a] == '"' && raw[b - 1] == '"') ||
                       (raw[a] == '\'' && raw[b - 1] == '\''))) {
        ++a; --b;
        while (a < b && is_ws(raw[a])) ++a;
        while (b > a && is_ws(raw[b - 1])) --b;
    }
    std::string out;
    out.reserve(b - a);
    bool prev_ws = false;
    for (size_t i = a; i < b; ++i) {
        char c = raw[i];
        if (c == '\\' && i + 1 < b && (raw[i + 1] == '"' || raw[i + 1] == '\'' || raw[i + 1] == '\\')) {
            c = raw[++i];
        }
        if (is_ws(c)) {
            if (!prev_ws && !out.empty()) out.push_back(' ');
            prev_ws = true;
        } else {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            out.push_back(c);
            prev_ws = false;
        }
    }
    return out;
}

inline uint32_t hash_font_family_list(const std::vector<std::string>& names) {
    if (names.empty()) return 0;
    uint32_t h = 2166136261u;
    for (const auto& s : names) {
        for (unsigned char c : s) {
            h ^= c;
            h *= 16777619u;
        }
        h ^= 0xFFu;
        h *= 16777619u;
    }
    return h ? h : 1u;
}

inline std::shared_ptr<const FontFamilyList> make_font_family_list(std::vector<std::string> names, bool generic = false) {
    if (names.empty()) return nullptr;
    auto lst = std::make_shared<FontFamilyList>();
    lst->hash = hash_font_family_list(names);
    lst->names = std::move(names);
    lst->generic = generic;
    return lst;
}

inline bool font_family_lists_equal(const std::shared_ptr<const FontFamilyList>& a,
                                    const std::shared_ptr<const FontFamilyList>& b) noexcept {
    if (a.get() == b.get()) return true;
    if (!a || !b) return false;
    return *a == *b;
}

// Parse a CSS font-family declaration value into (generic fallback, normalized named stack).
void parse_css_font_family(std::string_view val, FontFamily& out_generic,
                           std::shared_ptr<const FontFamilyList>& out_stack);
// Names in quotes or of identifiers, with a comma between them
bool is_font_family_list(std::string_view val);
// Values outside of style sheets, as the canvas takes them: a list of filter functions, and one number with a unit, which `text` gets as it is read back
bool parse_css_filter(std::string_view val, float font_px, float vw, float vh, FilterList& out);
bool parse_css_dimension(std::string_view val, float font_px, float vw, float vh, float& px, std::string& text);
std::string font_family_list_text(std::string_view val);
std::string font_face_family(std::string_view val); // of @font-face, as it is looked up; empty if invalid
struct ComputedStyle;
// False, and no change, if it is not one. Relative sizes and weights are of `parent`
bool parse_font_shorthand(std::string_view val, ComputedStyle& st, const ComputedStyle* parent = nullptr, float root_px = 16.0f, float vw = 0.0f, float vh = 0.0f);
enum class ObjectFit : uint8_t { Fill, Cover, Contain, None, ScaleDown };
enum class BgSize : uint8_t { Auto, Cover, Contain, Explicit };
enum class WordBreak : uint8_t { Normal, KeepAll, BreakAll, BreakWord };
enum class OverflowWrap : uint8_t { Normal, BreakWord, Anywhere };
enum class Direction : uint8_t { Ltr, Rtl };
enum class UnicodeBidi : uint8_t { Normal, Embed, Isolate, Override, IsolateOverride, Plaintext };
// The side that start and end are on
constexpr TextAlign used_text_align(TextAlign a, Direction d) {
    if (a != TextAlign::Start && a != TextAlign::End) return a;
    return (a == TextAlign::Start) == (d == Direction::Ltr) ? TextAlign::Left : TextAlign::Right;
}
enum class WritingMode : uint8_t { HorizontalTb, VerticalRl, VerticalLr };
constexpr float kNormalLineHeight = -1.0f; // `normal`: the font decides

enum class VerticalAlign : uint8_t { Baseline, Top, Middle, Bottom, Sub, Super, TextTop, TextBottom, Length };
enum class BorderStyle : uint8_t { None, Hidden, Solid, Dashed, Dotted, Double, Groove, Ridge, Inset, Outset, Auto }; // Auto for outlines
struct GridAreaRect {
    int row_start = 1; // 1-based
    int row_span = 1;
    int col_start = 1; // 1-based
    int col_span = 1;

    bool operator==(const GridAreaRect&) const = default;
};

// With its own comparison: krnl's unordered_map has none
struct GridAreas : std::unordered_map<std::string, GridAreaRect> {
    int rows = 0, cols = 0; // also those with only dots

    bool operator==(const GridAreas& o) const {
        if (size() != o.size() || rows != o.rows || cols != o.cols) return false;
        for (const auto& [name, rect] : *this) {
            const auto it = o.find(name);
            if (it == o.end() || !(it->second == rect)) return false;
        }
        return true;
    }
};

struct GridLine {
    int line = 0;       // >0: 1-based from start (or Nth named line), <0: from explicit end (-1 = last), 0 = auto/default
    int span = 0;       // >0: explicit `span N` (or `span N <name>`)
    std::string name;   // optional <custom-ident> line name (empty if unnamed)
    bool is_auto() const { return line == 0 && span == 0 && name.empty(); }
    bool is_line() const { return span == 0 && (line != 0 || !name.empty()); }
    bool is_span() const { return span > 0; }
    bool operator==(const GridLine&) const = default;
};

using GridLineNameList = std::vector<std::vector<std::string>>;

struct Length {
    enum class Unit : uint8_t { Auto, Px, Percent, Em, Rem, Vw, Vh, Fr, Calc, MaxContent, MinContent, FitContent, Stretch };
    float value = 0.0f;
    float calc_pct = 0.0f; // for calc(pct% + px)
    Unit  unit = Unit::Auto;
    MathRef math{}; // for Calc: replaces both values; calc_pct is not 0 then

    bool operator==(const Length&) const = default;
    bool is_auto() const { return unit == Unit::Auto; }
    bool is_intrinsic() const {
        return unit == Unit::MaxContent || unit == Unit::MinContent || unit == Unit::FitContent;
    }
    static Length px(float v) { return {v, 0.0f, Unit::Px}; }
    static Length pct(float v) { return {v, 0.0f, Unit::Percent}; }
    static Length auto_len() { return {0.0f, 0.0f, Unit::Auto}; }
    static Length max_content() { return {0.0f, 0.0f, Unit::MaxContent}; }
    static Length min_content() { return {0.0f, 0.0f, Unit::MinContent}; }
    static Length fit_content() { return {0.0f, 0.0f, Unit::FitContent}; }
    static Length stretch() { return {0.0f, 0.0f, Unit::Stretch}; }
    static Length calc(float pct_v, float px_v) { return {px_v, pct_v, Unit::Calc}; }
    static Length math_expr(MathExpr expr) { return {0.0f, 1.0f, Unit::Calc, MathRef(std::move(expr))}; }

    float resolve(float ref_px, float font_px, float root_font_px, float vw, float vh) const {
        switch (unit) {
        case Unit::Auto:       return 0.0f;
        case Unit::MaxContent:
        case Unit::MinContent:
        case Unit::FitContent: return 0.0f;
        case Unit::Stretch:    return ref_px; // the margin box; the layout knows the margins
        case Unit::Px:         return value;
        case Unit::Percent:    return limit_length(ref_px * (value * 0.01f));
        case Unit::Em:         return limit_length(value * font_px);
        case Unit::Rem:        return limit_length(value * root_font_px);
        case Unit::Vw:         return limit_length(vw * (value * 0.01f));
        case Unit::Vh:         return limit_length(vh * (value * 0.01f));
        case Unit::Fr:         return value;
        case Unit::Calc:       return math ? math.eval(ref_px) : limit_length(ref_px * (calc_pct * 0.01f) + value);
        }
        return 0.0f;
    }
};

// border-radius, clockwise from the top left corner
struct CornerStyle {
    std::array<Length, 4> x, y;

    CornerStyle() { x.fill(Length::px(0.0f)); y = x; }
    bool operator==(const CornerStyle&) const = default;
    static CornerStyle circle(float r) {
        CornerStyle c;
        c.x.fill(Length::px(r));
        c.y = c.x;
        return c;
    }
};

// Shared by styles; empty for square corners
struct CornerStyleRef {
    std::shared_ptr<const CornerStyle> p;

    explicit operator bool() const { return p != nullptr; }
    CornerStyle get() const { return p ? *p : CornerStyle{}; }
    void set(const CornerStyle& c) { p = c == CornerStyle{} ? nullptr : std::make_shared<const CornerStyle>(c); }
    bool operator==(const CornerStyleRef& o) const { return p == o.p || (p && o.p && *p == *o.p); }
};

struct GridTrack {
    Length min_len = Length::auto_len();
    Length max_len = Length::auto_len();
    bool   is_minmax = false;

    static GridTrack single(Length l) { return {l, l, false}; }
    static GridTrack minmax(Length lo, Length hi) { return {lo, hi, true}; }
    static GridTrack fit_content(Length limit) { return {limit, Length::fit_content(), false}; }
    bool operator==(const GridTrack&) const = default;
    bool is_auto() const { return !is_minmax && max_len.is_auto(); }
    bool is_intrinsic() const { return !is_minmax && max_len.is_intrinsic(); }
};

// repeat(auto-fill | auto-fit, ...): layout sets the count when it knows the size of the grid
struct GridAutoRepeat {
    std::vector<GridTrack> tracks;     // of one repetition; empty without such a repeat()
    size_t at = 0;                     // where they are in the track list
    size_t count = 1;                  // how often they are there now
    bool fit = false;                  // auto-fit: no more tracks than the items need
    GridLineNameList line_names = {};       // M + 1 line name buckets of one repetition, or empty if unnamed
    std::vector<std::string> before_names = {}; // line names attached directly before repeat()
    std::vector<std::string> after_names = {};  // line names attached directly after repeat()
    std::vector<std::array<uint32_t, 3>> fixed = {}; // the repeat() with a number: place, tracks, times

    bool operator==(const GridAutoRepeat&) const = default;
};

struct Edges {
    Length top = Length::px(0), right = Length::px(0), bottom = Length::px(0), left = Length::px(0);

    bool operator==(const Edges&) const = default;
};

enum class ContainerType : uint8_t { Normal, InlineSize, Size };

enum class ScrollbarWidth : uint8_t { Auto, Thin, None };

inline constexpr std::string_view kResizeNames[] = {"none", "both", "horizontal", "vertical", "inline", "block"};

struct ScrollbarColors {
    CssColor thumb, track;
    bool operator==(const ScrollbarColors&) const = default;
};

enum class Hyphens : uint8_t { Manual, None, Auto }; // without dictionaries, auto is like manual

enum class SnapAlign : uint8_t { None, Start, End, Center };
enum class Overscroll : uint8_t { Auto, Contain, None };

// scroll-behavior, scroll-padding, scroll-margin, scroll-snap-*, overscroll-behavior
// Scroll-driven Animations 1
enum class TimelineAxis : uint8_t { Block, Inline, X, Y };

// One of animation-timeline
struct TimelineUse {
    enum class Kind : uint8_t { Auto, None, Named, Scroll, View };
    enum class Scroller : uint8_t { Nearest, Root, Self };
    Kind kind = Kind::Auto;
    TimelineAxis axis = TimelineAxis::Block;
    Scroller scroller = Scroller::Nearest;
    std::string name;
    Length inset_start, inset_end;

    bool operator==(const TimelineUse&) const = default;
};

// One of animation-range-start or -end; Whole: a place of the whole timeline
struct TimelineEdge {
    enum class Range : uint8_t { Normal, Whole, Cover, Contain, Entry, Exit, EntryCrossing, ExitCrossing };
    Range range = Range::Normal;
    Length at;

    bool operator==(const TimelineEdge&) const = default;
};

// Shorter lists start again
struct AnimationTimelines {
    std::vector<TimelineUse> uses;
    std::vector<TimelineEdge> starts, ends;

    template <typename T>
    static const T& at(const std::vector<T>& list, size_t i) {
        static const T initial;
        return list.empty() ? initial : list[i % list.size()];
    }
    bool operator==(const AnimationTimelines&) const = default;
};
bool parse_animation_timelines(AnimationTimelines& t, PropId pid, std::string_view value);
std::string timeline_text(const ComputedStyle& st, PropId pid); // computed value, of a longhand

// The timelines that an element gives to others
struct NamedTimelines {
    std::vector<std::string> scroll, view, scope; // without a name: empty
    std::vector<TimelineAxis> scroll_axes, view_axes;
    std::vector<std::pair<Length, Length>> insets;
    bool scope_all = false;

    bool operator==(const NamedTimelines&) const = default;
};
bool parse_named_timelines(NamedTimelines& t, PropId pid, std::string_view value);
void copy_named_timelines(NamedTimelines& to, const NamedTimelines& from, PropId pid);

struct ScrollStyle {
    bool  smooth = false;
    bool  snap_x = false, snap_y = false, snap_always = false; // scroll-snap-type; `always`: mandatory
    bool  snap_stop = false;
    SnapAlign  snap_block = SnapAlign::None, snap_inline = SnapAlign::None;
    Overscroll over_x = Overscroll::Auto, over_y = Overscroll::Auto;
    Edges padding{Length::auto_len(), Length::auto_len(), Length::auto_len(), Length::auto_len()};
    Edges margin;
    NamedTimelines timelines;
};

struct BoxShadow {
    float offset_x = 0, offset_y = 0, blur = 0, spread = 0;
    CssColor color = Color::clear();
    bool  inset = false;

    bool operator==(const BoxShadow&) const = default;
};

// What letters are drawn with besides the color of the text, which stands for the colors that are missing
struct TextInk {
    struct Shadow {
        float x = 0.0f, y = 0.0f, blur = 0.0f;
        std::optional<CssColor> color;
        bool operator==(const Shadow&) const = default;
    };
    std::vector<Shadow> shadows; // the first one is on top
    std::optional<CssColor> fill, stroke_color;
    float stroke = 0.0f;         // width of the outline
    bool operator==(const TextInk&) const = default;
};

// Colors along a line (CSS Images 4, 3)
struct CssGradient {
    enum class Type : uint8_t { None, Linear, Radial, Conic };
    enum class Extent : uint8_t { ClosestSide, FarthestSide, ClosestCorner, FarthestCorner };
    struct Stop {
        CssColor color;
        Length at = Length::auto_len(); // conic: a percentage of the full turn
        bool   hint = false;            // where the middle between two colors is, without a color
        bool operator==(const Stop&) const = default;
    };
    Type   type = Type::None;
    bool   repeating = false;
    bool   circle = false;
    Extent extent = Extent::FarthestCorner;
    int8_t corner_x = 0, corner_y = 0; // Linear: `to` a corner, replaces the angle
    float  angle_deg = 180.0f;         // Linear: direction; Conic: start
    Length rx = Length::auto_len(), ry = Length::auto_len(); // Radial: given size
    Length center_x = Length::pct(50.0f), center_y = Length::pct(50.0f);
    color_detail::Space     space = color_detail::Space::Srgb;
    color_detail::HueMethod hue = color_detail::HueMethod::Shorter;
    std::vector<Stop> stops;

    bool operator==(const CssGradient&) const = default;
};

} // namespace brwsr

#include "css/fill_style.h"
#include "css/svg_values.h"
#include "css/animation.h"

namespace brwsr {

enum class ContentVisibility : uint8_t { Visible, Auto, Hidden };

// One command of shape(). The first one is what stands behind `from`
struct ShapeStep {
    enum class Kind : uint8_t { Move, Line, HLine, VLine, Curve, Smooth, Arc, Close };
    enum class From : uint8_t { Origin, Start, End }; // what a control point is relative to
    struct Control {
        Length x = Length::px(0), y = Length::px(0);
        From   from = From::Origin;
        bool operator==(const Control&) const = default;
    };
    Kind   kind = Kind::Move;
    bool   by = false; // relative to where the command starts
    Length x = Length::px(0), y = Length::px(0);
    std::vector<Control> controls;
    Length rx = Length::px(0), ry = Length::auto_len(); // of an arc, without the second as the first
    bool   clockwise = false, large = false;
    float  angle = 0.0f; // in degrees

    bool operator==(const ShapeStep&) const = default;
};

struct ClipPath {
    enum class Kind : uint8_t { None, Box, Inset, Circle, Ellipse, Polygon, Path, Shape, Url };
    enum class Box : uint8_t { Border, Padding, Content, Margin, Fill, Stroke, View };
    enum class Extent : uint8_t { ClosestSide, FarthestSide, ClosestCorner, FarthestCorner };
    Kind   kind = Kind::None;
    Box    box = Box::Border;
    Length inset_t = Length::px(0);
    Length inset_r = Length::px(0);
    Length inset_b = Length::px(0);
    Length inset_l = Length::px(0);
    CornerStyleRef inset_corners;
    Length rx = Length::auto_len();
    Length ry = Length::auto_len();
    Length cx = Length::pct(50.0f);
    Length cy = Length::pct(50.0f);
    Extent extent_x = Extent::ClosestSide, extent_y = Extent::ClosestSide; // where rx and ry are auto
    bool   placed = false; // cx and cy were given
    bool   even_odd = false;
    float  path_scale = 1.0f; // from the units of `path`, by zoom
    std::vector<std::pair<Length, Length>> points;
    std::vector<ShapeStep> steps;
    std::string path; // with absolute commands; the address of a Url

    bool operator==(const ClipPath&) const = default;
};

struct TransformOp {
    enum class Kind : uint8_t {
        Translate,   // tx, ty and v[2] in px
        Scale,       // v[0..2]
        Rotate,      // v[0] = radians; as it was written: v[1] = the length of the axis along z, v[2] = radians
        Skew,        // v[0] = ax radians, v[1] = ay radians
        Matrix,      // v[0..5] = [a, b, c, d, tx, ty]
        Rotate3d,    // v[0..2] = axis, v[3] = radians
        Matrix3d,    // m4
        Perspective, // v[0] = distance in px, infinite for none
    };
    enum class Form : uint8_t { Plain, X, Y, Z, Solid }; // the name it was written with: translate(), translateX() or translate3d()
    Kind   kind = Kind::Translate;
    Form   form = Form::Plain; // for its text only
    Length tx = Length::px(0);
    Length ty = Length::px(0);
    float  v[6] = {};
    std::shared_ptr<const Mat4> m4;

    bool operator==(const TransformOp& o) const {
        return kind == o.kind && tx == o.tx && ty == o.ty && std::equal(v, v + 6, o.v) && (m4 == o.m4 || (m4 && o.m4 && *m4 == *o.m4));
    }
};

// Parent-pointer layered custom property map: O(1) child overrides without cloning :root vars,
// and lazy resolution of non-inheriting @property initial values without per-descendant copies.
struct CustomPropMap {
    struct Entry {
        std::pair<std::string, std::string> kv;
        bool removed = false;
    };
    using LargeTable = std::unordered_map<std::string, Entry, StringViewHash, StringViewEq>;
    using NonInheritingDefaults = std::unordered_map<std::string, std::pair<std::string, std::string>, StringViewHash, StringViewEq>;

    struct ConstIterator {
        const std::pair<std::string, std::string>* ptr = nullptr;
        const std::pair<std::string, std::string>* operator->() const noexcept { return ptr; }
        const std::pair<std::string, std::string>& operator*() const noexcept { return *ptr; }
        bool operator==(const ConstIterator& o) const noexcept { return ptr == o.ptr; }
        bool operator!=(const ConstIterator& o) const noexcept { return ptr != o.ptr; }
    };

    std::shared_ptr<const CustomPropMap> parent;
    std::shared_ptr<const NonInheritingDefaults> non_inheriting_defaults;
    std::vector<Entry> local;
    std::unique_ptr<LargeTable> large;
    uint16_t depth = 0;
    bool has_non_inheriting_local = false;
    mutable std::shared_ptr<const CustomPropMap> passes; // see passed_on()

    static constexpr size_t kPromoteThreshold = 16;

    const Entry* find_local(std::string_view key) const noexcept;
    Entry* find_local_mut(std::string_view key) noexcept;
    const std::pair<std::string, std::string>* lookup_pair(std::string_view key) const noexcept;

    const std::string* lookup(std::string_view key) const noexcept {
        if (const auto* p = lookup_pair(key)) return &p->second;
        return nullptr;
    }

    ConstIterator find(std::string_view key) const noexcept {
        return ConstIterator{lookup_pair(key)};
    }
    ConstIterator end() const noexcept { return ConstIterator{nullptr}; }

    void set_local(std::string_view key, std::string_view value);
    void erase_local(std::string_view key);
};

enum class ListStyle : uint8_t {
    None, Disc, Circle, Square, DisclosureOpen, DisclosureClosed,
    Decimal, DecimalLeadingZero, LowerAlpha, UpperAlpha, LowerRoman, UpperRoman, LowerGreek
};

// The lines that text shows, its own and those of the elements around it
// CSS Text 3 §8: what follows each character, and the word separators on top of that
struct TextSpacing {
    float letter = 0.0f, word = 0.0f;

    bool any() const { return letter != 0.0f || word != 0.0f; }
    static bool separates(uint32_t c) { return c == ' ' || c == 0xA0 || c == 0x1361 || c == 0x10100 || c == 0x10101 || c == 0x1039F || c == 0x1091F; }
    float after(uint32_t c) const { return word != 0.0f && separates(c) ? letter + word : letter; }
    float of(std::string_view text) const;
    bool operator==(const TextSpacing&) const = default;
};

enum class TextLineStyle : uint8_t { Solid, Double, Dotted, Dashed, Wavy };

struct TextLines {
    static constexpr float kAuto = -1e9f;
    bool  under = false, through = false, over = false;
    bool  skip_ink = true; // the lines below the text leave room for its descenders
    TextLineStyle under_style = TextLineStyle::Solid, through_style = TextLineStyle::Solid, over_style = TextLineStyle::Solid;
    Color under_color, through_color, over_color;
    const Node* under_from = nullptr; // whose text color it is, if none was given
    const Node* through_from = nullptr;
    const Node* over_from = nullptr;
    float thickness = kAuto, offset = kAuto; // px

    bool operator==(const TextLines&) const = default;
    bool any() const { return under || through || over; }
    // From the baseline down; CSS leaves the automatic values to the browser
    float used_thickness(float font_size) const { return std::max(1.0f, std::floor(thickness == kAuto ? font_size * 0.1f : thickness + 0.5f)); }
    float under_y(float font_size) const { return offset != kAuto ? offset : std::max(1.0f, std::ceil((thickness == kAuto ? font_size * 0.1f : thickness) * 0.5f)); }
    static float through_y(float ascent, float thick) { return -ascent / 3.0f - thick * 0.5f; }
};

// CSS Inline 3 5: where a box ends above its first and below its last line
struct TextBoxEdge {
    enum class Line : uint8_t { Auto, Text, Cap, Ex, Alphabetic };
    Line over = Line::Auto, under = Line::Auto;
    bool operator==(const TextBoxEdge&) const = default;
};
inline constexpr uint8_t kTrimStart = 1, kTrimEnd = 2;

enum AlignWord : uint8_t { kJustifyContentWord = 1, kAlignContentWord = 2, kAlignItemsWord = 4, kJustifyItemsWord = 8, kAlignSelfWord = 16, kJustifySelfWord = 32 };

// Properties that few elements set. They take one pointer in a style as long as all are initial; copies share them
template <class T>
class RarePart {
public:
    const T& operator*() const { return _p ? *_p : initial(); }
    const T* operator->() const { return &**this; }
    T& edit() {
        if (!_p) _p = std::make_shared<T>();
        else if (_p.use_count() != 1) _p = std::make_shared<T>(*_p);
        return *_p;
    }
    RarePart& operator=(T v) {
        _p = v == T{} ? nullptr : std::make_shared<T>(std::move(v));
        return *this;
    }
    bool same(const RarePart& o) const { return _p == o._p; }
    bool operator==(const RarePart& o) const { return _p == o._p || **this == *o; }

private:
    static const T& initial() {
        static const T none;
        return none;
    }
    std::shared_ptr<T> _p;
};

struct ComputedStyle;
// Of pseudo-elements that few elements have, when a rule is for them
struct PseudoStyles {
    std::shared_ptr<ComputedStyle> placeholder, first_letter;
    std::shared_ptr<ComputedStyle> backdrop; // of an element in the top layer
    std::shared_ptr<ComputedStyle> file_button; // of an <input type=file>

    bool operator==(const PseudoStyles&) const = default;
};

// view-transition-name and view-transition-class
struct TransitionName {
    std::string name; // empty: none
    std::vector<std::string> classes;
    static constexpr std::string_view kMatchElement = "match-element";
    static constexpr std::string_view kMadeUp = "-ua-match-element-"; // the names of these, which scripts do not see

    bool operator==(const TransitionName&) const = default;
};

// CSS Counters (Lists & Counters L3)
struct CounterStyle {
    std::vector<std::pair<std::string, int>> reset, increment, set;

    bool operator==(const CounterStyle&) const = default;
};

struct GridStyle {
    std::vector<GridTrack> cols;
    std::vector<GridTrack> rows;
    GridLineNameList col_lines; // empty if unnamed, else cols.size() + 1
    GridLineNameList row_lines; // empty if unnamed, else rows.size() + 1
    GridAutoRepeat cols_repeat;
    GridAutoRepeat rows_repeat;
    bool     subgrid_cols = false;
    bool     subgrid_rows = false;
    GridAreas areas;
    std::string area_name;
    bool     auto_flow_col = false;
    bool     auto_flow_dense = false;
    std::vector<GridTrack> auto_cols;
    std::vector<GridTrack> auto_rows;
    GridLine col_start;
    GridLine col_end;
    GridLine row_start;
    GridLine row_end;

    bool operator==(const GridStyle&) const = default;
};

// What a rule of @position-try can set, as it is for one element
struct PositionTry {
    Length left, right, top, bottom, width, height, min_width, max_width, min_height, max_height;
    Edges margin;
    AlignItems align_self = AlignItems::Auto, justify_self = AlignItems::Auto;
    AnchorStyle anchor;

    explicit PositionTry(const ComputedStyle& from);
    void apply(ComputedStyle& to) const;
    bool operator==(const PositionTry&) const = default;
};

struct ComputedStyle {
    Display   display = Display::Inline;
    Position  position = Position::Static;
    FloatMode float_mode = FloatMode::None;
    ClearMode clear_mode = ClearMode::None;
    BoxSizing box_sizing = BoxSizing::ContentBox;
    Overflow  overflow = Overflow::Visible;
    Overflow  overflow_x = Overflow::Visible;
    Overflow  overflow_y = Overflow::Visible;
    ObjectFit object_fit = ObjectFit::Fill;
    Length    object_x = Length::pct(50.0f), object_y = Length::pct(50.0f); // object-position
    bool      visible = true;      // visibility: visible vs hidden
    bool      pointer_events_none = false; // pointer-events: none (inherited)
    bool      visually_hidden = false; // clip or clip-path leave nothing of the box
    std::shared_ptr<const ClipPath> clip; // clip: rect(), for boxes out of flow only
    RarePart<ClipPath> clip_path;      // geometric clip-path: inset/circle/ellipse/polygon
    std::shared_ptr<const FilterList> filters; // CSS filter functions in order, null for none
    std::shared_ptr<const ScrollStyle> scroll; // null for the initial values
    std::shared_ptr<const FilterList> backdrop_filters; // backdrop-filter, null for none
    BlendMode mix_blend_mode = BlendMode::Normal;
    FillStyleRef mask; // mask-image and its placement
    bool      isolate = false;         // isolation: isolate / contain: layout|paint / will-change
    bool      flow_root = false;       // display: flow-root
    bool      contain_layout = false;
    ContainerType container_type = ContainerType::Normal;
    ContentVisibility content_visibility = ContentVisibility::Visible;
    bool      contain_w = false, contain_h = false; // size containment
    float     intrinsic_w = -1.0f, intrinsic_h = -1.0f; // contain-intrinsic-size, -1: none
    bool      intrinsic_auto_w = false, intrinsic_auto_h = false;
    std::shared_ptr<const std::vector<std::string>> container_names;
    std::shared_ptr<const TransitionName> transition_name; // null for the initial values
    ListStyle list_style = ListStyle::Disc; // list-style-type
    bool list_style_inside = false;
    struct ContentPart {
        std::string text, url;
        bool list_item = false, nested = false; // counter(list-item) or counters(list-item, text) in `number`, known to the layout
        ListStyle number = ListStyle::Decimal;
        FillStyleRef fill = {}; // a gradient in place of the picture at `url`
        bool picture() const { return !url.empty() || fill; }
        bool operator==(const ContentPart&) const = default;
    };
    std::shared_ptr<const std::string> list_string; // a string as type, list_style is Decimal then
    std::shared_ptr<const ContentPart> list_image;
    bool appearance_none = false;
    int       z_index = 0;
    bool      z_index_auto = true;
    float     aspect_ratio = 0.0f; // width / height, 0 = auto
    bool      aspect_ratio_auto = false; // the natural ratio comes first, and the ratio is that of the content box
    bool      ratio_of_border_box() const { return box_sizing == BoxSizing::BorderBox && !aspect_ratio_auto; }
    bool      has_content = false;
    std::string content; // its text
    std::shared_ptr<const std::vector<ContentPart>> content_parts; // if there are pictures or numbers of list items in it
    std::shared_ptr<const std::string> written_content; // if it is more than one string
    std::shared_ptr<const std::string> counted_content; // the same with the quotes, if it depends on what is before the element
    // A gradient in place of the element
    const FillStyleRef* content_gradient() const { return content_parts && content_parts->size() == 1 && content_parts->front().fill ? &content_parts->front().fill : nullptr; }
    const std::string* content_image() const { return content_parts && content_parts->size() == 1 && !content_parts->front().list_item ? &content_parts->front().url : nullptr; }

    Length width = Length::auto_len();
    Length height = Length::auto_len();
    Length min_width = Length::px(0);
    Length max_width = Length::auto_len();
    Length min_height = Length::px(0);
    Length max_height = Length::auto_len();

    Length top = Length::auto_len();
    Length right = Length::auto_len();
    Length bottom = Length::auto_len();
    Length left = Length::auto_len();

    Edges margin;
    Edges padding;
    float border_top = 0, border_right = 0, border_bottom = 0, border_left = 0;
    CssColor border_top_color = Color::clear();
    CssColor border_right_color = Color::clear();
    CssColor border_bottom_color = Color::clear();
    CssColor border_left_color = Color::clear();
    BorderStyle border_top_style = BorderStyle::None, border_right_style = BorderStyle::None;
    BorderStyle border_bottom_style = BorderStyle::None, border_left_style = BorderStyle::None;
    uint8_t border_color_unset = 0; // in the cascade: a bit for each side, and 16 for the outline, that has the color of the text
    bool    native_frame = false;   // a control or line that the page gives no border or background: drawn in the way of the system
    CornerStyleRef corners; // border-radius
    BorderImageRef border_image;
    float border_spacing = 0.0f, border_spacing_y = 0.0f;
    bool  border_collapse = false;
    bool  table_layout_fixed = false;

    // content-visibility is not for inline boxes and not for (parts of) tables
    bool skips_contents_by_display() const {
        return content_visibility != ContentVisibility::Visible && display != Display::Inline && display != Display::Table && display != Display::TableRow &&
               display != Display::TableRowGroup && display != Display::Contents && display != Display::None;
    }

    // Percentages are of the width along x and of the height along y
    float root_size() const { return font_size / zoom; } // what rem is, as the style of <html>

    CornerRadii resolve_border_radii(float w, float h) const {
        if (!corners) return {};
        const auto at = [&](const Length& l, float ref) { return l.resolve(ref, font_size, 16.0f, 0.0f, 0.0f); };
        const CornerStyle& c = *corners.p;
        return CornerRadii(at(c.x[0], w), at(c.x[1], w), at(c.x[2], w), at(c.x[3], w), at(c.y[0], h), at(c.y[1], h), at(c.y[2], h), at(c.y[3], h)).fitted(w, h);
    }
    float outline_width = 3.0f; // `medium`; 0 when computed without a style
    CssColor outline_color = Color::clear();
    BorderStyle outline_style = BorderStyle::None;
    float outline_offset = 0.0f;

    float  zoom = 1.0f; // with that of the elements around it; all lengths here contain it
    std::vector<TransformOp> transforms;
    std::vector<TransformOp> own_translate, own_rotate, own_scale; // of the properties with these names, none or one
    Length transform_origin_x = Length::pct(50.0f);
    Length transform_origin_y = Length::pct(50.0f);
    float  transform_origin_z = 0.0f;
    float  perspective = -1.0f; // in px, below 0 for none
    Length perspective_origin_x = Length::pct(50.0f);
    Length perspective_origin_y = Length::pct(50.0f);
    bool   preserve_3d = false;
    bool   backface_hidden = false;
    bool   flat_group = false; // isolation and containment, which end a 3D context

    int used_line_clamp() const { return clamps_lines ? line_clamp : 0; }
    // -webkit-box and -webkit-inline-box, as far as they are flex boxes
    bool is_old_flex_box() const {
        const std::string* shown = display == Display::Flex || display == Display::InlineFlex ? svg.find("display") : nullptr;
        return shown && shown->starts_with("-webkit-");
    }

    bool has_any_transform() const {
        return !transforms.empty() || !own_translate.empty() || !own_rotate.empty() || !own_scale.empty();
    }

    // Boxes with a fixed position inside are placed by this one (CSS Transforms 2, 3; Filter Effects 1, 5)
    bool refers_to_svg() const { return mask.refers() || clip_path->kind == ClipPath::Kind::Url || refers(filters) || refers(backdrop_filters); } // to a <mask>, <clipPath> or <filter>, for the layout
    static bool refers(const std::shared_ptr<const FilterList>& l) { return l && std::any_of(l->begin(), l->end(), [](const FilterOp& f) { return f.kind == FilterOp::Kind::Url; }); }
    bool contains_fixed() const { return has_any_transform() || makes_3d_space() || filters || backdrop_filters || contain_layout; }
    // Like a transform it is a stacking context and contains the boxes with a fixed position
    bool makes_3d_space() const { return perspective >= 0.0f || preserve_3d; }

    void clear_transform() {
        transforms.clear();
        own_translate.clear();
        own_rotate.clear();
        own_scale.clear();
        perspective = -1.0f;
        preserve_3d = backface_hidden = false;
    }

    // Whether the children are in the same 3D space (CSS Transforms 2, 4.1)
    bool shares_3d_space() const;
    Mat4 ops_matrix(const std::vector<TransformOp>& ops, float bw, float bh) const;
    // Of a border box, around its transform-origin
    Mat4 transform_matrix(float bx, float by, float bw, float bh) const;
    // For the children of this border box
    Mat4 perspective_matrix(float bx, float by, float bw, float bh) const;
    // Layout places boxes that only move in their plane
    static bool is_pure_translation(const Mat4& m);

    CssColor    background = Color::clear();
    FillStyleRef bg; // background images
    CssColor    color = Color::black();
    CssColor    svg_fill = Color::black(); // CSS `fill` for SVG, clear for `none`
    bool        svg_fill_current = false;  // fill: currentColor
    bool        in_svg = false;            // an <svg> or a part of it
    SvgValuesRef svg;                      // other properties of SVG, and `fill` with an url()
    uint64_t    svg_rules = 0;             // hash of Node::svg_css with its variables
    float       opacity = 1.0f;
    float       own_zoom = 1.0f; // the value of `zoom`
    std::vector<BoxShadow> shadows; // the first one is on top

    // Typography (inherited)
    float         font_size = 16.0f;
    int           font_weight = 400;
    bool          font_italic = false;
    bool          font_size_absolute = false; // given as a length that does not depend on a font
    bool          font_mono_only = false;     // font-family is `monospace` alone, which has a smaller default size
    FontFamily    font_family = FontFamily::Serif;
    std::shared_ptr<const FontFamilyList> font_families;
    float         line_height = kNormalLineHeight; // multiple of font_size
    float         line_height_px = -1.0f; // a line-height given as a length, which descendants inherit; < 0 for a number
    TextAlign     text_align = TextAlign::Start;
    TextAlign     text_align_last = TextAlign::Auto;
    BlockAlign    block_align = BlockAlign::None;
    TextTransform text_transform = TextTransform::None;
    Length        text_indent = Length::px(0);
    float         tab_size = 8.0f;     // characters, or px
    bool          tab_size_px = false;
    bool          caption_below = false; // caption-side: bottom
    bool          underline = false;
    bool          line_through = false;
    bool          overline = false;
    bool          skip_ink = true; // text-decoration-skip-ink
    TextLineStyle decoration_style = TextLineStyle::Solid;
    bool          decoration_color_set = false; // else it is `color`
    CssColor      decoration_color;
    float         decoration_thickness = TextLines::kAuto;
    float         underline_offset = TextLines::kAuto;
    std::shared_ptr<const std::string> color_scheme; // null for normal
    bool          dark = false; // the scheme in use
    std::shared_ptr<const TextInk> text_ink; // null for the color alone
    TextBoxEdge   text_box_edge;
    uint8_t       text_box_trim = 0; // kTrimStart, kTrimEnd
    WhiteSpace    white_space = WhiteSpace::Normal;
    bool          text_balance = false; // text-wrap-style
    Hyphens       hyphens = Hyphens::Manual;
    std::shared_ptr<const std::string> hyphen; // hyphenate-character; null: auto
    std::string_view shown_hyphen() const { return hyphen ? std::string_view(*hyphen) : std::string_view("-"); }
    bool          text_ellipsis = false;
    int           line_clamp = 0;
    bool          clamps_lines = false; // in a vertical -webkit-box
    float         letter_spacing = 0.0f;
    float         word_spacing = 0.0f;
    TextSpacing   spacing() const { return {letter_spacing, word_spacing}; }
    uint8_t       no_synthesis = 0; // kSynth...
    FontAxesRef   font_axes;
    uint8_t       font_numeric = 0; // kFontNumeric
    FontCaps      font_caps = FontCaps::Normal;
    uint16_t      font_east_asian = 0; // kFontEastAsian
    enum class FontKerning : uint8_t { Auto, Normal, None } font_kerning = FontKerning::Auto;
    std::shared_ptr<const FontFeatures> font_features; // of font-feature-settings
    uint8_t       font_ligatures = 0; // kFontLigatures
    bool          no_ligatures = false; // by font-feature-settings
    WordBreak     word_break = WordBreak::Normal;
    OverflowWrap  overflow_wrap = OverflowWrap::Normal;
    Direction     direction = Direction::Ltr;
    UnicodeBidi   unicode_bidi = UnicodeBidi::Normal;
    WritingMode   writing_mode = WritingMode::HorizontalTb;
    VerticalAlign vertical_align = VerticalAlign::Baseline;
    Length vertical_align_len = Length::px(0); // with VerticalAlign::Length

    // Flexbox & Grid alignment
    FlexDir        flex_dir = FlexDir::Row;
    FlexWrap       flex_wrap = FlexWrap::NoWrap;
    JustifyContent justify_content = JustifyContent::Stretch;
    JustifyContent align_content = JustifyContent::Stretch;
    AlignItems     justify_items = AlignItems::Stretch;
    AlignItems     align_items = AlignItems::Stretch;
    AlignItems     align_self = AlignItems::Auto;
    AlignItems     justify_self = AlignItems::Auto;
    uint8_t        align_words = 0; // a bit of AlignWord where `stretch` was said for a container, or `normal` for an item
    int            order = 0;
    float          flex_grow = 0.0f;
    float          flex_shrink = 1.0f;
    Length         flex_basis = Length::auto_len();
    Length         row_gap = Length::px(0); // layout gives `normal` its size
    Length         col_gap = Length::px(0);
    bool           row_gap_explicit = false;
    bool           col_gap_explicit = false;
    int            column_count = 0;                      // CSS multi-column: 0 = auto
    Length         column_width = Length::auto_len();     // CSS multi-column: auto or positive length
    float          column_rule_width = 3.0f;              // CSS multi-column: medium = 3px (drawn when style != None)
    BorderStyle    column_rule_style = BorderStyle::None;
    CssColor       column_rule_color = Color::clear();    // unset => currentColor
    bool           column_rule_color_set = false;
    bool           column_span_all = false;               // column-span: all
    bool           break_inside_avoid = false;            // break-inside: avoid / avoid-column

    // Grid
    RarePart<GridStyle> grid; // of containers and items

    // CSS Animations & Transitions
    AnimationStyleRef animation;
    TransitionStyleRef transition;

    RarePart<CounterStyle> counters;
    std::shared_ptr<const AnchorStyle> anchor; // null for the initial values
    std::shared_ptr<const std::vector<std::string>> quotes; // open and close for each level; empty: none, null: those of the language

    // Custom properties (copy-on-write shared across inherited descendants & LayoutBox copies)
    std::shared_ptr<const CustomPropMap> custom_props;

    // Generated pseudo-element styles (::before / ::after when content is set)
    const std::shared_ptr<ComputedStyle>& shown_before() const { return shown_part(before_style); }
    const std::shared_ptr<ComputedStyle>& shown_after() const { return shown_part(after_style); }
    static const std::shared_ptr<ComputedStyle>& shown_part(const std::shared_ptr<ComputedStyle>& part) { // one with display: none may have a transition to it
        static const std::shared_ptr<ComputedStyle> none;
        return part && part->display == Display::None ? none : part;
    }
    std::shared_ptr<ComputedStyle> before_style;
    std::shared_ptr<ComputedStyle> after_style;
    std::shared_ptr<ComputedStyle> marker_style; // when a rule is for it
    RarePart<PseudoStyles> pseudos; // the others

    bool field_by_content = false; // field-sizing: content
    bool hide_empty_cells = false; // empty-cells: hide
    enum class Resize : uint8_t { None, Both, Horizontal, Vertical, Inline, Block } resize = Resize::None;
    ScrollbarWidth scrollbar_width = ScrollbarWidth::Auto;
    std::shared_ptr<const ScrollbarColors> scrollbar_colors; // null: auto
    enum class ScrollbarGutter : uint8_t { Auto, Stable, BothEdges } scrollbar_gutter = ScrollbarGutter::Auto; // the bars take no room
    bool scrollbar_hidden = false; // by ::-webkit-scrollbar

    bool operator==(const ComputedStyle&) const = default;
};

// Appends `val` with every var() replaced by its value; false when that is invalid.
bool parse_css_length(std::string_view s, Length& out);

// Values as getComputedStyle() gives them; `absolute` completes a URL. False for a property that is not painted.
std::string css_color_text(const CssColor& c);
std::string css_px_text(float v);
std::string unzoomed_text(std::string_view text, float zoom); // with the lengths of an element as they are without its zoom

// CSS.registerProperty(): Known if a script registered the name before
enum class PropertyRegistration { Done, Invalid, Known };
PropertyRegistration register_property(Document& doc, PropertyRule rule);
// The font of text in an <svg>
// What `mask-image` of an element in an <svg> names, for each layer
struct SvgMaskPictures {
    std::vector<std::string> urls; // empty for a layer without a picture
    std::vector<std::shared_ptr<Image>> images; // null until they are there
};

struct SvgFont {
    FontFamily family = FontFamily::Serif;
    std::shared_ptr<const FontFamilyList> families;
    float size = 16.0f;
    int   weight = 400;
    bool  italic = false;
    TextSpacing spacing;

    SvgFont() = default;
    explicit SvgFont(const ComputedStyle& st)
        : family(st.font_family), families(st.font_families), size(st.font_size), weight(st.font_weight), italic(st.font_italic), spacing(st.spacing()) {}
    bool same(const SvgFont& o) const {
        return family == o.family && size == o.size && weight == o.weight && italic == o.italic && spacing == o.spacing && (families == o.families || (families && o.families && families->key() == o.families->key()));
    }
};

// The content is the icon that stands for a missing picture, and perhaps its text
bool shows_missing_icon(const ComputedStyle& st);
std::string content_text(const ComputedStyle& st, const Node* node); // the computed value of content
// All inherited properties but the custom ones
void inherit_style(ComputedStyle& st, const ComputedStyle& from);
ComputedStyle style_without_rules(const ComputedStyle& parent);
// A computed length: percentages and functions of them stay as they are
std::string computed_length_text(const Length& l, float font, float root, float vw, float vh);
// grid-template-rows or -columns; `sizes`: what the box has of them
std::string grid_tracks_text(const ComputedStyle& st, bool rows, const std::vector<float>* sizes);
bool draws_svg(PropId id); // whether the picture of an <svg> depends on the property, apart from the transforms in it
std::string_view display_name(Display d);
std::string gradient_text(const CssGradient& g, float font);
bool painted_property_text(const ComputedStyle& st, std::string_view prop, const Rect* box,
                           const std::function<std::string(std::string_view)>& absolute, std::string& out);
void apply_declarations(ComputedStyle& st, const ComputedStyle* parent, const std::vector<const Declaration*>& decls, float root_font, const MediaEnv& env);
bool contains_var(std::string_view val); // or env()
bool replace_vars(std::string_view val, const CustomPropMap* props, std::string& out);

// CSS Color Adjustment 1 §2.1: the value as it is serialized, empty if invalid
std::string color_scheme_text(std::string_view val);
// CSS Logical 1: the property that a logical one means with this direction, or the two of a pair
struct PhysicalProp { PropId first, second = PropId::Unknown; };
PhysicalProp physical_prop(PropId id, const ComputedStyle& st);
// Gives lengths in the size of the font in pixels, for a comparison with a style of another font size
void font_lengths_in_px(ComputedStyle& st);
// CSS Fonts 4 §7.6: the shorthand from and to what is off
bool parse_font_synthesis(std::string_view val, uint8_t& off);
bool parse_font_stretch(std::string_view val, float& percent);
std::string_view font_stretch_word(float percent); // empty without one
bool parse_font_variations(std::string_view val, std::vector<std::pair<uint32_t, float>>& out); // in the order of the text
std::string font_variations_text(const std::vector<std::pair<uint32_t, float>>& settings);
std::string font_synthesis_text(uint8_t off);

inline constexpr Color kPlaceholderColor = Color::rgb(117, 117, 117);

// A style that the style map and boxes share. It stays as it is while there are others: who changes it gets an own copy.
// Styles belong to one thread
class StyleRef {
public:
    StyleRef() : _p(initial()) {}
    explicit StyleRef(ComputedStyle st) : _p(std::make_shared<ComputedStyle>(std::move(st))) {}
    StyleRef& operator=(const ComputedStyle& st) { _p = std::make_shared<ComputedStyle>(st); return *this; }
    const ComputedStyle& operator*() const { return *_p; }
    const ComputedStyle* operator->() const { return _p.get(); }
    operator const ComputedStyle&() const { return *_p; }
    bool same(const StyleRef& o) const { return _p == o._p; }
    ComputedStyle& edit() {
        if (_p.use_count() != 1) _p = std::make_shared<ComputedStyle>(*_p);
        return *_p;
    }

private:
    static const std::shared_ptr<ComputedStyle>& initial();
    std::shared_ptr<ComputedStyle> _p;
};

// The styles of elements. Iterators only read, edit() is for changes
class StyleMap {
    using Map = std::unordered_map<const Node*, StyleRef>;

public:
    struct Item {
        const Node* first;
        const ComputedStyle& second;
        const Item* operator->() const { return this; }
    };
    class iterator {
    public:
        iterator() = default;
        explicit iterator(Map::const_iterator at) : _at(at) {}
        Item operator*() const { return {_at->first, *_at->second}; }
        Item operator->() const { return **this; }
        const StyleRef& ref() const { return _at->second; }
        iterator& operator++() { ++_at; return *this; }
        bool operator==(const iterator& o) const { return _at == o._at; }
        bool operator!=(const iterator& o) const { return !(_at == o._at); }

    private:
        Map::const_iterator _at;
    };
    using const_iterator = iterator;

    iterator begin() const { return iterator(_map.begin()); }
    iterator end() const { return iterator(_map.end()); }
    iterator find(const Node* n) const { return iterator(_map.find(n)); }
    const ComputedStyle& operator[](const Node* n) const { // the initial one if there is none
        static const StyleRef none;
        const auto it = _map.find(n);
        return it == _map.end() ? *none : *it->second;
    }
    const ComputedStyle& at(const Node* n) const { return (*this)[n]; }
    size_t count(const Node* n) const { return _map.count(n); }
    size_t size() const { return _map.size(); }
    bool empty() const { return _map.empty(); }
    void reserve(size_t n) { _map.reserve(n); }
    void clear() { _map.clear(); }
    size_t erase(const Node* n) { return _map.erase(n); }
    const ComputedStyle& set(const Node* n, ComputedStyle st) { return *(_map[n] = StyleRef(std::move(st))); }
    ComputedStyle& edit(const Node* n) { return _map[n].edit(); }
    void take(StyleMap from) { for (auto& [n, st] : from._map) _map[n] = std::move(st); }

private:
    Map _map;
};

// Lines of the text of `node`; `own` instead of the style of the node, for generated content in it
TextLines text_lines(const StyleMap& styles, const Node* node, const ComputedStyle* own = nullptr);

struct CompiledRuleSet;

// Reusable compiled RuleIndex + cascade layer ranks + @property registry cache
struct StyleRuleCache {
    std::shared_ptr<const CompiledRuleSet> compiled;
    void clear() { compiled.reset(); }
};

// The parsed style sheets of the shadow trees in a document, by their text
struct ShadowSheetStore {
    MediaEnv env; // that they were parsed for
    std::unordered_map<std::string, std::shared_ptr<const Stylesheet>> sheets;
    // Of each <link>, and each <style> with @import, by its node id: what Browser has loaded for it
    struct Loaded { std::string key; std::vector<std::shared_ptr<const Stylesheet>> sheets; };
    std::unordered_map<uint32_t, Loaded> loaded;
    MediaEnv loaded_env;
};
// The sheets of the shadow tree of `host` in their order, valid until the next restyle
std::vector<const Stylesheet*> shadow_tree_sheets(const Document& doc, const Node* host, const MediaEnv& env);

const ComputedStyle* part_style(const ComputedStyle& st, size_t part);
void set_part_style(ComputedStyle& st, size_t part, std::shared_ptr<ComputedStyle> style);
const char* part_name(size_t part); // empty for the element
size_t part_named(std::string_view pseudo); // kElement for what is none
bool has_transitions(const ComputedStyle& st); // the element or a part
// Whether display: none waits for a transition (CSS Transitions 2, 3.1)
bool stays_shown(const ComputedStyle& st);

const Stylesheet& default_ua_stylesheet(bool quirks = false);
// Where the transitions of elements start that had no style or were not shown (CSS Transitions 2, 3.2)
struct StartingStyle {
    ComputedStyle style;
    bool element = false; // not its parts only
};
struct StartingStyles {
    const StyleMap* before = nullptr; // the styles that the new ones replace, unless they are changed in place
    std::unordered_map<const Node*, StartingStyle> of;
    // The style that a part was shown with
    const ComputedStyle* shown(const Node* n, size_t part, const StyleMap& now) const {
        const StyleMap& old = before ? *before : now;
        const auto it = old.find(n);
        if (n->left_page || it == old.end() || it->second.display == Display::None) return nullptr;
        const ComputedStyle* const st = part_style(it->second, part);
        return st && st->display != Display::None ? st : nullptr;
    }
};
StyleMap compute_styles(const Document& doc, const std::vector<Stylesheet>& author_sheets,
                        const MediaEnv& env);
StyleMap compute_styles(const Document& doc, const std::vector<Stylesheet>& author_sheets,
                        const MediaEnv& env, StyleRuleCache* cache, StartingStyles* starting = nullptr);
StyleMap compute_styles(const Document& doc, const std::vector<Stylesheet>& author_sheets,
                        float viewport_w, float viewport_h);

// The pseudo-elements of `n` if it had the style `own`, without their content
ComputedStyle compute_parts(const Document& doc, const Node* n, const std::vector<Stylesheet>& author_sheets, const MediaEnv& env, StyleMap& styles, const ComputedStyle& own, float root_font, StyleRuleCache* cache);

// Restyle ONLY `subtree_root` and its descendants in-place inside `styles`,
// reusing cached RuleIndex and all StyleMap entries outside the dirty subtree.
// The styles in the subtree of a display:none element around `n`, which are not in `styles`; empty if there is none
StyleMap compute_hidden_styles(const Document& doc, const Node* n, const std::vector<Stylesheet>& author_sheets, const MediaEnv& env, const StyleMap& styles, StyleRuleCache* cache);
// The style of `n` with those of its ::before and ::after, also if they make no box
StyleMap compute_boxless_pseudos(const Document& doc, const Node* n, const std::vector<Stylesheet>& author_sheets, const MediaEnv& env, const ComputedStyle* parent, float root_font, StyleRuleCache* cache);

void compute_styles_subtree(const Document& doc, const Node* subtree_root,
                            const std::vector<Stylesheet>& author_sheets,
                            const MediaEnv& env, StyleMap& styles,
                            StyleRuleCache* cache = nullptr);

// Called before a style is set, replaced or dropped, null where there is none; the first call for a node counts.
using StyleObserver = std::function<void(const Node*, const ComputedStyle* old_style, const ComputedStyle* new_style)>;

// Repeats the auto-fill or auto-fit tracks in `tracks` as often as they fit into `size`, at least once; a size below 0
// is not known. `needed` limits auto-fit: the number of tracks that the items take, 0 for no limit.
void fit_grid_repeat(std::vector<GridTrack>& tracks, GridAutoRepeat& rep, float size, float gap, size_t needed,
                     float font_px, float root_px, float vw, float vh, GridLineNameList* line_names = nullptr, bool at_least = false);

// Counter value or symbol in a list style; a marker also has the separator behind a number.
std::string format_counter(int value, ListStyle style);
std::string list_marker_text(int ordinal, const ComputedStyle& st);
bool has_marker(const ComputedStyle& st); // of a list item

// The node around it in the flat tree: a slot, or the host of a shadow tree
const Node* flat_parent(const Node* n);

enum class StyleChange : uint8_t { None, Paint, Layout };
StyleChange compare_styles(const ComputedStyle& a, const ComputedStyle& b);
// Whether the picture of an <svg> may look different as its variables are others, which compare_styles() passes over
bool svg_vars_changed(const Node& n, const ComputedStyle& was, const ComputedStyle& now);
// Copies everything that compare_styles() counts as Paint; not the radii, as layout computes those of text runs.
void copy_paint_style(ComputedStyle& to, const ComputedStyle& from);

// The parts of a border by side: top, right, bottom, left
struct BorderSide {
    float       ComputedStyle::*width;
    CssColor    ComputedStyle::*color;
    BorderStyle ComputedStyle::*style;
};
inline constexpr BorderSide kBorderSides[4] = {
    {&ComputedStyle::border_top, &ComputedStyle::border_top_color, &ComputedStyle::border_top_style},
    {&ComputedStyle::border_right, &ComputedStyle::border_right_color, &ComputedStyle::border_right_style},
    {&ComputedStyle::border_bottom, &ComputedStyle::border_bottom_color, &ComputedStyle::border_bottom_style},
    {&ComputedStyle::border_left, &ComputedStyle::border_left_color, &ComputedStyle::border_left_style}};

// Smart incremental style update: handles full dirty (`doc.dirty_style` or empty `styles`)
// or subtree-only dirty (`doc.has_subtree_dirty_style`) automatically and clears dirty flags.
struct Restyled {
    Node* node;
    bool  below; // with what is in it
    bool operator==(const Restyled&) const = default;
};
// If `out_restyled` is non-null, it gets what was styled again (or `{doc.root.get(), true}` on full restyle).
void update_styles(Document& doc, const std::vector<Stylesheet>& author_sheets,
                   const MediaEnv& env, StyleMap& styles,
                   StyleRuleCache* cache = nullptr,
                   std::vector<Restyled>* out_restyled = nullptr,
                   const StyleObserver& before_replace = {},
                   StartingStyles* starting = nullptr);

} // namespace brwsr
