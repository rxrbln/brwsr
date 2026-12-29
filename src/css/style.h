// Computed CSS style representation, cascade, and inheritance
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/color.h"
#include "css/css.h"
#include "html/dom.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace brwsr {

enum class Display : uint8_t {
    None,
    Block,
    Inline,
    InlineBlock,
    Flex,
    InlineFlex,
    Grid,
    Table,
    TableRow,
    TableCell,
    ListItem,
};

enum class Position : uint8_t { Static, Relative, Absolute, Fixed };
enum class BoxSizing : uint8_t { ContentBox, BorderBox };
enum class FlexDir : uint8_t { Row, RowReverse, Column, ColumnReverse };
enum class FlexWrap : uint8_t { NoWrap, Wrap };
enum class JustifyContent : uint8_t { FlexStart, FlexEnd, Center, SpaceBetween, SpaceAround, SpaceEvenly };
enum class AlignItems : uint8_t { Stretch, FlexStart, FlexEnd, Center };
enum class TextAlign : uint8_t { Left, Center, Right };
enum class WhiteSpace : uint8_t { Normal, NoWrap, Pre, PreWrap };
enum class Overflow : uint8_t { Visible, Hidden, Scroll, Auto };
enum class FontFamily : uint8_t { Sans, Serif, Mono };

struct Length {
    enum class Unit : uint8_t { Auto, Px, Percent, Em, Rem, Vw, Vh, Fr };
    float value = 0.0f;
    Unit  unit = Unit::Auto;

    bool is_auto() const { return unit == Unit::Auto; }
    static Length px(float v) { return {v, Unit::Px}; }
    static Length pct(float v) { return {v, Unit::Percent}; }
    static Length auto_len() { return {0.0f, Unit::Auto}; }

    float resolve(float ref_px, float font_px, float root_font_px, float vw, float vh) const {
        switch (unit) {
        case Unit::Auto:    return 0.0f;
        case Unit::Px:      return value;
        case Unit::Percent: return ref_px * (value * 0.01f);
        case Unit::Em:      return value * font_px;
        case Unit::Rem:     return value * root_font_px;
        case Unit::Vw:      return vw * (value * 0.01f);
        case Unit::Vh:      return vh * (value * 0.01f);
        case Unit::Fr:      return value;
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
};

struct ComputedStyle {
    Display   display = Display::Inline;
    Position  position = Position::Static;
    BoxSizing box_sizing = BoxSizing::ContentBox;
    Overflow  overflow = Overflow::Visible;
    int       z_index = 0;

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
    float border_radius = 0.0f;

    Color background = Color::clear();
    Color color = Color::rgb(17, 24, 39);
    float opacity = 1.0f;
    BoxShadow shadow;

    // Typography (inherited)
    float      font_size = 16.0f;
    int        font_weight = 400;
    bool       font_italic = false;
    FontFamily font_family = FontFamily::Sans;
    float      line_height = 1.35f; // multiplier
    TextAlign  text_align = TextAlign::Left;
    bool       underline = false;
    bool       line_through = false;
    WhiteSpace white_space = WhiteSpace::Normal;

    // Flexbox
    FlexDir        flex_dir = FlexDir::Row;
    FlexWrap       flex_wrap = FlexWrap::NoWrap;
    JustifyContent justify_content = JustifyContent::FlexStart;
    AlignItems     align_items = AlignItems::Stretch;
    float          flex_grow = 0.0f;
    float          flex_shrink = 1.0f;
    Length         flex_basis = Length::auto_len();
    float          row_gap = 0.0f;
    float          col_gap = 0.0f;

    // Grid
    std::vector<Length> grid_cols;
    std::vector<Length> grid_rows;

    // Custom properties (inherited)
    std::unordered_map<std::string, std::string> custom_props;
};

using StyleMap = std::unordered_map<const Node*, ComputedStyle>;

const Stylesheet& default_ua_stylesheet();
StyleMap compute_styles(const Document& doc, const std::vector<Stylesheet>& author_sheets,
                        float viewport_w, float viewport_h);

} // namespace brwsr
