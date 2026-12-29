// CSS cascade, inheritance, custom properties, and UA stylesheet
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "css/style.h"
#include "core/str.h"

#include <algorithm>

namespace brwsr {

namespace {

bool parse_length(std::string_view raw, Length& out) {
    std::string_view s = trim_view(raw);
    if (s.empty()) return false;
    if (ascii_ieq(s, "auto") || ascii_ieq(s, "none")) {
        out = Length::auto_len();
        return true;
    }
    if (s == "0") {
        out = Length::px(0.0f);
        return true;
    }
    float v = 0.0f;
    if (!parse_float(s, v)) return false;

    size_t u = 0;
    while (u < s.size() && (is_ascii_digit(s[u]) || s[u] == '.' || s[u] == '-' || s[u] == '+')) ++u;
    std::string_view unit = trim_view(s.substr(u));
    if (unit.empty() || ascii_ieq(unit, "px")) out = {v, Length::Unit::Px};
    else if (unit == "%") out = {v, Length::Unit::Percent};
    else if (ascii_ieq(unit, "em")) out = {v, Length::Unit::Em};
    else if (ascii_ieq(unit, "rem")) out = {v, Length::Unit::Rem};
    else if (ascii_ieq(unit, "vw")) out = {v, Length::Unit::Vw};
    else if (ascii_ieq(unit, "vh")) out = {v, Length::Unit::Vh};
    else if (ascii_ieq(unit, "fr")) out = {v, Length::Unit::Fr};
    else if (ascii_ieq(unit, "pt")) out = {v * (96.0f / 72.0f), Length::Unit::Px};
    else return false;
    return true;
}

float parse_px_val(std::string_view raw, float font_px, float root_px, float vw, float vh, float fallback = 0.0f) {
    Length l;
    if (!parse_length(raw, l) || l.is_auto()) return fallback;
    return l.resolve(0.0f, font_px, root_px, vw, vh);
}

void parse_edges(std::string_view val, Edges& e) {
    auto toks = split_ws(val);
    Length v[4];
    int cnt = 0;
    for (auto t : toks) {
        if (cnt >= 4) break;
        if (parse_length(t, v[cnt])) ++cnt;
    }
    if (cnt == 1) e.top = e.right = e.bottom = e.left = v[0];
    else if (cnt == 2) { e.top = e.bottom = v[0]; e.right = e.left = v[1]; }
    else if (cnt == 3) { e.top = v[0]; e.right = e.left = v[1]; e.bottom = v[2]; }
    else if (cnt == 4) { e.top = v[0]; e.right = v[1]; e.bottom = v[2]; e.left = v[3]; }
}

void parse_border_side(std::string_view val, float& w, Color& c, float font_px, float root_px, float vw, float vh, Color current_color) {
    auto toks = split_ws(val);
    bool none = false;
    bool got_w = false, got_c = false;
    for (auto t : toks) {
        if (ascii_ieq(t, "none") || ascii_ieq(t, "hidden")) { none = true; continue; }
        if (ascii_ieq(t, "solid") || ascii_ieq(t, "dashed") || ascii_ieq(t, "dotted") || ascii_ieq(t, "double")) continue;
        if (ascii_ieq(t, "thin")) { w = 1.0f; got_w = true; continue; }
        if (ascii_ieq(t, "medium")) { w = 3.0f; got_w = true; continue; }
        if (ascii_ieq(t, "thick")) { w = 5.0f; got_w = true; continue; }
        Length l;
        if (!got_w && parse_length(t, l) && !l.is_auto()) {
            w = l.resolve(0.0f, font_px, root_px, vw, vh);
            got_w = true;
            continue;
        }
        Color col;
        if (parse_css_color(t, col)) {
            c = col;
            got_c = true;
        }
    }
    if (none) { w = 0.0f; return; }
    if (!got_w && !toks.empty()) w = 1.0f;
    if (!got_c) c = current_color;
}

std::vector<Length> parse_grid_tracks(std::string_view raw) {
    std::vector<Length> tracks;
    size_t i = 0, n = raw.size();
    while (i < n) {
        while (i < n && is_ascii_space(raw[i])) ++i;
        if (i >= n) break;
        if (ascii_istarts_with(raw.substr(i), "repeat(")) {
            size_t open = i + 7;
            size_t close = raw.find(')', open);
            if (close == std::string_view::npos) break;
            std::string_view inner = raw.substr(open, close - open);
            size_t comma = inner.find(',');
            if (comma != std::string_view::npos) {
                int count = 0;
                if (parse_int(inner.substr(0, comma), count) && count > 0 && count <= 64) {
                    auto sub = parse_grid_tracks(inner.substr(comma + 1));
                    for (int k = 0; k < count; ++k)
                        for (auto t : sub) tracks.push_back(t);
                }
            }
            i = close + 1;
            continue;
        }
        size_t start = i;
        int paren = 0;
        while (i < n && (!is_ascii_space(raw[i]) || paren > 0)) {
            if (raw[i] == '(') ++paren;
            else if (raw[i] == ')' && paren > 0) --paren;
            ++i;
        }
        std::string_view tok = raw.substr(start, i - start);
        if (ascii_istarts_with(tok, "minmax(") && tok.back() == ')') {
            size_t comma = tok.find(',');
            if (comma != std::string_view::npos)
                tok = trim_view(tok.substr(comma + 1, tok.size() - comma - 2));
        }
        Length l;
        if (parse_length(tok, l)) tracks.push_back(l);
    }
    return tracks;
}

std::string resolve_vars(std::string_view val, const std::unordered_map<std::string, std::string>& props, int depth = 0) {
    if (depth > 8 || val.find("var(") == std::string_view::npos) return std::string(val);
    std::string out;
    size_t i = 0, n = val.size();
    while (i < n) {
        size_t pos = val.find("var(", i);
        if (pos == std::string_view::npos) {
            out.append(val.substr(i));
            break;
        }
        out.append(val.substr(i, pos - i));
        size_t p = pos + 4;
        int d = 1;
        while (p < n && d > 0) {
            if (val[p] == '(') ++d;
            else if (val[p] == ')') --d;
            ++p;
        }
        std::string_view inner = val.substr(pos + 4, (p > pos + 4 ? p - pos - 5 : 0));
        size_t comma = inner.find(',');
        std::string name = trim(comma == std::string_view::npos ? inner : inner.substr(0, comma));
        std::string_view fallback = (comma == std::string_view::npos) ? std::string_view{} : trim_view(inner.substr(comma + 1));
        auto it = props.find(name);
        if (it != props.end()) out += resolve_vars(it->second, props, depth + 1);
        else out += resolve_vars(fallback, props, depth + 1);
        i = p;
    }
    return out;
}

void apply_decl(ComputedStyle& st, const std::string& prop, std::string_view raw_val,
                float parent_font, float root_font, float vw, float vh) {
    if (prop.size() >= 2 && prop[0] == '-' && prop[1] == '-') {
        st.custom_props[prop] = std::string(raw_val);
        return;
    }

    std::string resolved = resolve_vars(raw_val, st.custom_props);
    std::string_view val = trim_view(resolved);
    if (val.empty()) return;

    if (prop == "display") {
        if (ascii_ieq(val, "none")) st.display = Display::None;
        else if (ascii_ieq(val, "block")) st.display = Display::Block;
        else if (ascii_ieq(val, "inline")) st.display = Display::Inline;
        else if (ascii_ieq(val, "inline-block")) st.display = Display::InlineBlock;
        else if (ascii_ieq(val, "flex")) st.display = Display::Flex;
        else if (ascii_ieq(val, "inline-flex")) st.display = Display::InlineFlex;
        else if (ascii_ieq(val, "grid")) st.display = Display::Grid;
        else if (ascii_ieq(val, "table")) st.display = Display::Table;
        else if (ascii_ieq(val, "table-row")) st.display = Display::TableRow;
        else if (ascii_ieq(val, "table-cell")) st.display = Display::TableCell;
        else if (ascii_ieq(val, "list-item")) st.display = Display::ListItem;
    } else if (prop == "position") {
        if (ascii_ieq(val, "static")) st.position = Position::Static;
        else if (ascii_ieq(val, "relative")) st.position = Position::Relative;
        else if (ascii_ieq(val, "absolute")) st.position = Position::Absolute;
        else if (ascii_ieq(val, "fixed")) st.position = Position::Fixed;
    } else if (prop == "box-sizing") {
        if (ascii_ieq(val, "border-box")) st.box_sizing = BoxSizing::BorderBox;
        else if (ascii_ieq(val, "content-box")) st.box_sizing = BoxSizing::ContentBox;
    } else if (prop == "overflow" || prop == "overflow-x" || prop == "overflow-y") {
        if (ascii_ieq(val, "hidden")) st.overflow = Overflow::Hidden;
        else if (ascii_ieq(val, "scroll")) st.overflow = Overflow::Scroll;
        else if (ascii_ieq(val, "auto")) st.overflow = Overflow::Auto;
        else if (ascii_ieq(val, "visible")) st.overflow = Overflow::Visible;
    } else if (prop == "z-index") {
        parse_int(val, st.z_index);
    } else if (prop == "width") {
        parse_length(val, st.width);
    } else if (prop == "height") {
        parse_length(val, st.height);
    } else if (prop == "min-width") {
        parse_length(val, st.min_width);
    } else if (prop == "max-width") {
        parse_length(val, st.max_width);
    } else if (prop == "min-height") {
        parse_length(val, st.min_height);
    } else if (prop == "max-height") {
        parse_length(val, st.max_height);
    } else if (prop == "top") {
        parse_length(val, st.top);
    } else if (prop == "right") {
        parse_length(val, st.right);
    } else if (prop == "bottom") {
        parse_length(val, st.bottom);
    } else if (prop == "left") {
        parse_length(val, st.left);
    } else if (prop == "margin") {
        parse_edges(val, st.margin);
    } else if (prop == "margin-top") {
        parse_length(val, st.margin.top);
    } else if (prop == "margin-right") {
        parse_length(val, st.margin.right);
    } else if (prop == "margin-bottom") {
        parse_length(val, st.margin.bottom);
    } else if (prop == "margin-left") {
        parse_length(val, st.margin.left);
    } else if (prop == "padding") {
        parse_edges(val, st.padding);
    } else if (prop == "padding-top") {
        parse_length(val, st.padding.top);
    } else if (prop == "padding-right") {
        parse_length(val, st.padding.right);
    } else if (prop == "padding-bottom") {
        parse_length(val, st.padding.bottom);
    } else if (prop == "padding-left") {
        parse_length(val, st.padding.left);
    } else if (prop == "border") {
        float w = 0; Color c = st.color;
        parse_border_side(val, w, c, st.font_size, root_font, vw, vh, st.color);
        st.border_top = st.border_right = st.border_bottom = st.border_left = w;
        st.border_top_color = st.border_right_color = st.border_bottom_color = st.border_left_color = c;
    } else if (prop == "border-top") {
        parse_border_side(val, st.border_top, st.border_top_color, st.font_size, root_font, vw, vh, st.color);
    } else if (prop == "border-right") {
        parse_border_side(val, st.border_right, st.border_right_color, st.font_size, root_font, vw, vh, st.color);
    } else if (prop == "border-bottom") {
        parse_border_side(val, st.border_bottom, st.border_bottom_color, st.font_size, root_font, vw, vh, st.color);
    } else if (prop == "border-left") {
        parse_border_side(val, st.border_left, st.border_left_color, st.font_size, root_font, vw, vh, st.color);
    } else if (prop == "border-color") {
        Color c;
        if (parse_css_color(val, c))
            st.border_top_color = st.border_right_color = st.border_bottom_color = st.border_left_color = c;
    } else if (prop == "border-width") {
        float w = parse_px_val(val, st.font_size, root_font, vw, vh, 1.0f);
        st.border_top = st.border_right = st.border_bottom = st.border_left = w;
    } else if (prop == "border-radius") {
        st.border_radius = parse_px_val(val, st.font_size, root_font, vw, vh, 0.0f);
    } else if (prop == "background" || prop == "background-color") {
        Color c;
        if (parse_css_color(val, c)) {
            st.background = c;
        } else {
            for (auto t : split_ws(val)) {
                if (parse_css_color(t, c)) { st.background = c; break; }
            }
        }
    } else if (prop == "color") {
        Color c;
        if (parse_css_color(val, c)) st.color = c;
    } else if (prop == "opacity") {
        float o = 1.0f;
        if (parse_float(val, o)) st.opacity = std::clamp(o, 0.0f, 1.0f);
    } else if (prop == "box-shadow") {
        if (ascii_ieq(val, "none")) {
            st.shadow.present = false;
        } else {
            BoxShadow bs;
            float nums[4]{};
            int ncnt = 0;
            // Split respecting parentheses for rgba(...)
            size_t i = 0, n = val.size();
            while (i < n) {
                while (i < n && is_ascii_space(val[i])) ++i;
                if (i >= n) break;
                size_t start = i;
                int p = 0;
                while (i < n && (!is_ascii_space(val[i]) || p > 0)) {
                    if (val[i] == '(') ++p;
                    else if (val[i] == ')' && p > 0) --p;
                    ++i;
                }
                std::string_view tok = val.substr(start, i - start);
                Color c;
                Length l;
                if (parse_css_color(tok, c)) bs.color = c;
                else if (ncnt < 4 && parse_length(tok, l) && !l.is_auto())
                    nums[ncnt++] = l.resolve(0.0f, st.font_size, root_font, vw, vh);
            }
            if (ncnt >= 2) {
                bs.offset_x = nums[0]; bs.offset_y = nums[1];
                bs.blur = (ncnt >= 3) ? nums[2] : 0.0f;
                bs.spread = (ncnt >= 4) ? nums[3] : 0.0f;
                if (bs.color.transparent()) bs.color = Color::rgba(0, 0, 0, 64);
                bs.present = true;
                st.shadow = bs;
            }
        }
    } else if (prop == "font-size") {
        if (ascii_ieq(val, "small")) st.font_size = 13.0f;
        else if (ascii_ieq(val, "medium")) st.font_size = 16.0f;
        else if (ascii_ieq(val, "large")) st.font_size = 18.0f;
        else if (ascii_ieq(val, "x-large")) st.font_size = 24.0f;
        else if (ascii_ieq(val, "xx-large")) st.font_size = 32.0f;
        else {
            Length l;
            if (parse_length(val, l) && !l.is_auto()) {
                float px = l.resolve(parent_font, parent_font, root_font, vw, vh);
                if (px > 1.0f) st.font_size = px;
            }
        }
    } else if (prop == "font-weight") {
        if (ascii_ieq(val, "bold") || ascii_ieq(val, "bolder")) st.font_weight = 700;
        else if (ascii_ieq(val, "normal")) st.font_weight = 400;
        else {
            int w = 400;
            if (parse_int(val, w)) st.font_weight = w;
        }
    } else if (prop == "font-style") {
        st.font_italic = ascii_ieq(val, "italic") || ascii_ieq(val, "oblique");
    } else if (prop == "font-family") {
        std::string low = ascii_lower(val);
        if (low.find("mono") != std::string::npos || low.find("courier") != std::string::npos || low.find("consolas") != std::string::npos)
            st.font_family = FontFamily::Mono;
        else if (low.find("sans") != std::string::npos || low.find("arial") != std::string::npos || low.find("helvetica") != std::string::npos || low.find("system-ui") != std::string::npos)
            st.font_family = FontFamily::Sans;
        else if (low.find("serif") != std::string::npos || low.find("georgia") != std::string::npos || low.find("times") != std::string::npos)
            st.font_family = FontFamily::Serif;
    } else if (prop == "line-height") {
        if (ascii_ieq(val, "normal")) {
            st.line_height = 1.35f;
        } else {
            float v = 0.0f;
            if (parse_float(val, v) && v > 0.0f) {
                if (val.find("px") != std::string_view::npos) st.line_height = v / std::max(1.0f, st.font_size);
                else if (val.find('%') != std::string_view::npos) st.line_height = v * 0.01f;
                else st.line_height = v;
            }
        }
    } else if (prop == "text-align") {
        if (ascii_ieq(val, "center")) st.text_align = TextAlign::Center;
        else if (ascii_ieq(val, "right")) st.text_align = TextAlign::Right;
        else st.text_align = TextAlign::Left;
    } else if (prop == "text-decoration" || prop == "text-decoration-line") {
        std::string low = ascii_lower(val);
        st.underline = low.find("underline") != std::string::npos;
        st.line_through = low.find("line-through") != std::string::npos;
    } else if (prop == "white-space") {
        if (ascii_ieq(val, "nowrap")) st.white_space = WhiteSpace::NoWrap;
        else if (ascii_ieq(val, "pre")) st.white_space = WhiteSpace::Pre;
        else if (ascii_ieq(val, "pre-wrap")) st.white_space = WhiteSpace::PreWrap;
        else st.white_space = WhiteSpace::Normal;
    } else if (prop == "flex-direction") {
        if (ascii_ieq(val, "column")) st.flex_dir = FlexDir::Column;
        else if (ascii_ieq(val, "row-reverse")) st.flex_dir = FlexDir::RowReverse;
        else if (ascii_ieq(val, "column-reverse")) st.flex_dir = FlexDir::ColumnReverse;
        else st.flex_dir = FlexDir::Row;
    } else if (prop == "flex-wrap") {
        st.flex_wrap = ascii_ieq(val, "wrap") ? FlexWrap::Wrap : FlexWrap::NoWrap;
    } else if (prop == "justify-content") {
        if (ascii_ieq(val, "center")) st.justify_content = JustifyContent::Center;
        else if (ascii_ieq(val, "flex-end") || ascii_ieq(val, "end")) st.justify_content = JustifyContent::FlexEnd;
        else if (ascii_ieq(val, "space-between")) st.justify_content = JustifyContent::SpaceBetween;
        else if (ascii_ieq(val, "space-around")) st.justify_content = JustifyContent::SpaceAround;
        else if (ascii_ieq(val, "space-evenly")) st.justify_content = JustifyContent::SpaceEvenly;
        else st.justify_content = JustifyContent::FlexStart;
    } else if (prop == "align-items") {
        if (ascii_ieq(val, "center")) st.align_items = AlignItems::Center;
        else if (ascii_ieq(val, "flex-start") || ascii_ieq(val, "start")) st.align_items = AlignItems::FlexStart;
        else if (ascii_ieq(val, "flex-end") || ascii_ieq(val, "end")) st.align_items = AlignItems::FlexEnd;
        else st.align_items = AlignItems::Stretch;
    } else if (prop == "flex") {
        auto toks = split_ws(val);
        if (toks.size() == 1) {
            if (ascii_ieq(toks[0], "none")) { st.flex_grow = 0; st.flex_shrink = 0; st.flex_basis = Length::auto_len(); }
            else if (ascii_ieq(toks[0], "auto")) { st.flex_grow = 1; st.flex_shrink = 1; st.flex_basis = Length::auto_len(); }
            else {
                float g = 0;
                if (parse_float(toks[0], g)) { st.flex_grow = g; st.flex_shrink = 1; st.flex_basis = Length::px(0); }
            }
        } else if (toks.size() >= 2) {
            parse_float(toks[0], st.flex_grow);
            parse_float(toks[1], st.flex_shrink);
            if (toks.size() >= 3) parse_length(toks[2], st.flex_basis);
        }
    } else if (prop == "flex-grow") {
        parse_float(val, st.flex_grow);
    } else if (prop == "flex-shrink") {
        parse_float(val, st.flex_shrink);
    } else if (prop == "flex-basis") {
        parse_length(val, st.flex_basis);
    } else if (prop == "gap" || prop == "grid-gap") {
        auto toks = split_ws(val);
        if (!toks.empty()) {
            st.row_gap = parse_px_val(toks[0], st.font_size, root_font, vw, vh, 0.0f);
            st.col_gap = (toks.size() >= 2) ? parse_px_val(toks[1], st.font_size, root_font, vw, vh, st.row_gap) : st.row_gap;
        }
    } else if (prop == "row-gap") {
        st.row_gap = parse_px_val(val, st.font_size, root_font, vw, vh, 0.0f);
    } else if (prop == "column-gap") {
        st.col_gap = parse_px_val(val, st.font_size, root_font, vw, vh, 0.0f);
    } else if (prop == "grid-template-columns") {
        st.grid_cols = parse_grid_tracks(val);
    } else if (prop == "grid-template-rows") {
        st.grid_rows = parse_grid_tracks(val);
    }
}

struct MatchedDecl {
    const Declaration* decl;
    uint8_t origin; // 0=UA, 1=author, 2=inline
    uint32_t specificity;
    uint32_t order;
};

void compute_rec(const Node* node, const ComputedStyle* parent, float root_font,
                 const std::vector<const Stylesheet*>& sheets, StyleMap& out,
                 float vw, float vh) {
    ComputedStyle st;
    if (parent) {
        // Inherited properties
        st.color = parent->color;
        st.font_size = parent->font_size;
        st.font_weight = parent->font_weight;
        st.font_italic = parent->font_italic;
        st.font_family = parent->font_family;
        st.line_height = parent->line_height;
        st.text_align = parent->text_align;
        st.white_space = parent->white_space;
        st.custom_props = parent->custom_props;
    }

    if (node->is_element()) {
        std::vector<MatchedDecl> matched;
        for (size_t s_idx = 0; s_idx < sheets.size(); ++s_idx) {
            uint8_t origin = (s_idx == 0) ? 0 : 1;
            const auto& sheet = *sheets[s_idx];
            for (const auto& rule : sheet.rules) {
                bool hit = false;
                uint32_t best_spec = 0;
                for (const auto& sel : rule.selectors) {
                    if (matches_selector(node, sel)) {
                        hit = true;
                        best_spec = std::max(best_spec, sel.specificity.packed());
                    }
                }
                if (hit) {
                    for (const auto& d : rule.declarations)
                        matched.push_back({&d, origin, best_spec, rule.order});
                }
            }
        }

        std::vector<Declaration> inline_decls;
        if (node->has_attr("style")) {
            inline_decls = parse_inline_style(node->attr("style"));
            for (const auto& d : inline_decls)
                matched.push_back({&d, 2, 0xFFFFFFFFu, 0xFFFFFFFFu});
        }

        std::stable_sort(matched.begin(), matched.end(), [](const MatchedDecl& a, const MatchedDecl& b) {
            if (a.decl->important != b.decl->important) return !a.decl->important && b.decl->important;
            if (a.origin != b.origin) return a.origin < b.origin;
            if (a.specificity != b.specificity) return a.specificity < b.specificity;
            return a.order < b.order;
        });

        float pfont = parent ? parent->font_size : 16.0f;
        // First pass: custom properties and font-size so em/var() resolve accurately
        for (const auto& m : matched) {
            if ((m.decl->property.size() >= 2 && m.decl->property[0] == '-' && m.decl->property[1] == '-') ||
                m.decl->property == "font-size")
                apply_decl(st, m.decl->property, m.decl->value, pfont, root_font, vw, vh);
        }
        if (node->tag == "html") root_font = st.font_size;
        // Second pass: remaining properties
        for (const auto& m : matched) {
            if (m.decl->property == "font-size" ||
                (m.decl->property.size() >= 2 && m.decl->property[0] == '-' && m.decl->property[1] == '-'))
                continue;
            apply_decl(st, m.decl->property, m.decl->value, pfont, root_font, vw, vh);
        }

        // Presentational HTML attributes (width/height on img, bgcolor)
        if (node->tag == "img") {
            if (st.width.is_auto() && node->has_attr("width")) parse_length(node->attr("width"), st.width);
            if (st.height.is_auto() && node->has_attr("height")) parse_length(node->attr("height"), st.height);
        }
    } else if (node->is_document()) {
        st.display = Display::Block;
    }

    auto [it, _] = out.emplace(node, std::move(st));
    const ComputedStyle* self_st = &it->second;
    for (const auto& ch : node->children)
        compute_rec(ch.get(), self_st, root_font, sheets, out, vw, vh);
}

} // namespace

const Stylesheet& default_ua_stylesheet() {
    static const Stylesheet kUa = parse_css(R"CSS(
        head, title, meta, link, style, script, noscript, template { display: none; }
        html, body, div, p, section, article, aside, header, footer, main, nav, figure, figcaption,
        blockquote, pre, hr, form, fieldset, dl, dt, dd, address { display: block; }
        html { color: #111827; font-size: 16px; }
        body { margin: 8px; }
        h1 { display: block; font-size: 32px; font-weight: 700; margin: 20px 0 12px 0; }
        h2 { display: block; font-size: 24px; font-weight: 700; margin: 18px 0 10px 0; }
        h3 { display: block; font-size: 19px; font-weight: 700; margin: 16px 0 8px 0; }
        h4 { display: block; font-size: 16px; font-weight: 700; margin: 14px 0 6px 0; }
        h5 { display: block; font-size: 14px; font-weight: 700; margin: 12px 0 4px 0; }
        h6 { display: block; font-size: 12px; font-weight: 700; margin: 10px 0 4px 0; }
        p { margin: 10px 0; }
        ul, ol { display: block; margin: 10px 0; padding-left: 28px; }
        li { display: list-item; margin: 4px 0; }
        a { color: #2563eb; text-decoration: underline; }
        strong, b { font-weight: 700; }
        em, i { font-style: italic; }
        code, kbd, samp, tt { font-family: monospace; font-size: 14px; background-color: #f1f5f9; padding: 1px 4px; border-radius: 4px; }
        pre { font-family: monospace; white-space: pre; margin: 12px 0; padding: 12px; background-color: #f1f5f9; border-radius: 6px; }
        blockquote { margin: 12px 24px; padding-left: 12px; border-left: 3px solid #cbd5e1; color: #475569; }
        hr { height: 1px; background-color: #cbd5e1; margin: 16px 0; }
        table { display: table; border-collapse: collapse; margin: 10px 0; }
        tr { display: table-row; }
        td, th { display: table-cell; padding: 6px 10px; border: 1px solid #cbd5e1; }
        th { font-weight: 700; background-color: #f8fafc; }
        img { display: inline-block; }
        button { display: inline-block; padding: 6px 14px; background-color: #e2e8f0; color: #0f172a; border: 1px solid #94a3b8; border-radius: 6px; }
        input { display: inline-block; padding: 6px 10px; background-color: #ffffff; color: #0f172a; border: 1px solid #94a3b8; border-radius: 4px; min-width: 140px; }
    )CSS");
    return kUa;
}

StyleMap compute_styles(const Document& doc, const std::vector<Stylesheet>& author_sheets,
                        float viewport_w, float viewport_h) {
    std::vector<const Stylesheet*> all;
    all.reserve(1 + author_sheets.size());
    all.push_back(&default_ua_stylesheet());
    for (const auto& s : author_sheets) all.push_back(&s);

    StyleMap out;
    if (doc.root) compute_rec(doc.root.get(), nullptr, 16.0f, all, out, viewport_w, viewport_h);
    return out;
}

} // namespace brwsr
