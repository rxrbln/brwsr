// CSS Layout engine implementation (Block, Inline, Flexbox, Grid, Table, Positioning)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "layout/layout.h"
#include "core/str.h"

#include <algorithm>
#include <cmath>

namespace brwsr {

namespace {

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
        box.pad_t = len(st.padding.top, containing_w, st.font_size);
        box.pad_r = len(st.padding.right, containing_w, st.font_size);
        box.pad_b = len(st.padding.bottom, containing_w, st.font_size);
        box.pad_l = len(st.padding.left, containing_w, st.font_size);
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
            InlinePiece p;
            p.node = node->parent ? node->parent : node;
            p.style = &style_of(p.node);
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

        if (st.display == Display::InlineBlock || st.display == Display::InlineFlex || node->tag == "img" ||
            node->tag == "button" || node->tag == "input") {
            auto ib = layout_element(node, avail_w, 0.0f, 0.0f, true);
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

        // Inline element with background/padding wraps its text pieces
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

            // Split into lines on '\n' if preserved, and into words if wrapping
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
                    if (piece.text[i] == ' ') {
                        seg_end = i + 1;
                    } else {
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

                // Coalesce adjacent text runs on the same line with identical style
                if (!lines.back().empty() && !lines.back().back().is_box) {
                    auto& prev = lines.back().back();
                    if (prev.run.node == piece.node && prev.run.color == st.color &&
                        prev.run.font_size == st.font_size && prev.run.font_weight == st.font_weight &&
                        prev.run.font_family == st.font_family && prev.run.background == st.background &&
                        piece.pad_x == 0.0f) {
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
                cur_x += full_w;
                lines.back().push_back(std::move(it));
            }
        }

        // Remove trailing empty line if nothing followed a break unless explicit <br>
        if (lines.size() > 1 && lines.back().empty()) lines.pop_back();

        float y = start_y;
        const TextAlign align = parent.style.text_align;
        for (auto& line : lines) {
            if (line.empty()) {
                y += parent.style.font_size * parent.style.line_height;
                continue;
            }
            // Trim trailing single space on wrapped lines
            if (!line.back().is_box && line.back().run.text == " ") line.pop_back();
            float line_w = 0.0f, line_h = 0.0f;
            for (const auto& it : line) {
                line_w += it.w;
                line_h = std::max(line_h, it.h);
            }
            float x = start_x;
            if (align == TextAlign::Center && line_w < avail_w) x += (avail_w - line_w) * 0.5f;
            else if (align == TextAlign::Right && line_w < avail_w) x += (avail_w - line_w);

            for (auto& it : line) {
                if (it.is_box && it.box) {
                    float bx = x + it.box->mar_l;
                    float by = y + (line_h - it.h) * 0.5f + it.box->mar_t;
                    offset_tree(*it.box, bx - it.box->border_box.x, by - it.box->border_box.y);
                    parent.children.push_back(std::move(it.box));
                } else {
                    it.run.rect.x = x;
                    it.run.rect.y = y + (line_h - it.h) * 0.5f;
                    parent.inline_runs.push_back(std::move(it.run));
                }
                x += it.w;
            }
            y += line_h;
        }
        return y - start_y;
    }

    float compute_intrinsic_width(const Node* node, float max_w) {
        if (!node) return 0.0f;
        const auto& st = style_of(node);
        if (st.display == Display::None) return 0.0f;
        if (!st.width.is_auto()) {
            float w = len(st.width, max_w, st.font_size);
            if (st.box_sizing == BoxSizing::ContentBox)
                w += len(st.padding.left, max_w, st.font_size) + len(st.padding.right, max_w, st.font_size) + st.border_left + st.border_right;
            return w;
        }
        if (node->is_element() && node->tag == "img") {
            auto it = images.find(std::string(node->attr("src")));
            if (it != images.end() && it->second && it->second->valid())
                return static_cast<float>(it->second->width);
            return 120.0f;
        }
        if (node->is_element() && node->tag == "input") {
            float mw = len(st.min_width, max_w, st.font_size);
            return std::max(mw, 160.0f);
        }
        std::string txt = collapse_whitespace(node->text_content());
        float tw = fonts.measure_text(trim_view(txt), st.font_family, st.font_size, st.font_weight, st.font_italic);
        float pad = len(st.padding.left, max_w, st.font_size) + len(st.padding.right, max_w, st.font_size) + st.border_left + st.border_right;
        return std::min(max_w, tw + pad + 2.0f);
    }

    void layout_flex(LayoutBox& box, float content_x, float content_y, float content_w) {
        const auto& st = box.style;
        const bool is_row = (st.flex_dir == FlexDir::Row || st.flex_dir == FlexDir::RowReverse);
        const bool reversed = (st.flex_dir == FlexDir::RowReverse || st.flex_dir == FlexDir::ColumnReverse);

        std::vector<const Node*> items;
        for (const auto& ch : box.node->children) {
            if (!ch->is_element()) continue;
            const auto& cst = style_of(ch.get());
            if (cst.display == Display::None || is_out_of_flow(cst)) continue;
            items.push_back(ch.get());
        }
        if (items.empty()) { box.content_box.h = 0.0f; return; }
        if (reversed) std::reverse(items.begin(), items.end());

        if (!is_row) {
            float cur_y = content_y;
            for (size_t i = 0; i < items.size(); ++i) {
                auto ch = layout_element(items[i], content_w, content_x, cur_y, false);
                if (!ch) continue;
                cur_y += ch->mar_t + ch->border_box.h + ch->mar_b;
                if (i + 1 < items.size()) cur_y += st.row_gap;
                box.children.push_back(std::move(ch));
            }
            box.content_box.h = cur_y - content_y;
            return;
        }

        // Row flex layout (with flex-grow, flex-wrap, justify-content, align-items, gap)
        struct FlexItem {
            const Node* node;
            float basis = 0;
            float grow = 0;
            float mar_l = 0, mar_r = 0;
            std::unique_ptr<LayoutBox> laid;
        };
        std::vector<std::vector<FlexItem>> lines(1);
        float line_used = 0.0f;
        for (const Node* n : items) {
            const auto& cst = style_of(n);
            FlexItem fi;
            fi.node = n;
            fi.grow = cst.flex_grow;
            fi.mar_l = cst.margin.left.is_auto() ? 0.0f : len(cst.margin.left, content_w, cst.font_size);
            fi.mar_r = cst.margin.right.is_auto() ? 0.0f : len(cst.margin.right, content_w, cst.font_size);
            if (!cst.flex_basis.is_auto()) {
                fi.basis = len(cst.flex_basis, content_w, cst.font_size);
            } else if (!cst.width.is_auto()) {
                fi.basis = len(cst.width, content_w, cst.font_size);
                if (cst.box_sizing == BoxSizing::ContentBox)
                    fi.basis += len(cst.padding.left, content_w, cst.font_size) + len(cst.padding.right, content_w, cst.font_size) + cst.border_left + cst.border_right;
            } else {
                fi.basis = compute_intrinsic_width(n, content_w);
            }
            float needed = fi.basis + fi.mar_l + fi.mar_r + (lines.back().empty() ? 0.0f : st.col_gap);
            if (st.flex_wrap == FlexWrap::Wrap && !lines.back().empty() && line_used + needed > content_w) {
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
            float base_sum = total_gap;
            float grow_sum = 0.0f;
            for (const auto& fi : line) {
                base_sum += fi.basis + fi.mar_l + fi.mar_r;
                grow_sum += fi.grow;
            }
            float free_space = content_w - base_sum;

            float max_h = 0.0f;
            for (auto& fi : line) {
                float target_w = fi.basis;
                if (free_space > 0.0f && grow_sum > 0.0f) {
                    target_w += free_space * (fi.grow / grow_sum);
                } else if (free_space < 0.0f && base_sum > total_gap) {
                    float scale = std::max(0.0f, (content_w - total_gap) / (base_sum - total_gap));
                    target_w *= scale;
                }
                fi.laid = layout_element_fixed_w(fi.node, std::max(0.0f, target_w), 0.0f, 0.0f);
                if (fi.laid) max_h = std::max(max_h, fi.laid->border_box.h + fi.laid->mar_t + fi.laid->mar_b);
            }

            float used_w = total_gap;
            for (const auto& fi : line)
                if (fi.laid) used_w += fi.laid->border_box.w + fi.mar_l + fi.mar_r;
            float rem = std::max(0.0f, content_w - used_w);

            float x = content_x;
            float extra_gap = 0.0f;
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

            for (size_t i = 0; i < line.size(); ++i) {
                auto& fi = line[i];
                if (!fi.laid) continue;
                float item_h = fi.laid->border_box.h + fi.laid->mar_t + fi.laid->mar_b;
                float iy = cur_y + fi.laid->mar_t;
                if (st.align_items == AlignItems::Center) iy = cur_y + (max_h - item_h) * 0.5f + fi.laid->mar_t;
                else if (st.align_items == AlignItems::FlexEnd) iy = cur_y + (max_h - item_h) + fi.laid->mar_t;
                else if (st.align_items == AlignItems::Stretch && fi.laid->style.height.is_auto()) {
                    float dh = max_h - item_h;
                    if (dh > 0.0f) {
                        fi.laid->border_box.h += dh;
                        fi.laid->content_box.h += dh;
                    }
                }
                float ix = x + fi.mar_l;
                offset_tree(*fi.laid, ix - fi.laid->border_box.x, iy - fi.laid->border_box.y);
                x += fi.mar_l + fi.laid->border_box.w + fi.mar_r;
                if (i + 1 < line.size()) x += st.col_gap + extra_gap;
                box.children.push_back(std::move(fi.laid));
            }
            cur_y += max_h;
            if (li + 1 < lines.size()) cur_y += st.row_gap;
        }
        box.content_box.h = cur_y - content_y;
    }

    void layout_grid(LayoutBox& box, float content_x, float content_y, float content_w) {
        const auto& st = box.style;
        std::vector<const Node*> items;
        for (const auto& ch : box.node->children) {
            if (!ch->is_element()) continue;
            const auto& cst = style_of(ch.get());
            if (cst.display == Display::None || is_out_of_flow(cst)) continue;
            items.push_back(ch.get());
        }
        if (items.empty()) { box.content_box.h = 0.0f; return; }

        size_t ncols = st.grid_cols.empty() ? 1 : st.grid_cols.size();
        float total_cgap = (ncols > 1) ? st.col_gap * static_cast<float>(ncols - 1) : 0.0f;
        std::vector<float> col_w(ncols, 0.0f);
        float fixed_sum = 0.0f, fr_sum = 0.0f;
        for (size_t c = 0; c < ncols; ++c) {
            if (st.grid_cols.empty() || st.grid_cols[c].is_auto()) {
                fr_sum += 1.0f;
            } else if (st.grid_cols[c].unit == Length::Unit::Fr) {
                fr_sum += std::max(0.01f, st.grid_cols[c].value);
            } else {
                col_w[c] = len(st.grid_cols[c], content_w, st.font_size);
                fixed_sum += col_w[c];
            }
        }
        float rem = std::max(0.0f, content_w - total_cgap - fixed_sum);
        for (size_t c = 0; c < ncols; ++c) {
            if (st.grid_cols.empty() || st.grid_cols[c].is_auto())
                col_w[c] = (fr_sum > 0.0f) ? rem * (1.0f / fr_sum) : 0.0f;
            else if (st.grid_cols[c].unit == Length::Unit::Fr)
                col_w[c] = (fr_sum > 0.0f) ? rem * (std::max(0.01f, st.grid_cols[c].value) / fr_sum) : 0.0f;
        }

        size_t nrows = (items.size() + ncols - 1) / ncols;
        float cur_y = content_y;
        for (size_t r = 0; r < nrows; ++r) {
            std::vector<std::unique_ptr<LayoutBox>> row_boxes;
            float row_h = 0.0f;
            for (size_t c = 0; c < ncols; ++c) {
                size_t idx = r * ncols + c;
                if (idx >= items.size()) break;
                auto ch = layout_element_fixed_w(items[idx], col_w[c], 0.0f, 0.0f);
                if (ch) row_h = std::max(row_h, ch->border_box.h + ch->mar_t + ch->mar_b);
                row_boxes.push_back(std::move(ch));
            }
            if (r < st.grid_rows.size() && !st.grid_rows[r].is_auto() && st.grid_rows[r].unit != Length::Unit::Fr)
                row_h = std::max(row_h, len(st.grid_rows[r], vh, st.font_size));

            float cur_x = content_x;
            for (size_t c = 0; c < row_boxes.size(); ++c) {
                if (row_boxes[c]) {
                    auto& ch = *row_boxes[c];
                    if (ch.style.height.is_auto()) {
                        float dh = row_h - (ch.border_box.h + ch.mar_t + ch.mar_b);
                        if (dh > 0.0f) { ch.border_box.h += dh; ch.content_box.h += dh; }
                    }
                    offset_tree(ch, (cur_x + ch.mar_l) - ch.border_box.x, (cur_y + ch.mar_t) - ch.border_box.y);
                    box.children.push_back(std::move(row_boxes[c]));
                }
                cur_x += col_w[c] + st.col_gap;
            }
            cur_y += row_h;
            if (r + 1 < nrows) cur_y += st.row_gap;
        }
        box.content_box.h = cur_y - content_y;
    }

    void layout_table(LayoutBox& box, float content_x, float content_y, float content_w) {
        // Collect all <tr> rows (directly or inside <thead>/<tbody>/<tfoot>)
        std::vector<const Node*> rows;
        std::function<void(const Node*)> find_rows = [&](const Node* n) {
            for (const auto& ch : n->children) {
                if (!ch->is_element()) continue;
                if (ch->tag == "tr" || style_of(ch.get()).display == Display::TableRow) rows.push_back(ch.get());
                else if (ch->tag == "thead" || ch->tag == "tbody" || ch->tag == "tfoot") find_rows(ch.get());
            }
        };
        find_rows(box.node);
        if (rows.empty()) { box.content_box.h = 0.0f; return; }

        size_t max_cols = 1;
        for (const Node* r : rows) {
            size_t c = 0;
            for (const auto& ch : r->children)
                if (ch->is_element() && (ch->tag == "td" || ch->tag == "th" || style_of(ch.get()).display == Display::TableCell)) ++c;
            max_cols = std::max(max_cols, c);
        }
        float col_w = content_w / static_cast<float>(max_cols);
        float cur_y = content_y;
        for (const Node* r : rows) {
            std::vector<std::unique_ptr<LayoutBox>> cells;
            float row_h = 0.0f;
            for (const auto& ch : r->children) {
                if (!ch->is_element()) continue;
                if (ch->tag != "td" && ch->tag != "th" && style_of(ch.get()).display != Display::TableCell) continue;
                auto cell = layout_element_fixed_w(ch.get(), col_w, 0.0f, 0.0f);
                if (cell) row_h = std::max(row_h, cell->border_box.h);
                cells.push_back(std::move(cell));
            }
            float cur_x = content_x;
            for (auto& cell : cells) {
                if (cell) {
                    float dh = row_h - cell->border_box.h;
                    if (dh > 0.0f) { cell->border_box.h += dh; cell->content_box.h += dh; }
                    offset_tree(*cell, cur_x - cell->border_box.x, cur_y - cell->border_box.y);
                    box.children.push_back(std::move(cell));
                }
                cur_x += col_w;
            }
            cur_y += row_h;
        }
        box.content_box.h = cur_y - content_y;
    }

    std::unique_ptr<LayoutBox> layout_element_fixed_w(const Node* node, float forced_border_w, float x, float y) {
        return layout_element_impl(node, forced_border_w, x, y, false, true);
    }

    std::unique_ptr<LayoutBox> layout_element(const Node* node, float containing_w, float x, float y, bool shrink_to_fit) {
        return layout_element_impl(node, containing_w, x, y, shrink_to_fit, false);
    }

    std::unique_ptr<LayoutBox> layout_element_impl(const Node* node, float containing_w, float x, float y,
                                                   bool shrink_to_fit, bool force_border_w) {
        if (!node) return nullptr;
        const auto& st = style_of(node);
        if (st.display == Display::None) return nullptr;

        auto box = std::make_unique<LayoutBox>();
        box->node = node;
        box->style = st;
        resolve_edges(*box, containing_w);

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

        // Horizontal margin: auto centering for block elements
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

        // Replaced / form elements
        if (node->is_element() && node->tag == "img") {
            auto it = images.find(std::string(node->attr("src")));
            if (it != images.end() && it->second && it->second->valid()) {
                box->image = it->second;
                float ih = static_cast<float>(box->image->height);
                float iw = static_cast<float>(box->image->width);
                if (!st.height.is_auto()) ih = len(st.height, vh, st.font_size);
                else if (iw > 0.0f) ih = content_w * (ih / iw);
                box->content_box.h = ih;
            } else {
                box->content_box.h = !st.height.is_auto() ? len(st.height, vh, st.font_size) : 48.0f;
            }
        } else if (node->is_element() && node->tag == "input") {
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
                box->inline_runs.push_back(std::move(r));
            }
            box->content_box.h = lh;
        } else if (st.display == Display::Flex || st.display == Display::InlineFlex) {
            layout_flex(*box, content_x, content_y, content_w);
        } else if (st.display == Display::Grid) {
            layout_grid(*box, content_x, content_y, content_w);
        } else if (st.display == Display::Table) {
            layout_table(*box, content_x, content_y, content_w);
        } else {
            // Standard Block Formatting Context with inline groups & out-of-flow deferred
            float cur_y = content_y;
            std::vector<const Node*> inline_batch;
            std::vector<const Node*> out_of_flow;

            auto flush_inlines = [&]() {
                if (inline_batch.empty()) return;
                cur_y += layout_inline_group(*box, inline_batch, content_x, cur_y, content_w);
                inline_batch.clear();
            };

            if (st.display == Display::ListItem) {
                InlineRun bullet;
                bullet.node = node;
                bullet.text = "\xE2\x80\xA2"; // U+2022 bullet
                bullet.rect = {content_x - 16.0f, cur_y, 12.0f, st.font_size * st.line_height};
                bullet.color = st.color;
                bullet.font_size = st.font_size;
                bullet.font_family = st.font_family;
                box->inline_runs.push_back(std::move(bullet));
            }

            for (const auto& ch : node->children) {
                if (ch->type == NodeType::Comment) continue;
                const auto& cst = style_of(ch.get());
                if (cst.display == Display::None) continue;
                if (ch->is_element() && is_out_of_flow(cst)) {
                    out_of_flow.push_back(ch.get());
                    continue;
                }
                if (ch->is_element() && is_block_level(cst.display)) {
                    flush_inlines();
                    auto cbox = layout_element(ch.get(), content_w, content_x, cur_y, false);
                    if (cbox) {
                        cur_y += cbox->mar_t + cbox->border_box.h + cbox->mar_b;
                        box->children.push_back(std::move(cbox));
                    }
                } else {
                    inline_batch.push_back(ch.get());
                }
            }
            flush_inlines();
            box->content_box.h = cur_y - content_y;

            // Layout positioned (absolute/fixed) children relative to this box or viewport
            for (const Node* oof : out_of_flow) {
                const auto& ost = style_of(oof);
                const bool is_fixed = (ost.position == Position::Fixed);
                float ref_x = is_fixed ? 0.0f : bx;
                float ref_y = is_fixed ? 0.0f : by;
                float ref_w = is_fixed ? vw : border_w;
                float ref_h = is_fixed ? vh : std::max(box->content_box.h + vert_pb, 1.0f);
                auto ob = layout_element(oof, ref_w, ref_x, ref_y, ost.width.is_auto());
                if (!ob) continue;
                float nx = ob->border_box.x, ny = ob->border_box.y;
                if (!ost.left.is_auto()) nx = ref_x + len(ost.left, ref_w, ost.font_size);
                else if (!ost.right.is_auto()) nx = ref_x + ref_w - len(ost.right, ref_w, ost.font_size) - ob->border_box.w;
                if (!ost.top.is_auto()) ny = ref_y + len(ost.top, ref_h, ost.font_size);
                else if (!ost.bottom.is_auto()) ny = ref_y + ref_h - len(ost.bottom, ref_h, ost.font_size) - ob->border_box.h;
                offset_tree(*ob, nx - ob->border_box.x, ny - ob->border_box.y);
                box->children.push_back(std::move(ob));
            }
        }

        // Apply explicit height / min-height / max-height
        if (!st.height.is_auto()) {
            float h = len(st.height, vh, st.font_size);
            box->content_box.h = (st.box_sizing == BoxSizing::BorderBox) ? std::max(0.0f, h - vert_pb) : h;
        }
        if (!st.min_height.is_auto()) {
            float mh = len(st.min_height, vh, st.font_size);
            if (st.box_sizing == BoxSizing::BorderBox) mh = std::max(0.0f, mh - vert_pb);
            box->content_box.h = std::max(box->content_box.h, mh);
        }
        if (!st.max_height.is_auto()) {
            float mh = len(st.max_height, vh, st.font_size);
            if (st.box_sizing == BoxSizing::BorderBox) mh = std::max(0.0f, mh - vert_pb);
            box->content_box.h = std::min(box->content_box.h, mh);
        }

        box->border_box.h = box->content_box.h + vert_pb;

        // Apply relative positioning visual offset
        if (st.position == Position::Relative) {
            float dx = 0.0f, dy = 0.0f;
            if (!st.left.is_auto()) dx = len(st.left, containing_w, st.font_size);
            else if (!st.right.is_auto()) dx = -len(st.right, containing_w, st.font_size);
            if (!st.top.is_auto()) dy = len(st.top, vh, st.font_size);
            else if (!st.bottom.is_auto()) dy = -len(st.bottom, vh, st.font_size);
            offset_tree(*box, dx, dy);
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
    // Check children in reverse paint order (topmost first)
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
    auto root_box = ctx.layout_element(root_elem, viewport_w, 0.0f, 0.0f, false);
    if (root_box && root_box->border_box.h < viewport_h) {
        root_box->border_box.h = viewport_h;
        root_box->content_box.h = std::max(root_box->content_box.h, viewport_h);
    }
    return root_box;
}

} // namespace brwsr
