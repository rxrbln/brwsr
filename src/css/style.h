// Computed CSS3/4 style representation, cascade, logical properties & inheritance
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/color.h"
#include "css/css.h"
#include "html/dom.h"

#include <cstdint>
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
};

enum class Position : uint8_t { Static, Relative, Absolute, Fixed, Sticky };
enum class FloatMode : uint8_t { None, Left, Right };
enum class ClearMode : uint8_t { None, Left, Right, Both };
enum class BoxSizing : uint8_t { ContentBox, BorderBox };
enum class FlexDir : uint8_t { Row, RowReverse, Column, ColumnReverse };
enum class FlexWrap : uint8_t { NoWrap, Wrap };
enum class JustifyContent : uint8_t { FlexStart, FlexEnd, Center, SpaceBetween, SpaceAround, SpaceEvenly };
enum class AlignItems : uint8_t { Stretch, FlexStart, FlexEnd, Center, Auto };
enum class TextAlign : uint8_t { Left, Center, Right };
enum class TextTransform : uint8_t { None, Uppercase, Lowercase, Capitalize };
enum class WhiteSpace : uint8_t { Normal, NoWrap, Pre, PreWrap, PreLine };
enum class Overflow : uint8_t { Visible, Hidden, Scroll, Auto };
enum class FontFamily : uint8_t { Sans, Serif, Mono };
enum class ObjectFit : uint8_t { Fill, Cover, Contain };
enum class BgSize : uint8_t { Auto, Cover, Contain, Explicit };
enum class BgRepeat : uint8_t { Repeat, NoRepeat, RepeatX, RepeatY };
enum class WordBreak : uint8_t { Normal, BreakAll, BreakWord };
enum class Direction : uint8_t { Ltr, Rtl };
enum class VerticalAlign : uint8_t { Baseline, Top, Middle, Bottom, Sub, Super };
enum class BorderStyle : uint8_t { Solid, Dashed, Dotted, None };
enum class BlendMode : uint8_t {
    Normal, Multiply, Screen, Overlay, Darken, Lighten,
    ColorDodge, ColorBurn, HardLight, SoftLight, Difference, Exclusion,
    Hue, Saturation, Color, Luminosity, PlusLighter
};

struct GridAreaRect {
    int row_start = 1; // 1-based
    int row_span = 1;
    int col_start = 1; // 1-based
    int col_span = 1;
};

struct Length {
    enum class Unit : uint8_t { Auto, Px, Percent, Em, Rem, Vw, Vh, Fr, Calc, MaxContent, MinContent, FitContent };
    float value = 0.0f;
    float calc_pct = 0.0f; // for calc(pct% + px)
    Unit  unit = Unit::Auto;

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
    static Length calc(float pct_v, float px_v) { return {px_v, pct_v, Unit::Calc}; }

    float resolve(float ref_px, float font_px, float root_font_px, float vw, float vh) const {
        switch (unit) {
        case Unit::Auto:       return 0.0f;
        case Unit::MaxContent:
        case Unit::MinContent:
        case Unit::FitContent: return 0.0f;
        case Unit::Px:         return value;
        case Unit::Percent:    return ref_px * (value * 0.01f);
        case Unit::Em:         return value * font_px;
        case Unit::Rem:        return value * root_font_px;
        case Unit::Vw:         return vw * (value * 0.01f);
        case Unit::Vh:         return vh * (value * 0.01f);
        case Unit::Fr:         return value;
        case Unit::Calc:       return ref_px * (calc_pct * 0.01f) + value;
        }
        return 0.0f;
    }
};

struct Edges {
    Length top = Length::px(0), right = Length::px(0), bottom = Length::px(0), left = Length::px(0);
};

struct BoxShadow {
    float offset_x = 0, offset_y = 0, blur = 0, spread = 0;
    Color color = Color::clear();
    bool  present = false;
    bool  inset = false;
};

struct CssGradient {
    enum class Type : uint8_t { None, Linear, Radial };
    Type  type = Type::None;
    float angle_deg = 180.0f; // CSS default: top-to-bottom (180deg)
    std::vector<std::pair<float, Color>> stops;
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
    bool      visible = true;      // visibility: visible vs hidden
    bool      pointer_events_none = false; // pointer-events: none (inherited)
    bool      visually_hidden = false; // clip: rect(0,0,0,0) / sr-only
    bool      filter_invert = false;   // CSS filter: invert(1)
    float     filter_opacity = 1.0f;
    float     filter_brightness = 1.0f;
    float     filter_grayscale = 0.0f;
    float     backdrop_blur = 0.0f;    // backdrop-filter: blur(Npx)
    BlendMode mix_blend_mode = BlendMode::Normal;
    bool      has_clearfix = false;    // ::after { clear: both }
    bool      list_marker = true;  // list-style-type != none
    int       z_index = 0;
    bool      z_index_auto = true;
    float     aspect_ratio = 0.0f; // width / height, 0 = auto
    bool      has_content = false;
    std::string content;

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
    Color border_top_color = Color::clear();
    Color border_right_color = Color::clear();
    Color border_bottom_color = Color::clear();
    Color border_left_color = Color::clear();
    BorderStyle border_style = BorderStyle::Solid;
    float border_radius = 0.0f;
    bool  border_radius_pct = false;
    float border_spacing = 0.0f;
    float outline_width = 0.0f;
    Color outline_color = Color::clear();
    BorderStyle outline_style = BorderStyle::None;
    float outline_offset = 0.0f;

    Length translate_x = Length::px(0);
    Length translate_y = Length::px(0);
    float  scale_x = 1.0f;
    float  scale_y = 1.0f;
    float  rotate_deg = 0.0f;

    Color       background = Color::clear();
    std::string background_image; // resolved URL from background-image: url(...)
    CssGradient bg_gradient;      // linear-gradient(...) / radial-gradient(...)
    BgSize      bg_size = BgSize::Auto;
    Length      bg_size_w = Length::auto_len();
    Length      bg_size_h = Length::auto_len();
    BgRepeat    bg_repeat = BgRepeat::Repeat;
    Length      bg_pos_x = Length::pct(0.0f);
    Length      bg_pos_y = Length::pct(0.0f);
    Color       color = Color::rgb(17, 24, 39);
    Color       svg_fill = Color::clear(); // CSS `fill` for SVG (clear = use color/currentColor)
    float       opacity = 1.0f;
    BoxShadow   shadow;

    // Typography (inherited)
    float         font_size = 16.0f;
    int           font_weight = 400;
    bool          font_italic = false;
    FontFamily    font_family = FontFamily::Sans;
    float         line_height = 1.35f;
    TextAlign     text_align = TextAlign::Left;
    bool          text_align_set = false;
    TextTransform text_transform = TextTransform::None;
    Length        text_indent = Length::px(0);
    bool          underline = false;
    bool          line_through = false;
    WhiteSpace    white_space = WhiteSpace::Normal;
    bool          text_ellipsis = false;
    int           line_clamp = 0;
    float         letter_spacing = 0.0f;
    WordBreak     word_break = WordBreak::Normal;
    Direction     direction = Direction::Ltr;
    VerticalAlign vertical_align = VerticalAlign::Baseline;

    // Flexbox & Grid alignment
    FlexDir        flex_dir = FlexDir::Row;
    FlexWrap       flex_wrap = FlexWrap::NoWrap;
    JustifyContent justify_content = JustifyContent::FlexStart;
    JustifyContent align_content = JustifyContent::FlexStart;
    AlignItems     justify_items = AlignItems::Stretch;
    AlignItems     align_items = AlignItems::Stretch;
    AlignItems     align_self = AlignItems::Auto;
    AlignItems     justify_self = AlignItems::Auto;
    int            order = 0;
    float          flex_grow = 0.0f;
    float          flex_shrink = 1.0f;
    Length         flex_basis = Length::auto_len();
    float          row_gap = 0.0f;
    float          col_gap = 0.0f;
    int            column_count = 0; // CSS multi-column: 0 = auto

    // Grid
    std::vector<Length> grid_cols;
    std::vector<Length> grid_rows;
    std::unordered_map<std::string, GridAreaRect> grid_areas;
    std::string grid_area_name;
    bool   grid_auto_flow_col = false;
    Length grid_auto_col = Length::auto_len();
    int grid_col_start = 0; // 1-based explicit start, 0 = auto
    int grid_col_span = 1;
    int grid_row_start = 0;
    int grid_row_span = 1;

    // CSS Animations & Transitions
    std::string animation_name;
    float       animation_duration = 0.0f; // seconds
    float       animation_delay = 0.0f;
    float       animation_iterations = 1.0f;
    bool        animation_infinite = false;
    bool        animation_alternate = false;
    std::string transition_property;
    float       transition_duration = 0.0f; // seconds

    // CSS Counters (Lists & Counters L3)
    std::vector<std::pair<std::string, int>> counter_reset;
    std::vector<std::pair<std::string, int>> counter_increment;

    // Custom properties (inherited)
    std::unordered_map<std::string, std::string> custom_props;

    // Generated pseudo-element styles (::before / ::after when content is set)
    std::shared_ptr<ComputedStyle> before_style;
    std::shared_ptr<ComputedStyle> after_style;
};

using StyleMap = std::unordered_map<const Node*, ComputedStyle>;

const Stylesheet& default_ua_stylesheet();
StyleMap compute_styles(const Document& doc, const std::vector<Stylesheet>& author_sheets,
                        const MediaEnv& env);
StyleMap compute_styles(const Document& doc, const std::vector<Stylesheet>& author_sheets,
                        float viewport_w, float viewport_h);

} // namespace brwsr
