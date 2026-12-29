// CSS Layout engine implementation (Block, Inline, Floats, Flexbox, Grid, Table, SVG, Positioning)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "layout/layout.h"
#include "core/str.h"
#include "gfx/svg.h"

#include <algorithm>
#include <cmath>

namespace brwsr {

namespace {

std::string apply_text_transform(std::string s, TextTransform tt) {
    if (tt == TextTransform::None) return s;
    bool word_start = true;
    for (char& c : s) {
        if (tt == TextTransform::Uppercase && c >= 'a' && c <= 'z') c = static_cast<char>(c - ('a' - 'A'));
        else if (tt == TextTransform::Lowercase && c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
        else if (tt == TextTransform::Capitalize) {
            if (is_ascii_space(c)) word_start = true;
            else if (word_start) {
                if (c >= 'a' && c <= 'z') c = static_cast<char>(c - ('a' - 'A'));
                word_start = false;
            }
        }
    }
    return s;
}

struct FloatRect {
    float x, y, w, h;
    FloatMode side;
};

struct LayoutCtx {
    const StyleMap&   styles;
    FontEngine&       fonts;
    const ImageCache& images;
    float             vw = 1280.0f;
    float             vh = 800.0f;
    float             root_font = 16.0f;

    const ComputedStyle& style_of(const Node* n) const {
        static const ComputedStyle kDefault{};
        auto it = styles.find(n);
        return (it != styles.end()) ? it->second : kDefault;
    }

    float len(const Length& l, float ref_px, float font_px) const {
        return l.resolve(ref_px, font_px, root_font, vw, vh);
    }

    void resolve_edges(LayoutBox& box, float containing_w) const {
        const auto& st = box.style;
        box.pad_t = std::max(0.0f, len(st.padding.top, containing_w, st.font_size));
        box.pad_r = std::max(0.0f, len(st.padding.right, containing_w, st.font_size));
        box.pad_b = std::max(0.0f, len(st.padding.bottom, containing_w, st.font_size));
        box.pad_l = std::max(0.0f, len(st.padding.left, containing_w, st.font_size));
        box.mar_t = st.margin.top.is_auto() ? 0.0f : len(st.margin.top, containing_w, st.font_size);
        box.mar_r = st.margin.right.is_auto() ? 0.0f : len(st.margin.right, containing_w, st.font_size);
        box.mar_b = st.margin.bottom.is_auto() ? 0.0f : len(st.margin.bottom, containing_w, st.font_size);
        box.mar_l = st.margin.left.is_auto() ? 0.0f : len(st.margin.left, containing_w, st.font_size);
    }

    void offset_tree(LayoutBox& box, float dx, float dy) const {
        if (dx == 0.0f && dy == 0.0f) return;
        box.border_box.x += dx;
        box.border_box.y += dy;
        box.content_box.x += dx;
        box.content_box.y += dy;
        for (auto& run : box.inline_runs) {
            run.rect.x += dx;
            run.rect.y += dy;
        }
        for (auto& ch : box.children) offset_tree(*ch, dx, dy);
    }

    bool is_block_level(Display d) const {
        return d == Display::Block || d == Display::Flex || d == Display::Grid ||
               d == Display::Table || d == Display::ListItem;
    }

    bool is_out_of_flow(const ComputedStyle& st) const {
        return st.position == Position::Absolute || st.position == Position::Fixed;
    }

    // Collect children flattening `display: contents` wrappers
    void collect_flow_children(const Node* parent, std::vector<const Node*>& out) const {
        for (const auto& ch : parent->children) {
            if (ch->type == NodeType::Comment) continue;
            if (ch->is_element()) {
                const auto& cst = style_of(ch.get());
                if (cst.display == Display::None) continue;
                if (cst.display == Display::Contents) {
                    collect_flow_children(ch.get(), out);
                    continue;
                }
            }
            out.push_back(ch.get());
        }
    }

    std::shared_ptr<Image> find_img_for(const Node* node) const {
        auto try_key = [&](std::string_view key) -> std::shared_ptr<Image> {
            if (key.empty()) return nullptr;
            auto it = images.find(std::string(key));
            if (it != images.end() && it->second && it->second->valid()) return it->second;
            return nullptr;
        };
        // Prefer parent <a-img src="..."> over gray SVG data-URI placeholders
        if (node->tag == "img" && node->parent && node->parent->is_element() && node->parent->tag == "a-img") {
            std::string_view own = node->attr("src");
            if (own.empty() || ascii_istarts_with(own, "data:image/svg+xml")) {
                if (auto p = try_key(node->parent->attr("src"))) return p;
            }
        }
        if (auto p = try_key(node->attr("src"))) return p;
        if (auto p = try_key(node->attr("data-src"))) return p;
        return nullptr;
    }

    bool has_definite_h(const Length& l, float ch) const {
        if (l.is_auto()) return false;
        if ((l.unit == Length::Unit::Percent || (l.unit == Length::Unit::Calc && l.calc_pct != 0.0f)) && ch < 0.0f)
            return false;
        return true;
    }

    // CSS 2.1 §9.2.1.1: detect inline elements wrapping block/flex/grid/positioned/float children
    // (common with HTML custom elements like <react-partial>, <a-menu>, <turbo-frame>, <shreddit-app>)
    bool inline_has_block_descendant(const Node* node, int depth = 0) const {
        if (!node || !node->is_element() || depth > 8) return false;
        const auto& st = style_of(node);
        if (st.display != Display::Inline) return false;
        if (st.overflow != Overflow::Visible && !st.height.is_auto()) return true;
        for (const auto& ch : node->children) {
            if (!ch->is_element()) continue;
            const auto& cst = style_of(ch.get());
            if (cst.display == Display::None) continue;
            if (is_block_level(cst.display) || is_out_of_flow(cst) || cst.float_mode != FloatMode::None)
                return true;
            if (cst.display == Display::Contents || cst.display == Display::Inline) {
                if (inline_has_block_descendant(ch.get(), depth + 1)) return true;
            }
        }
        return false;
    }

    void get_svg_intrinsic(const Node* svg, float& out_w, float& out_h) const {
        out_w = 0; out_h = 0;
        if (svg->has_attr("width")) parse_float(svg->attr("width"), out_w);
        if (svg->has_attr("height")) parse_float(svg->attr("height"), out_h);
        if ((out_w <= 0 || out_h <= 0) && svg->has_attr("viewbox")) {
            std::string_view vb = svg->attr("viewbox");
            float vals[4]{};
            int cnt = 0;
            size_t p = 0;
            while (p < vb.size() && cnt < 4) {
                while (p < vb.size() && (is_ascii_space(vb[p]) || vb[p] == ',')) ++p;
                size_t s = p;
                while (p < vb.size() && !is_ascii_space(vb[p]) && vb[p] != ',') ++p;
                if (p > s && parse_float(vb.substr(s, p - s), vals[cnt])) ++cnt;
            }
            if (cnt == 4 && vals[2] > 0 && vals[3] > 0) {
                if (out_w <= 0 && out_h <= 0) { out_w = vals[2]; out_h = vals[3]; }
                else if (out_w <= 0) out_w = out_h * (vals[2] / vals[3]);
                else if (out_h <= 0) out_h = out_w * (vals[3] / vals[2]);
            }
        }
        if (out_w <= 0) out_w = 16.0f;
        if (out_h <= 0) out_h = 16.0f;
    }

    struct InlinePiece {
        const Node* node = nullptr;
        const ComputedStyle* style = nullptr;
        std::string text;
        bool is_br = false;
        bool is_box = false;
        std::unique_ptr<LayoutBox> box;
        float pad_x = 0, pad_y = 0;
    };

    void collect_inline_pieces(const Node* node, std::vector<InlinePiece>& out, float avail_w) {
        if (!node) return;
        const auto& st = style_of(node);
        if (st.display == Display::None) return;

        if (node->is_text()) {
            std::string txt = (st.white_space == WhiteSpace::Pre || st.white_space == WhiteSpace::PreWrap)
                ? node->text
                : collapse_whitespace(node->text);
            if (txt.empty()) return;
            const Node* pnode = node->parent ? node->parent : node;
            const auto& pst = style_of(pnode);
            txt = apply_text_transform(std::move(txt), pst.text_transform);
            InlinePiece p;
            p.node = pnode;
            p.style = &pst;
            p.text = std::move(txt);
            out.push_back(std::move(p));
            return;
        }

        if (!node->is_element()) return;
        if (node->tag == "br") {
            InlinePiece p;
            p.node = node;
            p.style = &st;
            p.is_br = true;
            out.push_back(std::move(p));
            return;
        }

        if (st.display == Display::InlineBlock || st.display == Display::InlineFlex ||
            node->tag == "img" || node->tag == "svg" || node->tag == "button" ||
            node->tag == "input" || node->tag == "select" || node->tag == "textarea") {
            auto ib = layout_element(node, avail_w, -1.0f, 0.0f, 0.0f, true);
            if (ib) {
                InlinePiece p;
                p.node = node;
                p.style = &st;
                p.is_box = true;
                p.box = std::move(ib);
                out.push_back(std::move(p));
            }
            return;
        }

        bool styled_inline = (!st.background.transparent() || !st.padding.left.is_auto());
        size_t before = out.size();
        for (const auto& ch : node->children)
            collect_inline_pieces(ch.get(), out, avail_w);
        if (styled_inline) {
            float px = len(st.padding.left, avail_w, st.font_size);
            float py = len(st.padding.top, avail_w, st.font_size);
            for (size_t i = before; i < out.size(); ++i) {
                if (!out[i].is_box && !out[i].is_br) {
                    out[i].pad_x = std::max(out[i].pad_x, px);
                    out[i].pad_y = std::max(out[i].pad_y, py);
                }
            }
        }
    }

    float layout_inline_group(LayoutBox& parent, const std::vector<const Node*>& nodes,
                              float start_x, float start_y, float avail_w) {
        std::vector<InlinePiece> pieces;
        for (const Node* n : nodes) collect_inline_pieces(n, pieces, avail_w);
        if (pieces.empty()) return 0.0f;

        // Ignore whitespace-only inline groups between block elements
        bool any_visible = false;
        for (const auto& p : pieces) {
            if (p.is_box || p.is_br || !trim_view(p.text).empty()) { any_visible = true; break; }
        }
        if (!any_visible) return 0.0f;

        struct LineItem {
            bool is_box = false;
            InlineRun run;
            std::unique_ptr<LayoutBox> box;
            float w = 0, h = 0;
        };
        std::vector<std::vector<LineItem>> lines(1);
        float cur_x = 0.0f;
        const float max_w = std::max(1.0f, avail_w);

        auto flush_line = [&]() {
            if (!lines.back().empty()) lines.emplace_back();
            cur_x = 0.0f;
        };

        for (auto& piece : pieces) {
            if (piece.is_br) {
                lines.emplace_back();
                cur_x = 0.0f;
                continue;
            }
            if (piece.is_box && piece.box) {
                float bw = piece.box->border_box.w + piece.box->mar_l + piece.box->mar_r;
                float bh = piece.box->border_box.h + piece.box->mar_t + piece.box->mar_b;
                if (cur_x > 0.0f && cur_x + bw > max_w) flush_line();
                LineItem it;
                it.is_box = true;
                it.w = bw;
                it.h = bh;
                it.box = std::move(piece.box);
                cur_x += bw;
                lines.back().push_back(std::move(it));
                continue;
            }

            const ComputedStyle& st = *piece.style;
            const float lh = st.font_size * st.line_height;
            const bool preserve_nl = (st.white_space == WhiteSpace::Pre || st.white_space == WhiteSpace::PreWrap);
            const bool allow_wrap = (st.white_space != WhiteSpace::NoWrap && st.white_space != WhiteSpace::Pre);

            size_t i = 0, n = piece.text.size();
            while (i < n) {
                if (preserve_nl && piece.text[i] == '\n') {
                    lines.emplace_back();
                    cur_x = 0.0f;
                    ++i;
                    continue;
                }
                if (cur_x == 0.0f && !preserve_nl && piece.text[i] == ' ') {
                    ++i;
                    continue;
                }
                size_t seg_end = i;
                if (allow_wrap) {
                    if (piece.text[i] == ' ') seg_end = i + 1;
                    else {
                        while (seg_end < n && piece.text[seg_end] != ' ' && (!preserve_nl || piece.text[seg_end] != '\n'))
                            ++seg_end;
                    }
                } else {
                    while (seg_end < n && (!preserve_nl || piece.text[seg_end] != '\n')) ++seg_end;
                }
                std::string word(piece.text.substr(i, seg_end - i));
                i = seg_end;
                if (word.empty()) continue;

                float tw = fonts.measure_text(word, st.font_family, st.font_size, st.font_weight, st.font_italic);
                float full_w = tw + piece.pad_x * 2.0f;
                float full_h = lh + piece.pad_y * 2.0f;

                if (allow_wrap && cur_x > 0.0f && cur_x + full_w > max_w) {
                    flush_line();
                    if (word == " ") continue;
                }

                if (!lines.back().empty() && !lines.back().back().is_box) {
                    auto& prev = lines.back().back();
                    if (prev.run.node == piece.node && prev.run.color == st.color &&
                        prev.run.font_size == st.font_size && prev.run.font_weight == st.font_weight &&
                        prev.run.font_family == st.font_family && prev.run.background == st.background &&
                        prev.run.visible == st.visible && piece.pad_x == 0.0f) {
                        prev.run.text += word;
                        prev.w += tw;
                        prev.run.rect.w += tw;
                        cur_x += tw;
                        continue;
                    }
                }

                LineItem it;
                it.is_box = false;
                it.w = full_w;
                it.h = full_h;
                it.run.node = piece.node;
                it.run.text = std::move(word);
                it.run.rect = {0, 0, full_w, full_h};
                it.run.color = st.color;
                it.run.background = st.background;
                it.run.border_radius = st.border_radius;
                it.run.pad_x = piece.pad_x;
                it.run.pad_y = piece.pad_y;
                it.run.font_size = st.font_size;
                it.run.font_weight = st.font_weight;
                it.run.font_italic = st.font_italic;
                it.run.font_family = st.font_family;
                it.run.underline = st.underline;
                it.run.line_through = st.line_through;
                it.run.visible = st.visible;
                cur_x += full_w;
                lines.back().push_back(std::move(it));
            }
        }

        if (lines.size() > 1 && lines.back().empty()) lines.pop_back();

        float y = start_y;
        const TextAlign align = parent.style.text_align;
        const float indent = len(parent.style.text_indent, avail_w, parent.style.font_size);
        const bool hide_indented_text = (indent <= -500.0f);
        size_t line_idx = 0;
        for (auto& line : lines) {
            if (line.empty()) {
                y += parent.style.font_size * parent.style.line_height;
                ++line_idx;
                continue;
            }
            if (!line.back().is_box && line.back().run.text == " ") line.pop_back();
            float line_w = 0.0f, line_h = 0.0f;
            for (const auto& it : line) {
                line_w += it.w;
                line_h = std::max(line_h, it.h);
            }
            float x = start_x + (line_idx == 0 ? indent : 0.0f);
            if (align == TextAlign::Center && line_w < avail_w) x += (avail_w - line_w) * 0.5f;
            else if (align == TextAlign::Right && line_w < avail_w) x += (avail_w - line_w);

            for (auto& it : line) {
                if (it.is_box && it.box) {
                    float bx = x + it.box->mar_l;
                    float by = y + (line_h - it.h) * 0.5f + it.box->mar_t;
                    offset_tree(*it.box, bx - it.box->border_box.x, by - it.box->border_box.y);
                    parent.children.push_back(std::move(it.box));
                } else if (!hide_indented_text) {
                    it.run.rect.x = x;
                    it.run.rect.y = y + (line_h - it.h) * 0.5f;
                    parent.inline_runs.push_back(std::move(it.run));
                }
                x += it.w;
            }
            y += line_h;
            ++line_idx;
        }
        return y - start_y;
    }

    float compute_intrinsic_width(const Node* node, float max_w) {
        if (!node) return 0.0f;
        const auto& st = style_of(node);
        if (st.display == Display::None) return 0.0f;
        float pad = std::max(0.0f, len(st.padding.left, max_w, st.font_size)) +
                    std::max(0.0f, len(st.padding.right, max_w, st.font_size)) +
                    st.border_left + st.border_right;
        if (!st.width.is_auto()) {
            float w = len(st.width, max_w, st.font_size);
            if (st.box_sizing == BoxSizing::ContentBox) w += pad;
            return std::clamp(w, 0.0f, max_w);
        }
        if (node->is_element() && node->tag == "img") {
            if (auto img = find_img_for(node)) return std::min(max_w, static_cast<float>(img->width) + pad);
            float aw = 0;
            if (node->has_attr("width") && parse_float(node->attr("width"), aw) && aw > 0) return std::min(max_w, aw + pad);
            return 0.0f;
        }
        if (node->is_element() && node->tag == "svg") {
            float sw = 0, sh = 0;
            get_svg_intrinsic(node, sw, sh);
            if (has_definite_h(st.height, -1.0f) && sh > 0.0f) {
                float rh = len(st.height, 0.0f, st.font_size);
                sw = rh * (sw / sh);
            }
            return std::min(max_w, sw + pad);
        }
        if (node->is_element() && (node->tag == "input" || node->tag == "select")) {
            std::string_view type = node->attr("type");
            if (node->tag == "input" && (ascii_ieq(type, "radio") || ascii_ieq(type, "checkbox")))
                return 14.0f;
            if (node->tag == "input" && (ascii_ieq(type, "submit") || ascii_ieq(type, "button") || ascii_ieq(type, "reset"))) {
                std::string_view label = node->has_attr("value") ? node->attr("value") : std::string_view("Submit");
                return std::min(max_w, fonts.measure_text(label, st.font_family, st.font_size, st.font_weight, st.font_italic) + pad + 8.0f);
            }
            float mw = len(st.min_width, max_w, st.font_size);
            return std::max(mw, 140.0f);
        }
        // For flex row containers, sum children's intrinsic widths + gaps
        if (st.display == Display::Flex || st.display == Display::InlineFlex) {
            std::vector<const Node*> kids;
            collect_flow_children(node, kids);
            float sum = pad;
            bool is_row = (st.flex_dir == FlexDir::Row || st.flex_dir == FlexDir::RowReverse);
            size_t cnt = 0;
            for (const Node* k : kids) {
                if (k->is_element() && is_out_of_flow(style_of(k))) continue;
                float kw = k->is_text()
                    ? fonts.measure_text(trim_view(collapse_whitespace(k->text)), st.font_family, st.font_size, st.font_weight, st.font_italic)
                    : compute_intrinsic_width(k, max_w);
                if (kw <= 0.0f) continue;
                if (is_row) {
                    if (cnt > 0) sum += st.col_gap;
                    sum += kw;
                } else {
                    sum = std::max(sum, kw + pad);
                }
                ++cnt;
            }
            return std::min(max_w, sum);
        }

        // General shrink-to-fit width: sum direct inline/svg/img pieces + text + child spacing
        float w = 0.0f;
        std::function<void(const Node*)> measure_rec = [&](const Node* n) {
            if (!n) return;
            if (n->is_text()) {
                std::string t = collapse_whitespace(n->text);
                if (!t.empty()) {
                    const auto& pst = style_of(n->parent ? n->parent : n);
                    if (len(pst.text_indent, max_w, pst.font_size) <= -500.0f) return;
                    w += fonts.measure_text(t, pst.font_family, pst.font_size, pst.font_weight, pst.font_italic);
                }
                return;
            }
            if (!n->is_element()) return;
            const auto& nst = style_of(n);
            if (nst.display == Display::None || nst.visually_hidden || is_out_of_flow(nst)) return;
            float nmar = (nst.margin.left.is_auto() ? 0.0f : std::max(0.0f, len(nst.margin.left, max_w, nst.font_size))) +
                         (nst.margin.right.is_auto() ? 0.0f : std::max(0.0f, len(nst.margin.right, max_w, nst.font_size)));
            float npad = std::max(0.0f, len(nst.padding.left, max_w, nst.font_size)) +
                         std::max(0.0f, len(nst.padding.right, max_w, nst.font_size)) +
                         nst.border_left + nst.border_right;
            if (!nst.width.is_auto() && nst.width.unit != Length::Unit::Percent && nst.width.unit != Length::Unit::Calc) {
                float nw = len(nst.width, max_w, nst.font_size);
                if (nst.box_sizing == BoxSizing::ContentBox) nw += npad;
                w += nw + nmar;
                return;
            }
            if (n->tag == "svg") {
                float sw = 0, sh = 0;
                get_svg_intrinsic(n, sw, sh);
                if (has_definite_h(nst.height, -1.0f) && sh > 0.0f) sw = len(nst.height, 0.0f, nst.font_size) * (sw / sh);
                w += sw + npad + nmar;
                return;
            }
            if (n->tag == "img") {
                if (auto img = find_img_for(n)) w += static_cast<float>(img->width) + npad + nmar;
                else if (n->has_attr("width")) { float aw = 0; if (parse_float(n->attr("width"), aw)) w += aw + npad + nmar; }
                return;
            }
            if (n->tag == "input") {
                w += compute_intrinsic_width(n, max_w) + nmar;
                return;
            }
            w += npad + nmar;
            if (nst.display == Display::InlineBlock || nst.display == Display::InlineFlex) w += 4.0f;
            for (const auto& ch : n->children) measure_rec(ch.get());
        };
        for (const auto& ch : node->children) measure_rec(ch.get());
        return std::min(max_w, w + pad + 4.0f);
    }

    void layout_flex(LayoutBox& box, float content_x, float content_y, float content_w, float content_h) {
        const auto& st = box.style;
        const bool is_row = (st.flex_dir == FlexDir::Row || st.flex_dir == FlexDir::RowReverse);
        const bool reversed = (st.flex_dir == FlexDir::RowReverse || st.flex_dir == FlexDir::ColumnReverse);

        std::vector<const Node*> raw_children;
        collect_flow_children(box.node, raw_children);

        std::vector<const Node*> items;
        std::vector<const Node*> out_of_flow;
        for (const Node* ch : raw_children) {
            if (ch->is_text()) {
                if (!trim_view(ch->text).empty()) items.push_back(ch);
                continue;
            }
            if (!ch->is_element()) continue;
            const auto& cst = style_of(ch);
            if (cst.display == Display::None) continue;
            if (is_out_of_flow(cst)) { out_of_flow.push_back(ch); continue; }
            items.push_back(ch);
        }

        if (items.empty()) {
            box.content_box.h = 0.0f;
            layout_out_of_flow(box, out_of_flow);
            return;
        }

        // Stable sort by CSS `order`
        std::stable_sort(items.begin(), items.end(), [&](const Node* a, const Node* b) {
            return style_of(a).order < style_of(b).order;
        });
        if (reversed) std::reverse(items.begin(), items.end());

        auto make_anon_text_box = [&](const Node* tnode, float avail_w) -> std::unique_ptr<LayoutBox> {
            auto tb = std::make_unique<LayoutBox>();
            tb->node = tnode;
            tb->style = st;
            tb->style.background = Color::clear();
            tb->style.border_top = tb->style.border_right = tb->style.border_bottom = tb->style.border_left = 0;
            tb->border_box = {0, 0, avail_w, 0};
            tb->content_box = {0, 0, avail_w, 0};
            float h = layout_inline_group(*tb, {tnode}, 0, 0, avail_w);
            float max_r = 0.0f;
            for (const auto& r : tb->inline_runs) max_r = std::max(max_r, r.rect.x + r.rect.w);
            tb->border_box.w = tb->content_box.w = std::min(avail_w, max_r);
            tb->border_box.h = tb->content_box.h = h;
            return tb;
        };

        if (!is_row) {
            float cur_y = content_y;
            for (size_t i = 0; i < items.size(); ++i) {
                std::unique_ptr<LayoutBox> ch;
                if (items[i]->is_text()) {
                    ch = make_anon_text_box(items[i], content_w);
                    offset_tree(*ch, content_x, cur_y);
                } else {
                    const auto& cst = style_of(items[i]);
                    AlignItems al = (cst.align_self != AlignItems::Auto) ? cst.align_self : st.align_items;
                    bool shrink = (al != AlignItems::Stretch && cst.width.is_auto());
                    ch = layout_element(items[i], content_w, content_h, content_x, cur_y, shrink);
                    if (ch && al == AlignItems::Center && ch->border_box.w < content_w)
                        offset_tree(*ch, (content_w - ch->border_box.w) * 0.5f, 0.0f);
                    else if (ch && al == AlignItems::FlexEnd && ch->border_box.w < content_w)
                        offset_tree(*ch, content_w - ch->border_box.w, 0.0f);
                }
                if (!ch) continue;
                cur_y += ch->mar_t + ch->border_box.h + ch->mar_b;
                if (i + 1 < items.size()) cur_y += st.row_gap;
                box.children.push_back(std::move(ch));
            }
            box.content_box.h = cur_y - content_y;
            layout_out_of_flow(box, out_of_flow);
            return;
        }

        // Row flex layout
        struct FlexItem {
            const Node* node;
            float basis = 0, grow = 0, shrink = 1;
            float mar_l = 0, mar_r = 0;
            bool  mar_l_auto = false, mar_r_auto = false;
            std::unique_ptr<LayoutBox> laid;
        };
        std::vector<std::vector<FlexItem>> lines(1);
        float line_used = 0.0f;
        for (const Node* n : items) {
            FlexItem fi;
            fi.node = n;
            if (n->is_text()) {
                std::string t = trim(collapse_whitespace(n->text));
                fi.basis = std::min(content_w, fonts.measure_text(t, st.font_family, st.font_size, st.font_weight, st.font_italic) + 2.0f);
            } else {
                const auto& cst = style_of(n);
                fi.grow = cst.flex_grow;
                fi.shrink = cst.flex_shrink;
                fi.mar_l_auto = cst.margin.left.is_auto();
                fi.mar_r_auto = cst.margin.right.is_auto();
                fi.mar_l = fi.mar_l_auto ? 0.0f : len(cst.margin.left, content_w, cst.font_size);
                fi.mar_r = fi.mar_r_auto ? 0.0f : len(cst.margin.right, content_w, cst.font_size);
                if (!cst.flex_basis.is_auto()) {
                    fi.basis = len(cst.flex_basis, content_w, cst.font_size);
                } else if (!cst.width.is_auto()) {
                    fi.basis = len(cst.width, content_w, cst.font_size);
                    if (cst.box_sizing == BoxSizing::ContentBox)
                        fi.basis += len(cst.padding.left, content_w, cst.font_size) + len(cst.padding.right, content_w, cst.font_size) + cst.border_left + cst.border_right;
                } else {
                    fi.basis = compute_intrinsic_width(n, content_w);
                }
            }
            float needed = fi.basis + fi.mar_l + fi.mar_r + (lines.back().empty() ? 0.0f : st.col_gap);
            if (st.flex_wrap == FlexWrap::Wrap && !lines.back().empty() && line_used + needed > content_w + 0.5f) {
                lines.emplace_back();
                line_used = 0.0f;
                needed = fi.basis + fi.mar_l + fi.mar_r;
            }
            line_used += needed;
            lines.back().push_back(std::move(fi));
        }

        float cur_y = content_y;
        for (size_t li = 0; li < lines.size(); ++li) {
            auto& line = lines[li];
            float total_gap = (line.size() > 1) ? st.col_gap * static_cast<float>(line.size() - 1) : 0.0f;
            float base_sum = total_gap, grow_sum = 0.0f, shrink_weighted = 0.0f;
            for (const auto& fi : line) {
                base_sum += fi.basis + fi.mar_l + fi.mar_r;
                grow_sum += fi.grow;
                shrink_weighted += fi.shrink * fi.basis;
            }
            float free_space = content_w - base_sum;

            float max_h = 0.0f;
            for (auto& fi : line) {
                float target_w = fi.basis;
                if (free_space > 0.0f && grow_sum > 0.0f) {
                    target_w += free_space * (fi.grow / grow_sum);
                } else if (free_space < 0.0f && shrink_weighted > 0.0f && fi.shrink > 0.0f) {
                    target_w = std::max(0.0f, fi.basis + free_space * ((fi.shrink * fi.basis) / shrink_weighted));
                }
                if (fi.node->is_text()) {
                    fi.laid = make_anon_text_box(fi.node, std::max(1.0f, target_w));
                } else {
                    fi.laid = layout_element_fixed_w(fi.node, std::max(0.0f, target_w), content_h, 0.0f, 0.0f);
                }
                if (fi.laid) max_h = std::max(max_h, fi.laid->border_box.h + fi.laid->mar_t + fi.laid->mar_b);
            }

            float used_w = total_gap;
            int auto_margins = 0;
            for (const auto& fi : line) {
                if (fi.laid) used_w += fi.laid->border_box.w + fi.mar_l + fi.mar_r;
                if (fi.mar_l_auto) ++auto_margins;
                if (fi.mar_r_auto) ++auto_margins;
            }
            float rem = std::max(0.0f, content_w - used_w);
            float auto_m_share = (auto_margins > 0) ? (rem / static_cast<float>(auto_margins)) : 0.0f;

            float x = content_x;
            float extra_gap = 0.0f;
            if (auto_margins == 0) {
                if (st.justify_content == JustifyContent::Center) x += rem * 0.5f;
                else if (st.justify_content == JustifyContent::FlexEnd) x += rem;
                else if (st.justify_content == JustifyContent::SpaceBetween && line.size() > 1)
                    extra_gap = rem / static_cast<float>(line.size() - 1);
                else if (st.justify_content == JustifyContent::SpaceAround && !line.empty()) {
                    extra_gap = rem / static_cast<float>(line.size());
                    x += extra_gap * 0.5f;
                } else if (st.justify_content == JustifyContent::SpaceEvenly && !line.empty()) {
                    extra_gap = rem / static_cast<float>(line.size() + 1);
                    x += extra_gap;
                }
            }

            for (size_t i = 0; i < line.size(); ++i) {
                auto& fi = line[i];
                if (!fi.laid) continue;
                float ml = fi.mar_l_auto ? auto_m_share : fi.mar_l;
                float mr = fi.mar_r_auto ? auto_m_share : fi.mar_r;
                float item_h = fi.laid->border_box.h + fi.laid->mar_t + fi.laid->mar_b;
                AlignItems al = (!fi.node->is_text() && fi.laid->style.align_self != AlignItems::Auto)
                    ? fi.laid->style.align_self : st.align_items;
                float iy = cur_y + fi.laid->mar_t;
                if (al == AlignItems::Center) iy = cur_y + (max_h - item_h) * 0.5f + fi.laid->mar_t;
                else if (al == AlignItems::FlexEnd) iy = cur_y + (max_h - item_h) + fi.laid->mar_t;
                else if (al == AlignItems::Stretch && fi.laid->style.height.is_auto()) {
                    float dh = max_h - item_h;
                    if (dh > 0.0f) { fi.laid->border_box.h += dh; fi.laid->content_box.h += dh; }
                }
                float ix = x + ml;
                offset_tree(*fi.laid, ix - fi.laid->border_box.x, iy - fi.laid->border_box.y);
                x += ml + fi.laid->border_box.w + mr;
                if (i + 1 < line.size()) x += st.col_gap + extra_gap;
                box.children.push_back(std::move(fi.laid));
            }
            cur_y += max_h;
            if (li + 1 < lines.size()) cur_y += st.row_gap;
        }
        box.content_box.h = cur_y - content_y;
        layout_out_of_flow(box, out_of_flow);
    }

    void layout_grid(LayoutBox& box, float content_x, float content_y, float content_w, float content_h) {
        const auto& st = box.style;
        std::vector<const Node*> raw_children;
        collect_flow_children(box.node, raw_children);

        std::vector<const Node*> items, out_of_flow;
        for (const Node* ch : raw_children) {
            if (!ch->is_element()) continue;
            const auto& cst = style_of(ch);
            if (cst.display == Display::None) continue;
            if (is_out_of_flow(cst)) { out_of_flow.push_back(ch); continue; }
            items.push_back(ch);
        }
        if (items.empty()) {
            box.content_box.h = 0.0f;
            layout_out_of_flow(box, out_of_flow);
            return;
        }

        size_t ncols = st.grid_cols.empty()
            ? (st.grid_auto_flow_col ? std::clamp(items.size(), size_t{1}, size_t{12}) : 1)
            : st.grid_cols.size();
        float total_cgap = (ncols > 1) ? st.col_gap * static_cast<float>(ncols - 1) : 0.0f;
        std::vector<float> col_w(ncols, 0.0f), col_x(ncols, 0.0f);
        float fixed_sum = 0.0f, fr_sum = 0.0f;
        for (size_t c = 0; c < ncols; ++c) {
            Length track = (c < st.grid_cols.size()) ? st.grid_cols[c]
                         : (st.grid_auto_flow_col ? st.grid_auto_col : Length::auto_len());
            if (track.is_auto()) fr_sum += 1.0f;
            else if (track.unit == Length::Unit::Fr) fr_sum += std::max(0.01f, track.value);
            else { col_w[c] = len(track, content_w, st.font_size); fixed_sum += col_w[c]; }
        }
        float rem = std::max(0.0f, content_w - total_cgap - fixed_sum);
        for (size_t c = 0; c < ncols; ++c) {
            Length track = (c < st.grid_cols.size()) ? st.grid_cols[c]
                         : (st.grid_auto_flow_col ? st.grid_auto_col : Length::auto_len());
            if (track.is_auto())
                col_w[c] = (fr_sum > 0.0f) ? rem * (1.0f / fr_sum) : 0.0f;
            else if (track.unit == Length::Unit::Fr)
                col_w[c] = (fr_sum > 0.0f) ? rem * (std::max(0.01f, track.value) / fr_sum) : 0.0f;
            col_x[c] = (c == 0) ? content_x : (col_x[c - 1] + col_w[c - 1] + st.col_gap);
        }

        // Place items respecting grid-column start & span
        struct Placed { const Node* node; size_t col, span, row; std::unique_ptr<LayoutBox> box; };
        std::vector<Placed> placed;
        size_t cur_col = 0, cur_row = 0;
        for (const Node* n : items) {
            const auto& cst = style_of(n);
            size_t span = std::clamp(static_cast<size_t>(std::max(1, cst.grid_col_span)), size_t{1}, ncols);
            size_t col = cur_col;
            if (cst.grid_col_start > 0) {
                col = std::min(static_cast<size_t>(cst.grid_col_start - 1), ncols - 1);
                if (col < cur_col) ++cur_row;
            } else if (col + span > ncols) {
                col = 0;
                ++cur_row;
            }
            if (col + span > ncols) span = ncols - col;
            placed.push_back({n, col, span, cur_row, nullptr});
            cur_col = col + span;
            if (cur_col >= ncols) { cur_col = 0; ++cur_row; }
        }
        size_t nrows = placed.empty() ? 0 : (placed.back().row + 1);
        std::vector<float> row_h(nrows, 0.0f);

        for (auto& pl : placed) {
            float item_w = 0.0f;
            for (size_t c = 0; c < pl.span; ++c) {
                if (c > 0) item_w += st.col_gap;
                item_w += col_w[pl.col + c];
            }
            pl.box = layout_element_fixed_w(pl.node, item_w, content_h, 0.0f, 0.0f);
            if (pl.box) row_h[pl.row] = std::max(row_h[pl.row], pl.box->border_box.h + pl.box->mar_t + pl.box->mar_b);
        }

        std::vector<float> row_y(nrows, content_y);
        for (size_t r = 0; r < nrows; ++r) {
            if (r < st.grid_rows.size() && !st.grid_rows[r].is_auto() && st.grid_rows[r].unit != Length::Unit::Fr)
                row_h[r] = std::max(row_h[r], len(st.grid_rows[r], vh, st.font_size));
            if (r > 0) row_y[r] = row_y[r - 1] + row_h[r - 1] + st.row_gap;
        }

        for (auto& pl : placed) {
            if (!pl.box) continue;
            auto& ch = *pl.box;
            if (ch.style.height.is_auto()) {
                float dh = row_h[pl.row] - (ch.border_box.h + ch.mar_t + ch.mar_b);
                if (dh > 0.0f) { ch.border_box.h += dh; ch.content_box.h += dh; }
            }
            offset_tree(ch, (col_x[pl.col] + ch.mar_l) - ch.border_box.x, (row_y[pl.row] + ch.mar_t) - ch.border_box.y);
            box.children.push_back(std::move(pl.box));
        }

        box.content_box.h = nrows ? (row_y.back() + row_h.back() - content_y) : 0.0f;
        layout_out_of_flow(box, out_of_flow);
    }

    void layout_table(LayoutBox& box, float content_x, float content_y, float content_w) {
        std::vector<const Node*> rows;
        std::function<void(const Node*)> find_rows = [&](const Node* n) {
            for (const auto& ch : n->children) {
                if (!ch->is_element()) continue;
                const auto& cst = style_of(ch.get());
                if (cst.display == Display::None) continue;
                if (ch->tag == "tr" || cst.display == Display::TableRow) rows.push_back(ch.get());
                else if (ch->tag == "thead" || ch->tag == "tbody" || ch->tag == "tfoot") find_rows(ch.get());
            }
        };
        find_rows(box.node);
        if (rows.empty()) { box.content_box.h = 0.0f; return; }

        const float sp = std::max(0.0f, box.style.border_spacing);
        auto cell_span = [](const Node* c) -> size_t {
            int s = 1;
            if (c->has_attr("colspan")) parse_int(c->attr("colspan"), s);
            return static_cast<size_t>(std::clamp(s, 1, 64));
        };

        size_t max_cols = 1;
        for (const Node* r : rows) {
            size_t c = 0;
            for (const auto& ch : r->children)
                if (ch->is_element() && (ch->tag == "td" || ch->tag == "th" || style_of(ch.get()).display == Display::TableCell))
                    c += cell_span(ch.get());
            max_cols = std::max(max_cols, c);
        }

        // Compute per-column widths respecting explicit cell widths (e.g., GitHub ContributionCalendar 10px cells)
        std::vector<float> col_w(max_cols, 0.0f);
        bool any_explicit = false;
        for (const Node* r : rows) {
            size_t col = 0;
            for (const auto& ch : r->children) {
                if (!ch->is_element()) continue;
                const auto& cst = style_of(ch.get());
                if (ch->tag != "td" && ch->tag != "th" && cst.display != Display::TableCell) continue;
                size_t span = cell_span(ch.get());
                if (span == 1 && col < max_cols && !cst.width.is_auto() && cst.width.unit != Length::Unit::Percent) {
                    float cw = len(cst.width, content_w, cst.font_size);
                    if (cst.box_sizing == BoxSizing::ContentBox)
                        cw += len(cst.padding.left, content_w, cst.font_size) + len(cst.padding.right, content_w, cst.font_size) + cst.border_left + cst.border_right;
                    col_w[col] = std::max(col_w[col], cw);
                    any_explicit = true;
                }
                col += span;
            }
        }

        float total_sp = sp * static_cast<float>(max_cols + 1);
        float avail_cols_w = std::max(1.0f, content_w - total_sp);
        if (any_explicit) {
            float used = 0.0f;
            size_t unset = 0;
            for (float w : col_w) { if (w > 0.0f) used += w; else ++unset; }
            float fill_w = unset > 0 ? std::max(10.0f, std::min(60.0f, (avail_cols_w - used) / static_cast<float>(unset))) : 0.0f;
            for (float& w : col_w) if (w <= 0.0f) w = fill_w;
            float sum = 0.0f;
            for (float w : col_w) sum += w;
            if (sum > avail_cols_w && sum > 0.0f) {
                float scale = avail_cols_w / sum;
                for (float& w : col_w) w *= scale;
            }
        } else {
            float eq = avail_cols_w / static_cast<float>(max_cols);
            for (float& w : col_w) w = eq;
        }

        std::vector<float> col_x(max_cols, content_x + sp);
        for (size_t c = 1; c < max_cols; ++c) col_x[c] = col_x[c - 1] + col_w[c - 1] + sp;

        float cur_y = content_y + sp;
        for (const Node* r : rows) {
            const auto& rst = style_of(r);
            float explicit_rh = has_definite_h(rst.height, -1.0f) ? len(rst.height, 0.0f, rst.font_size) : 0.0f;
            struct PlacedCell { std::unique_ptr<LayoutBox> box; size_t col; };
            std::vector<PlacedCell> cells;
            float row_h = explicit_rh;
            size_t col = 0;
            for (const auto& ch : r->children) {
                if (!ch->is_element()) continue;
                if (ch->tag != "td" && ch->tag != "th" && style_of(ch.get()).display != Display::TableCell) continue;
                size_t span = cell_span(ch.get());
                float cw = 0.0f;
                for (size_t k = 0; k < span && col + k < max_cols; ++k) {
                    if (k > 0) cw += sp;
                    cw += col_w[col + k];
                }
                auto cell = layout_element_fixed_w(ch.get(), cw, explicit_rh > 0.0f ? explicit_rh : -1.0f, 0.0f, 0.0f);
                if (cell) row_h = std::max(row_h, cell->border_box.h);
                cells.push_back({std::move(cell), col});
                col += span;
            }
            for (auto& pc : cells) {
                if (pc.box && pc.col < max_cols) {
                    float dh = row_h - pc.box->border_box.h;
                    if (dh > 0.0f) { pc.box->border_box.h += dh; pc.box->content_box.h += dh; }
                    offset_tree(*pc.box, col_x[pc.col] - pc.box->border_box.x, cur_y - pc.box->border_box.y);
                    box.children.push_back(std::move(pc.box));
                }
            }
            cur_y += row_h + sp;
        }
        box.content_box.h = cur_y - content_y;
    }

    void layout_out_of_flow(LayoutBox& box, const std::vector<const Node*>& out_of_flow) {
        const float vert_pb = box.pad_t + box.pad_b + box.style.border_top + box.style.border_bottom;
        for (const Node* oof : out_of_flow) {
            const auto& ost = style_of(oof);
            const bool is_fixed = (ost.position == Position::Fixed);
            float ref_x = is_fixed ? 0.0f : box.border_box.x;
            float ref_y = is_fixed ? 0.0f : box.border_box.y;
            float ref_w = is_fixed ? vw : box.border_box.w;
            float ref_h = is_fixed ? vh : std::max(box.content_box.h + vert_pb, 1.0f);
            bool has_lr = !ost.left.is_auto() && !ost.right.is_auto() && ost.width.is_auto();
            float target_w = ref_w;
            if (has_lr) target_w = std::max(0.0f, ref_w - len(ost.left, ref_w, ost.font_size) - len(ost.right, ref_w, ost.font_size));
            auto ob = has_lr
                ? layout_element_fixed_w(oof, target_w, ref_h, ref_x, ref_y)
                : layout_element(oof, ref_w, ref_h, ref_x, ref_y, ost.width.is_auto());
            if (!ob) continue;
            float nx = ob->border_box.x, ny = ob->border_box.y;
            if (!ost.left.is_auto()) nx = ref_x + len(ost.left, ref_w, ost.font_size);
            else if (!ost.right.is_auto()) nx = ref_x + ref_w - len(ost.right, ref_w, ost.font_size) - ob->border_box.w;
            if (!ost.top.is_auto()) ny = ref_y + len(ost.top, ref_h, ost.font_size);
            else if (!ost.bottom.is_auto()) ny = ref_y + ref_h - len(ost.bottom, ref_h, ost.font_size) - ob->border_box.h;
            offset_tree(*ob, nx - ob->border_box.x, ny - ob->border_box.y);
            box.children.push_back(std::move(ob));
        }
    }

    std::unique_ptr<LayoutBox> layout_element_fixed_w(const Node* node, float forced_border_w, float containing_h, float x, float y) {
        return layout_element_impl(node, forced_border_w, containing_h, x, y, false, true);
    }

    std::unique_ptr<LayoutBox> layout_element(const Node* node, float containing_w, float containing_h, float x, float y, bool shrink_to_fit) {
        return layout_element_impl(node, containing_w, containing_h, x, y, shrink_to_fit, false);
    }

    std::unique_ptr<LayoutBox> layout_element_impl(const Node* node, float containing_w, float containing_h, float x, float y,
                                                   bool shrink_to_fit, bool force_border_w, float* out_float_bottom = nullptr) {
        if (!node) return nullptr;
        const auto& st = style_of(node);
        if (st.display == Display::None) return nullptr;

        auto box = std::make_unique<LayoutBox>();
        box->node = node;
        box->style = st;
        if (st.visually_hidden) {
            box->style.visible = false;
            box->border_box = {x, y, 0.0f, 0.0f};
            box->content_box = {x, y, 0.0f, 0.0f};
            return box;
        }
        resolve_edges(*box, containing_w);

        if (!st.background_image.empty()) {
            auto bit = images.find(st.background_image);
            if (bit != images.end() && bit->second && bit->second->valid()) box->bg_image = bit->second;
        }

        float border_w = 0.0f;
        const float horiz_pb = box->pad_l + box->pad_r + st.border_left + st.border_right;
        const float vert_pb = box->pad_t + box->pad_b + st.border_top + st.border_bottom;

        if (force_border_w) {
            border_w = forced_width_clamp(containing_w, st, containing_w);
        } else if (!st.width.is_auto()) {
            float w = len(st.width, containing_w, st.font_size);
            border_w = (st.box_sizing == BoxSizing::BorderBox) ? w : (w + horiz_pb);
        } else if (shrink_to_fit) {
            border_w = compute_intrinsic_width(node, std::max(0.0f, containing_w - box->mar_l - box->mar_r));
        } else {
            border_w = std::max(0.0f, containing_w - box->mar_l - box->mar_r);
        }

        if (!force_border_w) {
            if (!st.min_width.is_auto()) {
                float mw = len(st.min_width, containing_w, st.font_size);
                if (st.box_sizing == BoxSizing::ContentBox) mw += horiz_pb;
                border_w = std::max(border_w, mw);
            }
            if (!st.max_width.is_auto()) {
                float mw = len(st.max_width, containing_w, st.font_size);
                if (st.box_sizing == BoxSizing::ContentBox) mw += horiz_pb;
                border_w = std::min(border_w, mw);
            }
        }

        float bx = x + box->mar_l;
        if (!force_border_w && !shrink_to_fit && st.margin.left.is_auto() && st.margin.right.is_auto() && border_w < containing_w) {
            bx = x + (containing_w - border_w) * 0.5f;
        } else if (!force_border_w && !shrink_to_fit && st.margin.left.is_auto() && border_w < containing_w) {
            bx = x + (containing_w - border_w - box->mar_r);
        }
        float by = y + box->mar_t;

        float content_w = std::max(0.0f, border_w - horiz_pb);
        float content_x = bx + st.border_left + box->pad_l;
        float content_y = by + st.border_top + box->pad_t;

        box->border_box = {bx, by, border_w, 0.0f};
        box->content_box = {content_x, content_y, content_w, 0.0f};

        float child_ch = -1.0f;
        if (has_definite_h(st.height, containing_h)) {
            float dh = len(st.height, std::max(0.0f, containing_h), st.font_size);
            child_ch = (st.box_sizing == BoxSizing::BorderBox) ? std::max(0.0f, dh - vert_pb) : dh;
        } else if (node->tag == "html") {
            child_ch = vh;
        }

        if (node->is_element() && node->tag == "svg") {
            float iw = 0, ih = 0;
            get_svg_intrinsic(node, iw, ih);
            bool def_h = has_definite_h(st.height, containing_h);
            float rw = content_w > 0 ? content_w : iw;
            float rh = def_h ? len(st.height, std::max(0.0f, containing_h), st.font_size) : (iw > 0 ? rw * (ih / iw) : ih);
            if (st.width.is_auto() && def_h && ih > 0) rw = rh * (iw / ih);
            box->content_box.w = rw;
            box->border_box.w = rw + horiz_pb;
            box->content_box.h = rh;
            if (rw >= 1.0f && rh >= 1.0f) {
                auto svg_img = std::make_shared<Image>();
                Color svg_col = st.svg_fill.transparent() ? st.color : st.svg_fill;
                if (rasterize_svg_node(node, static_cast<int>(std::round(rw)), static_cast<int>(std::round(rh)), svg_col, *svg_img))
                    box->image = std::move(svg_img);
            }
        } else if (node->is_element() && node->tag == "img") {
            bool def_h = has_definite_h(st.height, containing_h);
            if (auto img = find_img_for(node)) {
                box->image = std::move(img);
                float ih = static_cast<float>(box->image->height);
                float iw = static_cast<float>(box->image->width);
                if (def_h) ih = len(st.height, std::max(0.0f, containing_h), st.font_size);
                else if (st.aspect_ratio > 0.0f && content_w > 0.0f) ih = content_w / st.aspect_ratio;
                else if (iw > 0.0f && content_w > 0.0f) ih = content_w * (ih / iw);
                box->content_box.h = ih;
            } else {
                float ah = 0, aw = 0;
                if (def_h) ah = len(st.height, std::max(0.0f, containing_h), st.font_size);
                else if (st.aspect_ratio > 0.0f && content_w > 0.0f) ah = content_w / st.aspect_ratio;
                else if (node->has_attr("height") && parse_float(node->attr("height"), ah)) {
                    if (node->has_attr("width") && parse_float(node->attr("width"), aw) && aw > 0.0f && content_w > 0.0f)
                        ah = content_w * (ah / aw);
                }
                box->content_box.h = ah;
            }
        } else if (node->is_element() && (node->tag == "input" || node->tag == "textarea" || node->tag == "select")) {
            std::string_view type = node->attr("type");
            if (node->tag == "input" && (ascii_ieq(type, "radio") || ascii_ieq(type, "checkbox"))) {
                box->pad_t = box->pad_r = box->pad_b = box->pad_l = 0.0f;
                box->border_box.w = 14.0f;
                box->content_box.w = 12.0f;
                box->content_box.h = 12.0f;
                box->style.border_top = box->style.border_right = box->style.border_bottom = box->style.border_left = 1.0f;
                box->style.border_top_color = box->style.border_right_color = box->style.border_bottom_color = box->style.border_left_color = Color::rgb(100, 116, 139);
                box->style.border_radius = ascii_ieq(type, "radio") ? 7.0f : 3.0f;
                box->style.border_radius_pct = false;
                box->style.background = node->has_attr("checked") ? Color::rgb(37, 99, 235) : Color::white();
            } else {
                std::string val(node->attr("value"));
                if (val.empty()) val = std::string(node->attr("placeholder"));
                float lh = st.font_size * st.line_height;
                if (!val.empty()) {
                    InlineRun r;
                    r.node = node;
                    r.text = val;
                    r.rect = {content_x, content_y, content_w, lh};
                    r.color = node->has_attr("value") ? st.color : Color::rgb(148, 163, 184);
                    r.font_size = st.font_size;
                    r.font_family = st.font_family;
                    r.visible = st.visible;
                    box->inline_runs.push_back(std::move(r));
                }
                box->content_box.h = (node->tag == "textarea") ? (lh * 3.0f) : lh;
            }
        } else if (st.display == Display::Flex || st.display == Display::InlineFlex) {
            layout_flex(*box, content_x, content_y, content_w, child_ch);
        } else if (st.display == Display::Grid) {
            layout_grid(*box, content_x, content_y, content_w, child_ch);
        } else if (st.display == Display::Table) {
            layout_table(*box, content_x, content_y, content_w);
        } else {
            // Block Formatting Context with float: left/right, clear, and inline groups
            float cur_y = content_y;
            float protruding_float_y = content_y;
            std::vector<const Node*> raw_children;
            collect_flow_children(node, raw_children);

            std::vector<const Node*> inline_batch;
            std::vector<const Node*> out_of_flow;
            std::vector<FloatRect> floats;

            auto active_bounds = [&](float y_pos, float& left_x, float& right_x) {
                left_x = content_x;
                right_x = content_x + content_w;
                for (const auto& fl : floats) {
                    if (y_pos >= fl.y && y_pos < fl.y + fl.h) {
                        if (fl.side == FloatMode::Left) left_x = std::max(left_x, fl.x + fl.w);
                        else right_x = std::min(right_x, fl.x);
                    }
                }
            };

            auto clear_y = [&](ClearMode cm, float y_pos) -> float {
                if (cm == ClearMode::None) return y_pos;
                for (const auto& fl : floats) {
                    if (cm == ClearMode::Both ||
                        (cm == ClearMode::Left && fl.side == FloatMode::Left) ||
                        (cm == ClearMode::Right && fl.side == FloatMode::Right)) {
                        y_pos = std::max(y_pos, fl.y + fl.h);
                    }
                }
                y_pos = std::max(y_pos, protruding_float_y);
                return y_pos;
            };

            auto flush_inlines = [&]() {
                if (inline_batch.empty()) return;
                float lx = content_x, rx = content_x + content_w;
                active_bounds(cur_y, lx, rx);
                float avail = std::max(1.0f, rx - lx);
                cur_y += layout_inline_group(*box, inline_batch, lx, cur_y, avail);
                inline_batch.clear();
            };

            if (st.display == Display::ListItem && st.list_marker && st.float_mode == FloatMode::None) {
                InlineRun bullet;
                bullet.node = node;
                bullet.text = "\xE2\x80\xA2";
                bullet.rect = {content_x - 16.0f, cur_y, 12.0f, st.font_size * st.line_height};
                bullet.color = st.color;
                bullet.font_size = st.font_size;
                bullet.font_family = st.font_family;
                bullet.visible = st.visible;
                box->inline_runs.push_back(std::move(bullet));
            }

            for (const Node* ch : raw_children) {
                if (ch->is_element()) {
                    const auto& cst = style_of(ch);
                    if (cst.display == Display::None) continue;
                    if (is_out_of_flow(cst)) {
                        out_of_flow.push_back(ch);
                        continue;
                    }
                    if (cst.float_mode != FloatMode::None) {
                        flush_inlines();
                        float fy = clear_y(cst.clear_mode, cur_y);
                        auto fbox = layout_element(ch, content_w, -1.0f, 0.0f, 0.0f, cst.width.is_auto());
                        if (!fbox) continue;
                        float fw = fbox->border_box.w + fbox->mar_l + fbox->mar_r;
                        float fh = fbox->border_box.h + fbox->mar_t + fbox->mar_b;

                        // Find first vertical slot where float fits between existing floats
                        float lx = content_x, rx = content_x + content_w;
                        for (int guard = 0; guard < 16; ++guard) {
                            active_bounds(fy, lx, rx);
                            if (rx - lx >= fw - 0.5f || (lx == content_x && rx == content_x + content_w)) break;
                            float next_y = 1e9f;
                            for (const auto& fl : floats)
                                if (fl.y + fl.h > fy) next_y = std::min(next_y, fl.y + fl.h);
                            if (next_y >= 1e8f) break;
                            fy = next_y;
                        }
                        float fx = (cst.float_mode == FloatMode::Left) ? lx : std::max(lx, rx - fw);
                        offset_tree(*fbox, (fx + fbox->mar_l) - fbox->border_box.x, (fy + fbox->mar_t) - fbox->border_box.y);
                        floats.push_back({fx, fy, fw, fh, cst.float_mode});
                        box->children.push_back(std::move(fbox));
                        continue;
                    }
                    if (is_block_level(cst.display) || inline_has_block_descendant(ch)) {
                        flush_inlines();
                        cur_y = clear_y(cst.clear_mode, cur_y);
                        float lx = content_x, rx = content_x + content_w;
                        active_bounds(cur_y, lx, rx);
                        bool has_active_float = (lx > content_x || rx < content_x + content_w);
                        float bw_avail = (has_active_float && cst.overflow != Overflow::Visible) ? std::max(40.0f, rx - lx) : content_w;
                        float bx_start = (has_active_float && cst.overflow != Overflow::Visible) ? lx : content_x;
                        float child_fbot = cur_y;
                        auto cbox = layout_element_impl(ch, bw_avail, child_ch, bx_start, cur_y, false, false, &child_fbot);
                        if (cbox) {
                            cur_y += cbox->mar_t + cbox->border_box.h + cbox->mar_b;
                            protruding_float_y = std::max(protruding_float_y, child_fbot);
                            box->children.push_back(std::move(cbox));
                        }
                        continue;
                    }
                }
                inline_batch.push_back(ch);
            }
            flush_inlines();

            // Contain floats in BFC roots / clearfix containers, otherwise propagate float extent to parent
            float max_float_y = std::max(cur_y, protruding_float_y);
            for (const auto& fl : floats) max_float_y = std::max(max_float_y, fl.y + fl.h);
            bool establishes_bfc = st.has_clearfix || st.overflow != Overflow::Visible ||
                                   st.float_mode != FloatMode::None || st.display == Display::InlineBlock ||
                                   node->tag == "body" || node->tag == "html" || node->tag == "header" ||
                                   node->tag == "nav" || node->tag == "ul" || node->tag == "footer";
            if (establishes_bfc) {
                box->content_box.h = max_float_y - content_y;
                if (out_float_bottom) *out_float_bottom = std::max(*out_float_bottom, max_float_y + vert_pb);
            } else {
                box->content_box.h = cur_y - content_y;
                if (out_float_bottom) *out_float_bottom = std::max(*out_float_bottom, max_float_y);
            }
            if (st.aspect_ratio > 0.0f && content_w > 0.0f && !has_definite_h(st.height, containing_h)) {
                box->content_box.h = std::max(box->content_box.h, content_w / st.aspect_ratio);
            }
            layout_out_of_flow(*box, out_of_flow);
        }

        if (has_definite_h(st.height, containing_h)) {
            float h = len(st.height, std::max(0.0f, containing_h), st.font_size);
            box->content_box.h = (st.box_sizing == BoxSizing::BorderBox) ? std::max(0.0f, h - vert_pb) : h;
        }
        if (has_definite_h(st.min_height, containing_h)) {
            float mh = len(st.min_height, std::max(0.0f, containing_h), st.font_size);
            if (st.box_sizing == BoxSizing::BorderBox) mh = std::max(0.0f, mh - vert_pb);
            box->content_box.h = std::max(box->content_box.h, mh);
        }
        if (has_definite_h(st.max_height, containing_h)) {
            float mh = len(st.max_height, std::max(0.0f, containing_h), st.font_size);
            if (st.box_sizing == BoxSizing::BorderBox) mh = std::max(0.0f, mh - vert_pb);
            box->content_box.h = std::min(box->content_box.h, mh);
        }

        box->border_box.h = box->content_box.h + vert_pb;

        if (st.position == Position::Relative) {
            float dx = 0.0f, dy = 0.0f;
            if (!st.left.is_auto()) dx = len(st.left, containing_w, st.font_size);
            else if (!st.right.is_auto()) dx = -len(st.right, containing_w, st.font_size);
            if (!st.top.is_auto()) dy = len(st.top, vh, st.font_size);
            else if (!st.bottom.is_auto()) dy = -len(st.bottom, vh, st.font_size);
            offset_tree(*box, dx, dy);
        }
        // Apply CSS transform translate(x, y) relative to own border box size
        if (st.translate_x.value != 0.0f || st.translate_x.calc_pct != 0.0f ||
            st.translate_y.value != 0.0f || st.translate_y.calc_pct != 0.0f) {
            float tx = len(st.translate_x, box->border_box.w, st.font_size);
            float ty = len(st.translate_y, box->border_box.h, st.font_size);
            offset_tree(*box, tx, ty);
        }

        return box;
    }

    float forced_width_clamp(float w, const ComputedStyle& st, float ref) const {
        if (!st.min_width.is_auto()) w = std::max(w, len(st.min_width, ref, st.font_size));
        if (!st.max_width.is_auto()) w = std::min(w, len(st.max_width, ref, st.font_size));
        return w;
    }
};

} // namespace

const Node* LayoutBox::hit_test(float px, float py) const {
    for (size_t i = children.size(); i-- > 0;) {
        if (const Node* hit = children[i]->hit_test(px, py)) return hit;
    }
    for (size_t i = inline_runs.size(); i-- > 0;) {
        if (inline_runs[i].rect.contains(px, py)) return inline_runs[i].node;
    }
    if (border_box.contains(px, py)) return node;
    return nullptr;
}

std::unique_ptr<LayoutBox> compute_layout(const Document& doc,
                                          const StyleMap& styles,
                                          FontEngine& fonts,
                                          const ImageCache& images,
                                          float viewport_w,
                                          float viewport_h) {
    LayoutCtx ctx{styles, fonts, images, viewport_w, viewport_h, 16.0f};
    Node* root_elem = doc.document_element();
    if (!root_elem) return nullptr;
    ctx.root_font = ctx.style_of(root_elem).font_size;
    auto root_box = ctx.layout_element(root_elem, viewport_w, viewport_h, 0.0f, 0.0f, false);
    if (root_box && root_box->border_box.h < viewport_h) {
        root_box->border_box.h = viewport_h;
        root_box->content_box.h = std::max(root_box->content_box.h, viewport_h);
    }
    return root_box;
}

} // namespace brwsr
