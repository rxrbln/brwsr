// CSS Layout engine implementation (Block, Inline, Floats, Flexbox, Grid, Table, SVG, Positioning)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "layout/layout.h"
#include "abi/utf8.h"
#include "core/str.h"
#include "gfx/svg.h"

#include <algorithm>
#include <cmath>

namespace brwsr {

namespace {

// Collapse spaces/tabs to single space while preserving explicit '\n' newlines (for white-space: pre-line)
std::string collapse_spaces_keep_newlines(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    bool in_sp = false;
    for (char c : s) {
        if (c == '\r') continue;
        if (c == '\n') {
            if (!out.empty() && out.back() == ' ') out.pop_back();
            out.push_back('\n');
            in_sp = true; // trim leading spaces after newline
        } else if (c == ' ' || c == '\t' || c == '\f') {
            if (!in_sp) { out.push_back(' '); in_sp = true; }
        } else {
            out.push_back(c);
            in_sp = false;
        }
    }
    return out;
}

bool is_rtl_codepoint(uint32_t cp) {
    return (cp >= 0x0590u && cp <= 0x08FFu) ||
           (cp >= 0xFB50u && cp <= 0xFDFFu) ||
           (cp >= 0xFE70u && cp <= 0xFEFFu);
}

// Basic UAX #9 BiDi visual reordering for RTL scripts (Hebrew/Arabic)
std::string reorder_rtl_text(std::string_view s) {
    std::vector<uint32_t> cps;
    bool has_rtl = false;
    utf8::decode(s.data(), s.size(), [&](uint32_t cp) {
        if (cp == utf8::kInvalid) cp = utf8::kReplacement;
        if (is_rtl_codepoint(cp)) has_rtl = true;
        cps.push_back(cp);
    });
    if (!has_rtl || cps.size() <= 1) return std::string(s);

    // Reverse overall sequence, then restore contiguous LTR/digit sub-runs to logical order
    std::reverse(cps.begin(), cps.end());
    size_t i = 0, n = cps.size();
    while (i < n) {
        auto is_ltr_alnum = [](uint32_t c) {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        };
        if (is_ltr_alnum(cps[i])) {
            size_t j = i + 1;
            while (j < n && (is_ltr_alnum(cps[j]) || cps[j] == '.' || cps[j] == '-' || cps[j] == '_')) ++j;
            std::reverse(cps.begin() + static_cast<ptrdiff_t>(i), cps.begin() + static_cast<ptrdiff_t>(j));
            i = j;
        } else {
            ++i;
        }
    }
    std::string out;
    out.reserve(s.size());
    for (uint32_t cp : cps) append_utf8(out, cp);
    return out;
}

size_t utf8_codepoint_count(std::string_view s) {
    size_t cnt = 0;
    for (unsigned char c : s) if ((c & 0xC0u) != 0x80u) ++cnt;
    return cnt;
}

void pop_last_utf8_codepoint(std::string& s) {
    while (!s.empty() && (static_cast<unsigned char>(s.back()) & 0xC0u) == 0x80u) s.pop_back();
    if (!s.empty()) s.pop_back();
}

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
    Rect              cur_abs_cb{0.0f, 0.0f, 1280.0f, 800.0f};
    std::unordered_map<const Node*, uint32_t> dom_order;

    uint32_t order_of(const Node* n) const {
        auto it = dom_order.find(n);
        return (it != dom_order.end()) ? it->second : 0u;
    }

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

    static bool has_renderable_shadow(const Node* n) {
        if (!n || !n->shadow_root) return false;
        for (const auto& ch : n->shadow_root->children) {
            if (ch->is_element() && ch->tag != "style" && ch->tag != "script" && ch->tag != "template")
                return true;
            if (ch->is_text() && !trim_view(ch->text).empty()) return true;
        }
        return false;
    }

    static const Node* enclosing_shadow_host(const Node* n) {
        for (const Node* p = n; p; p = p->parent)
            if (p->shadow_host) return p->shadow_host;
        return nullptr;
    }

    void expand_slot(const Node* slot_node, std::vector<const Node*>& out, int depth = 0) const {
        if (!slot_node || depth > 8) return;
        const Node* host = enclosing_shadow_host(slot_node);
        if (!host) {
            collect_flow_children(slot_node, out);
            return;
        }
        std::string_view sname = slot_node->attr("name");
        bool matched_any = false;
        for (const auto& lc : host->children) {
            if (lc->type == NodeType::Comment) continue;
            if (lc->is_element()) {
                if (lc->attr("slot") != sname) continue;
                matched_any = true;
                if (lc->tag == "slot") {
                    expand_slot(lc.get(), out, depth + 1);
                    continue;
                }
                const auto& lst = style_of(lc.get());
                if (lst.display == Display::None) continue;
                if (lst.display == Display::Contents) {
                    collect_flow_children(lc.get(), out);
                    continue;
                }
                out.push_back(lc.get());
            } else if (lc->is_text() && sname.empty()) {
                if (!trim_view(lc->text).empty()) matched_any = true;
                out.push_back(lc.get());
            }
        }
        if (!matched_any) collect_flow_children(slot_node, out);
    }

    // Collect children flattening `display: contents` wrappers and Shadow DOM `<slot>` distribution
    void collect_flow_children(const Node* parent, std::vector<const Node*>& out) const {
        const auto& children = has_renderable_shadow(parent) ? parent->shadow_root->children : parent->children;
        for (const auto& ch : children) {
            if (ch->type == NodeType::Comment) continue;
            if (ch->is_element() && ch->tag == "slot") {
                expand_slot(ch.get(), out, 0);
                continue;
            }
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
        if (node->tag == "canvas" || node->tag == "iframe") {
            if (node->media_image && node->media_image->valid()) return node->media_image;
            return nullptr;
        }
        if (node->tag == "video") {
            if (node->media_image && node->media_image->valid()) return node->media_image;
            if (auto p = try_key(node->attr("poster"))) return p;
            return nullptr;
        }
        if (auto p = try_key(node->attr("data-resolved-src"))) return p;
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
        std::vector<const Node*> chs;
        collect_flow_children(node, chs);
        for (const Node* ch : chs) {
            if (!ch->is_element()) continue;
            const auto& cst = style_of(ch);
            if (cst.display == Display::None) continue;
            if (is_block_level(cst.display) || is_out_of_flow(cst) || cst.float_mode != FloatMode::None)
                return true;
            if (cst.display == Display::Contents || cst.display == Display::Inline) {
                if (inline_has_block_descendant(ch, depth + 1)) return true;
            }
        }
        return false;
    }

    void get_svg_intrinsic(const Node* svg, float& out_w, float& out_h, bool* out_ratio_only = nullptr) const {
        out_w = 0; out_h = 0;
        if (out_ratio_only) *out_ratio_only = false;
        bool has_w = svg->has_attr("width") && parse_float(svg->attr("width"), out_w) && out_w > 0;
        bool has_h = svg->has_attr("height") && parse_float(svg->attr("height"), out_h) && out_h > 0;
        if (!has_w) out_w = 0;
        if (!has_h) out_h = 0;
        std::string_view vb = svg->has_attr("viewbox") ? svg->attr("viewbox") : std::string_view{};
        if (vb.empty()) {
            for (const auto& ch : svg->children) {
                if (ch->is_element() && ch->tag == "g" && ch->has_attr("viewbox")) {
                    vb = ch->attr("viewbox");
                    break;
                }
            }
        }
        if ((out_w <= 0 || out_h <= 0) && !vb.empty()) {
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
                if (out_w <= 0 && out_h <= 0) {
                    out_w = vals[2]; out_h = vals[3];
                    if (out_ratio_only) *out_ratio_only = true;
                }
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

    void collect_inline_pieces(const Node* node, std::vector<InlinePiece>& out, float avail_w, float containing_h) {
        if (!node) return;
        const auto& st = style_of(node);
        if (st.display == Display::None) return;

        if (node->is_text()) {
            const Node* pnode = node->parent ? node->parent : node;
            const auto& pst = style_of(pnode);
            std::string txt;
            if (pst.white_space == WhiteSpace::Pre || pst.white_space == WhiteSpace::PreWrap)
                txt = node->text;
            else if (pst.white_space == WhiteSpace::PreLine)
                txt = collapse_spaces_keep_newlines(node->text);
            else
                txt = collapse_whitespace(node->text);
            if (txt.empty()) return;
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
            st.display == Display::InlineGrid ||
            node->tag == "img" || node->tag == "svg" || node->tag == "video" ||
            node->tag == "button" || node->tag == "input" || node->tag == "select" || node->tag == "textarea") {
            auto ib = layout_element(node, avail_w, containing_h, 0.0f, 0.0f, true);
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
        std::vector<const Node*> chs;
        collect_flow_children(node, chs);
        for (const Node* ch : chs)
            collect_inline_pieces(ch, out, avail_w, containing_h);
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

    float measure_text_spaced(std::string_view text, const ComputedStyle& st) const {
        float w = fonts.measure_text(text, st.font_family, st.font_size, st.font_weight, st.font_italic);
        if (st.letter_spacing != 0.0f) {
            size_t ncp = utf8_codepoint_count(text);
            if (ncp > 1) w = std::max(0.0f, w + st.letter_spacing * static_cast<float>(ncp - 1));
        }
        return w;
    }

    float layout_inline_group(LayoutBox& parent, const std::vector<const Node*>& nodes,
                              float start_x, float start_y, float avail_w, float containing_h = -1.0f) {
        std::vector<InlinePiece> pieces;
        for (const Node* n : nodes) collect_inline_pieces(n, pieces, avail_w, containing_h);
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
            VerticalAlign valign = VerticalAlign::Baseline;
            float w = 0, h = 0;
        };
        std::vector<std::vector<LineItem>> lines(1);
        float cur_x = 0.0f;
        const float max_w = std::max(1.0f, avail_w);

        auto flush_line = [&]() {
            if (!lines.back().empty()) lines.emplace_back();
            cur_x = 0.0f;
        };

        auto emit_text_chunk = [&](const InlinePiece& piece, const ComputedStyle& st, std::string word, float tw, float lh) {
            float full_w = tw + piece.pad_x * 2.0f;
            float full_h = lh + piece.pad_y * 2.0f;
            if (!lines.back().empty() && !lines.back().back().is_box) {
                auto& prev = lines.back().back();
                if (prev.run.node == piece.node && prev.run.color == st.color &&
                    prev.run.font_size == st.font_size && prev.run.font_weight == st.font_weight &&
                    prev.run.font_family == st.font_family && prev.run.background == st.background &&
                    prev.run.letter_spacing == st.letter_spacing && prev.valign == st.vertical_align &&
                    prev.run.visible == st.visible && piece.pad_x == 0.0f) {
                    float extra_ls = (st.letter_spacing != 0.0f && !prev.run.text.empty() && !word.empty()) ? st.letter_spacing : 0.0f;
                    prev.run.text += word;
                    prev.w += tw + extra_ls;
                    prev.run.rect.w += tw + extra_ls;
                    cur_x += tw + extra_ls;
                    return;
                }
            }
            LineItem it;
            it.is_box = false;
            it.valign = st.vertical_align;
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
            it.run.letter_spacing = st.letter_spacing;
            it.run.underline = st.underline;
            it.run.line_through = st.line_through;
            it.run.visible = st.visible;
            cur_x += full_w;
            lines.back().push_back(std::move(it));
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
                it.valign = piece.style ? piece.style->vertical_align : VerticalAlign::Baseline;
                it.w = bw;
                it.h = bh;
                it.box = std::move(piece.box);
                cur_x += bw;
                lines.back().push_back(std::move(it));
                continue;
            }

            const ComputedStyle& st = *piece.style;
            const float lh = st.font_size * st.line_height;
            const bool preserve_nl = (st.white_space == WhiteSpace::Pre || st.white_space == WhiteSpace::PreWrap || st.white_space == WhiteSpace::PreLine);
            const bool preserve_sp = (st.white_space == WhiteSpace::Pre || st.white_space == WhiteSpace::PreWrap);
            const bool allow_wrap = (st.white_space != WhiteSpace::NoWrap && st.white_space != WhiteSpace::Pre);

            size_t i = 0, n = piece.text.size();
            while (i < n) {
                if (preserve_nl && piece.text[i] == '\n') {
                    lines.emplace_back();
                    cur_x = 0.0f;
                    ++i;
                    continue;
                }
                if (cur_x == 0.0f && !preserve_sp && piece.text[i] == ' ') {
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

                float tw = measure_text_spaced(word, st);
                float full_w = tw + piece.pad_x * 2.0f;

                if (allow_wrap && cur_x > 0.0f && cur_x + full_w > max_w) {
                    if (st.word_break == WordBreak::BreakAll && word != " ") {
                        // Break right at cur_x across UTF-8 codepoint boundaries
                    } else {
                        flush_line();
                        if (word == " ") continue;
                    }
                }

                // CSS Text L3: word-break: break-all or overflow-wrap/word-break: break-word
                if (allow_wrap && word != " " &&
                    ((st.word_break == WordBreak::BreakAll && cur_x + full_w > max_w) ||
                     (st.word_break == WordBreak::BreakWord && full_w > max_w))) {
                    size_t pos = 0;
                    while (pos < word.size()) {
                        float avail_here = std::max(1.0f, max_w - cur_x - piece.pad_x * 2.0f);
                        size_t best_end = pos;
                        size_t scan = pos;
                        while (scan < word.size()) {
                            size_t next = scan + 1;
                            while (next < word.size() && (static_cast<unsigned char>(word[next]) & 0xC0u) == 0x80u) ++next;
                            std::string_view cand(word.data() + pos, next - pos);
                            float cw = measure_text_spaced(cand, st);
                            if (cw > avail_here && best_end > pos) break;
                            best_end = next;
                            if (cw > avail_here && cur_x > 0.0f) { best_end = pos; break; }
                            scan = next;
                        }
                        if (best_end == pos) {
                            if (cur_x > 0.0f) { flush_line(); continue; }
                            // Guarantee progress by taking at least one UTF-8 codepoint
                            best_end = pos + 1;
                            while (best_end < word.size() && (static_cast<unsigned char>(word[best_end]) & 0xC0u) == 0x80u) ++best_end;
                        }
                        std::string sub = word.substr(pos, best_end - pos);
                        float sub_w = measure_text_spaced(sub, st);
                        emit_text_chunk(piece, st, std::move(sub), sub_w, lh);
                        pos = best_end;
                        if (pos < word.size()) flush_line();
                    }
                    continue;
                }

                emit_text_chunk(piece, st, std::move(word), tw, lh);
            }
        }

        if (lines.size() > 1 && lines.back().empty()) lines.pop_back();

        // Helper: apply "..." ellipsis truncation to a line so total width <= avail_w
        auto ellipsize_line = [&](std::vector<LineItem>& line, bool force_append) {
            if (line.empty()) return;
            while (!line.empty() && !line.back().is_box && trim_view(line.back().run.text).empty())
                line.pop_back();
            if (line.empty()) return;
            float total_w = 0.0f;
            for (const auto& it : line) total_w += it.w;
            if (!force_append && total_w <= avail_w) return;

            const std::string ell = "\xE2\x80\xA6"; // U+2026 HORIZONTAL ELLIPSIS
            while (line.size() > 1) {
                if (!line.back().is_box) {
                    float ell_w = fonts.measure_text(ell, line.back().run.font_family, line.back().run.font_size,
                                                     line.back().run.font_weight, line.back().run.font_italic);
                    if (total_w - line.back().w + ell_w <= avail_w) break;
                }
                total_w -= line.back().w;
                line.pop_back();
            }
            if (!line.empty() && !line.back().is_box) {
                auto& last = line.back();
                float prefix_w = total_w - last.w;
                float ell_w = fonts.measure_text(ell, last.run.font_family, last.run.font_size,
                                                 last.run.font_weight, last.run.font_italic);
                float budget = std::max(0.0f, avail_w - prefix_w - last.run.pad_x * 2.0f - ell_w);
                while (!last.run.text.empty()) {
                    float cw = fonts.measure_text(last.run.text, last.run.font_family, last.run.font_size,
                                                  last.run.font_weight, last.run.font_italic);
                    if (last.run.letter_spacing != 0.0f) {
                        size_t ncp = utf8_codepoint_count(last.run.text);
                        if (ncp > 1) cw += last.run.letter_spacing * static_cast<float>(ncp - 1);
                    }
                    if (cw <= budget) break;
                    pop_last_utf8_codepoint(last.run.text);
                }
                while (!last.run.text.empty() && last.run.text.back() == ' ') last.run.text.pop_back();
                last.run.text += ell;
                float nw = fonts.measure_text(last.run.text, last.run.font_family, last.run.font_size,
                                              last.run.font_weight, last.run.font_italic);
                if (last.run.letter_spacing != 0.0f) {
                    size_t ncp = utf8_codepoint_count(last.run.text);
                    if (ncp > 1) nw += last.run.letter_spacing * static_cast<float>(ncp - 1);
                }
                last.w = nw + last.run.pad_x * 2.0f;
                last.run.rect.w = last.w;
            }
        };

        // CSS Overflow L3/L4: -webkit-line-clamp / line-clamp multi-line truncation
        if (parent.style.line_clamp > 0 && lines.size() > static_cast<size_t>(parent.style.line_clamp)) {
            lines.resize(static_cast<size_t>(parent.style.line_clamp));
            ellipsize_line(lines.back(), true);
        }

        const bool clip_ellipsis = parent.style.text_ellipsis &&
            (parent.style.overflow_x != Overflow::Visible || parent.style.overflow != Overflow::Visible);
        const bool is_rtl = (parent.style.direction == Direction::Rtl);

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
            if (clip_ellipsis) ellipsize_line(line, false);

            // Unicode BiDi visual run reordering for RTL paragraphs & Hebrew/Arabic scripts
            if (is_rtl && line.size() > 1) std::reverse(line.begin(), line.end());
            for (auto& it : line) {
                if (!it.is_box && !it.run.text.empty()) {
                    it.run.text = reorder_rtl_text(it.run.text);
                }
            }

            float line_w = 0.0f, line_h = 0.0f;
            for (const auto& it : line) {
                line_w += it.w;
                line_h = std::max(line_h, it.h);
            }
            float x = start_x + (line_idx == 0 ? indent : 0.0f);
            if (align == TextAlign::Center && line_w < avail_w) x += (avail_w - line_w) * 0.5f;
            else if (align == TextAlign::Right && line_w < avail_w) x += (avail_w - line_w);

            for (auto& it : line) {
                float dy = (line_h - it.h) * 0.5f;
                switch (it.valign) {
                case VerticalAlign::Top:    dy = 0.0f; break;
                case VerticalAlign::Bottom: dy = line_h - it.h; break;
                case VerticalAlign::Middle: dy = (line_h - it.h) * 0.5f; break;
                case VerticalAlign::Sub:    dy = (line_h - it.h) * 0.5f + (it.is_box ? 3.0f : it.run.font_size * 0.25f); break;
                case VerticalAlign::Super:  dy = (line_h - it.h) * 0.5f - (it.is_box ? 3.0f : it.run.font_size * 0.30f); break;
                case VerticalAlign::Baseline: break;
                }
                if (it.is_box && it.box) {
                    float bx = x + it.box->mar_l;
                    float by = y + dy + it.box->mar_t;
                    offset_tree(*it.box, bx - it.box->border_box.x, by - it.box->border_box.y);
                    parent.children.push_back(std::move(it.box));
                } else if (!hide_indented_text) {
                    it.run.rect.x = x;
                    it.run.rect.y = y + dy;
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
        if (!st.width.is_auto() && !st.width.is_intrinsic()) {
            float w = len(st.width, max_w, st.font_size);
            if (st.box_sizing == BoxSizing::ContentBox) w += pad;
            if (!st.min_width.is_auto()) {
                float mw = len(st.min_width, max_w, st.font_size);
                if (st.box_sizing == BoxSizing::ContentBox) mw += pad;
                w = std::max(w, mw);
            }
            return std::clamp(w, 0.0f, max_w);
        }
        if (node->is_element() && (node->tag == "img" || node->tag == "video" || node->tag == "canvas" || node->tag == "iframe")) {
            float iw = 0.0f, ih = 0.0f;
            if (auto img = find_img_for(node)) {
                iw = static_cast<float>(img->width);
                ih = static_cast<float>(img->height);
            } else {
                if (node->has_attr("width")) parse_float(node->attr("width"), iw);
                if (node->has_attr("height")) parse_float(node->attr("height"), ih);
                if ((node->tag == "video" || node->tag == "canvas" || node->tag == "iframe") && iw <= 0.0f && ih <= 0.0f) { iw = 300.0f; ih = 150.0f; }
            }
            if (has_definite_h(st.height, -1.0f) && iw > 0.0f && ih > 0.0f) {
                float rh = len(st.height, 0.0f, st.font_size);
                iw = rh * (iw / ih);
            }
            if (!st.max_width.is_auto()) {
                float mw = len(st.max_width, max_w, st.font_size);
                if (st.box_sizing == BoxSizing::BorderBox) mw = std::max(0.0f, mw - pad);
                iw = std::min(iw, mw);
            }
            return iw > 0.0f ? std::min(max_w, iw + pad) : 0.0f;
        }
        if (node->is_element() && node->tag == "svg") {
            float sw = 0, sh = 0;
            bool ratio_only = false;
            get_svg_intrinsic(node, sw, sh, &ratio_only);
            if (has_definite_h(st.height, -1.0f) && sh > 0.0f) {
                float rh = len(st.height, 0.0f, st.font_size);
                sw = rh * (sw / sh);
            } else if (ratio_only) {
                // CSS Images L3 §5.3: viewBox-only SVG has aspect ratio only, no intrinsic px size
                sw = std::min(sw, std::min(max_w, 300.0f));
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
                float kw = 0.0f;
                if (k->is_text()) {
                    std::string collapsed = collapse_whitespace(k->text);
                    std::string ts = apply_text_transform(std::string(trim_view(collapsed)), st.text_transform);
                    kw = fonts.measure_text(ts, st.font_family, st.font_size, st.font_weight, st.font_italic);
                } else {
                    const auto& kst = style_of(k);
                    float kmar = (kst.margin.left.is_auto() ? 0.0f : len(kst.margin.left, max_w, kst.font_size)) +
                                 (kst.margin.right.is_auto() ? 0.0f : len(kst.margin.right, max_w, kst.font_size));
                    kw = compute_intrinsic_width(k, max_w) + kmar;
                }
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

        // For grid / inline-grid containers, estimate shrink-to-fit width from column tracks & children
        if (st.display == Display::Grid || st.display == Display::InlineGrid) {
            std::vector<const Node*> kids;
            collect_flow_children(node, kids);
            std::vector<const Node*> elems;
            for (const Node* k : kids)
                if (k->is_element() && !is_out_of_flow(style_of(k))) elems.push_back(k);
            size_t ncols = st.grid_cols.empty()
                ? (st.grid_auto_flow_col ? std::clamp(elems.size(), size_t{1}, size_t{12}) : 1)
                : st.grid_cols.size();
            std::vector<float> cw(ncols, 0.0f);
            for (size_t idx = 0; idx < elems.size(); ++idx) {
                size_t c = idx % ncols;
                float kw = compute_intrinsic_width(elems[idx], max_w);
                cw[c] = std::max(cw[c], kw);
            }
            float sum = pad + ((ncols > 1) ? st.col_gap * static_cast<float>(ncols - 1) : 0.0f);
            for (size_t c = 0; c < ncols; ++c) {
                Length track = (c < st.grid_cols.size()) ? st.grid_cols[c]
                             : (st.grid_auto_flow_col ? st.grid_auto_col : Length::auto_len());
                if (!track.is_auto() && !track.is_intrinsic() && track.unit != Length::Unit::Fr)
                    sum += len(track, max_w, st.font_size);
                else
                    sum += cw[c];
            }
            return std::min(max_w, sum);
        }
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
            if (!nst.width.is_auto() && nst.width.unit != Length::Unit::Percent && nst.width.unit != Length::Unit::Calc && !nst.width.is_intrinsic()) {
                float nw = len(nst.width, max_w, nst.font_size);
                if (nst.box_sizing == BoxSizing::ContentBox) nw += npad;
                if (!nst.min_width.is_auto() && nst.min_width.unit != Length::Unit::Percent) {
                    float mw = len(nst.min_width, max_w, nst.font_size);
                    if (nst.box_sizing == BoxSizing::ContentBox) mw += npad;
                    nw = std::max(nw, mw);
                }
                w += nw + nmar;
                return;
            }
            if (!nst.min_width.is_auto() && nst.min_width.unit != Length::Unit::Percent && nst.min_width.unit != Length::Unit::Calc) {
                float mw = len(nst.min_width, max_w, nst.font_size);
                if (nst.box_sizing == BoxSizing::ContentBox) mw += npad;
                if (mw > 0.0f) {
                    float before_w = w;
                    w += npad + nmar;
                    std::vector<const Node*> chs;
                    collect_flow_children(n, chs);
                    for (const Node* ch : chs) measure_rec(ch);
                    w = std::max(w, before_w + mw + nmar);
                    return;
                }
            }
            if (n->tag == "svg") {
                float sw = 0, sh = 0;
                bool ratio_only = false;
                get_svg_intrinsic(n, sw, sh, &ratio_only);
                if (has_definite_h(nst.height, -1.0f) && sh > 0.0f) sw = len(nst.height, 0.0f, nst.font_size) * (sw / sh);
                else if (ratio_only) sw = std::min(sw, std::min(max_w, 300.0f));
                w += sw + npad + nmar;
                return;
            }
            if (n->tag == "img" || n->tag == "video" || n->tag == "canvas" || n->tag == "iframe") {
                float iw = 0.0f, ih = 0.0f;
                if (auto img = find_img_for(n)) {
                    iw = static_cast<float>(img->width);
                    ih = static_cast<float>(img->height);
                } else {
                    if (n->has_attr("width")) parse_float(n->attr("width"), iw);
                    if (n->has_attr("height")) parse_float(n->attr("height"), ih);
                    if ((n->tag == "video" || n->tag == "canvas" || n->tag == "iframe") && iw <= 0.0f && ih <= 0.0f) { iw = 300.0f; ih = 150.0f; }
                }
                if (has_definite_h(nst.height, -1.0f) && iw > 0.0f && ih > 0.0f)
                    iw = len(nst.height, 0.0f, nst.font_size) * (iw / ih);
                if (!nst.max_width.is_auto())
                    iw = std::min(iw, len(nst.max_width, max_w, nst.font_size));
                w += iw + npad + nmar;
                return;
            }
            if (nst.display == Display::Flex || nst.display == Display::InlineFlex) {
                w += compute_intrinsic_width(n, max_w) + nmar;
                return;
            }
            if (n->tag == "input") {
                w += compute_intrinsic_width(n, max_w) + nmar;
                return;
            }
            w += npad + nmar;
            if (nst.display == Display::InlineBlock || nst.display == Display::InlineFlex) w += 4.0f;
            std::vector<const Node*> chs;
            collect_flow_children(n, chs);
            for (const Node* ch : chs) measure_rec(ch);
        };
        std::vector<const Node*> root_chs;
        collect_flow_children(node, root_chs);
        for (const Node* ch : root_chs) measure_rec(ch);
        return std::min(max_w, w + pad + 4.0f);
    }

    void layout_flex(LayoutBox& box, float content_x, float content_y, float content_w, float content_h,
                     std::vector<const Node*>& out_of_flow) {
        const auto& st = box.style;
        const bool is_row = (st.flex_dir == FlexDir::Row || st.flex_dir == FlexDir::RowReverse);
        const bool reversed = (st.flex_dir == FlexDir::RowReverse || st.flex_dir == FlexDir::ColumnReverse);

        std::vector<const Node*> raw_children;
        collect_flow_children(box.node, raw_children);

        std::vector<const Node*> items;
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
            tb->dom_order = order_of(tnode);
            tb->style = st;
            tb->style.position = Position::Static;
            tb->style.z_index = 0;
            tb->style.z_index_auto = true;
            tb->style.opacity = 1.0f;
            tb->style.filter_invert = false;
            tb->style.overflow = Overflow::Visible;
            tb->style.translate_x = Length::px(0);
            tb->style.translate_y = Length::px(0);
            tb->style.background = Color::clear();
            tb->style.background_image.clear();
            tb->style.shadow = {};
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
            return;
        }

        // Row flex layout (CSS Flexbox L1 §9.2-9.7)
        struct FlexItem {
            const Node* node;
            float basis = 0, grow = 0, shrink = 1;
            float min_w = 0, max_w = 1e9f;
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
                float hpb = std::max(0.0f, len(cst.padding.left, content_w, cst.font_size)) +
                            std::max(0.0f, len(cst.padding.right, content_w, cst.font_size)) +
                            cst.border_left + cst.border_right;
                if (!cst.min_width.is_auto()) {
                    fi.min_w = len(cst.min_width, content_w, cst.font_size);
                    if (cst.box_sizing == BoxSizing::ContentBox) fi.min_w += hpb;
                }
                if (!cst.max_width.is_auto()) {
                    fi.max_w = len(cst.max_width, content_w, cst.font_size);
                    if (cst.box_sizing == BoxSizing::ContentBox) fi.max_w += hpb;
                }
                if (!cst.flex_basis.is_auto()) {
                    fi.basis = len(cst.flex_basis, content_w, cst.font_size);
                    if (cst.box_sizing == BoxSizing::ContentBox) fi.basis += hpb;
                } else if (!cst.width.is_auto() && !cst.width.is_intrinsic()) {
                    fi.basis = len(cst.width, content_w, cst.font_size);
                    if (cst.box_sizing == BoxSizing::ContentBox) fi.basis += hpb;
                } else {
                    fi.basis = compute_intrinsic_width(n, content_w);
                }
                fi.basis = std::clamp(fi.basis, fi.min_w, fi.max_w);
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

            // Iterative flex freezing (CSS Flexbox L1 §9.7) so min/max clamped items redistribute remaining space
            std::vector<float> target_w(line.size(), 0.0f);
            std::vector<bool> frozen(line.size(), false);
            for (size_t i = 0; i < line.size(); ++i) target_w[i] = line[i].basis;

            for (int iter = 0; iter < 4; ++iter) {
                float used = total_gap;
                float grow_sum = 0.0f, shrink_weighted = 0.0f;
                for (size_t i = 0; i < line.size(); ++i) {
                    used += target_w[i] + line[i].mar_l + line[i].mar_r;
                    if (!frozen[i]) {
                        grow_sum += line[i].grow;
                        shrink_weighted += line[i].shrink * line[i].basis;
                    }
                }
                float free_space = content_w - used;
                if (std::fabs(free_space) < 0.5f) break;
                bool any_clamped = false;
                for (size_t i = 0; i < line.size(); ++i) {
                    if (frozen[i]) continue;
                    float nw = target_w[i];
                    if (free_space > 0.0f && grow_sum > 0.0f) {
                        nw += free_space * (line[i].grow / grow_sum);
                    } else if (free_space < 0.0f && shrink_weighted > 0.0f && line[i].shrink > 0.0f) {
                        nw = std::max(0.0f, nw + free_space * ((line[i].shrink * line[i].basis) / shrink_weighted));
                    }
                    float clamped = std::clamp(nw, line[i].min_w, line[i].max_w);
                    if (std::fabs(clamped - nw) > 0.1f) {
                        frozen[i] = true;
                        any_clamped = true;
                    }
                    target_w[i] = clamped;
                }
                if (!any_clamped) break;
            }

            float max_h = 0.0f;
            for (size_t i = 0; i < line.size(); ++i) {
                auto& fi = line[i];
                if (fi.node->is_text()) {
                    fi.laid = make_anon_text_box(fi.node, std::max(1.0f, target_w[i]));
                } else {
                    fi.laid = layout_element_impl(fi.node, content_w, content_h, 0.0f, 0.0f, false, std::max(0.0f, target_w[i]));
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

            // CSS Flexbox L1 §9.4 step 8: single-line flex container with definite cross size
            // uses the container's inner cross size for the flex line.
            const float line_cross_h = (lines.size() == 1 && content_h > 0.0f) ? std::max(max_h, content_h) : max_h;
            for (size_t i = 0; i < line.size(); ++i) {
                auto& fi = line[i];
                if (!fi.laid) continue;
                float ml = fi.mar_l_auto ? auto_m_share : fi.mar_l;
                float mr = fi.mar_r_auto ? auto_m_share : fi.mar_r;
                float item_h = fi.laid->border_box.h + fi.laid->mar_t + fi.laid->mar_b;
                AlignItems al = (!fi.node->is_text() && fi.laid->style.align_self != AlignItems::Auto)
                    ? fi.laid->style.align_self : st.align_items;
                float iy = cur_y + fi.laid->mar_t;
                if (al == AlignItems::Center) iy = cur_y + (line_cross_h - item_h) * 0.5f + fi.laid->mar_t;
                else if (al == AlignItems::FlexEnd) iy = cur_y + (line_cross_h - item_h) + fi.laid->mar_t;
                else if (al == AlignItems::Stretch && fi.laid->style.height.is_auto()) {
                    float dh = line_cross_h - item_h;
                    if (dh > 0.0f) { fi.laid->border_box.h += dh; fi.laid->content_box.h += dh; }
                }
                float ix = x + ml;
                offset_tree(*fi.laid, ix - fi.laid->border_box.x, iy - fi.laid->border_box.y);
                x += ml + fi.laid->border_box.w + mr;
                if (i + 1 < line.size()) x += st.col_gap + extra_gap;
                box.children.push_back(std::move(fi.laid));
            }
            cur_y += line_cross_h;
            if (li + 1 < lines.size()) cur_y += st.row_gap;
        }
        box.content_box.h = cur_y - content_y;
    }

    void layout_grid(LayoutBox& box, float content_x, float content_y, float content_w, float content_h,
                     std::vector<const Node*>& out_of_flow) {
        const auto& st = box.style;
        std::vector<const Node*> raw_children;
        collect_flow_children(box.node, raw_children);

        std::vector<const Node*> items;
        for (const Node* ch : raw_children) {
            if (!ch->is_element()) continue;
            const auto& cst = style_of(ch);
            if (cst.display == Display::None) continue;
            if (is_out_of_flow(cst)) { out_of_flow.push_back(ch); continue; }
            items.push_back(ch);
        }
        if (items.empty()) {
            box.content_box.h = 0.0f;
            return;
        }

        size_t area_cols = 0;
        for (const auto& kv : st.grid_areas) {
            area_cols = std::max(area_cols, static_cast<size_t>(kv.second.col_start + kv.second.col_span - 1));
        }
        size_t ncols = !st.grid_cols.empty()
            ? std::max(st.grid_cols.size(), area_cols)
            : (area_cols > 0 ? area_cols
                             : (st.grid_auto_flow_col ? std::clamp(items.size(), size_t{1}, size_t{12}) : 1));

        // Place items first so intrinsic (max-content / fit-content) column tracks know their occupants
        struct Placed { const Node* node; size_t col, span, row, row_span; std::unique_ptr<LayoutBox> box; };
        std::vector<Placed> placed;
        size_t cur_col = 0, cur_row = 0, max_row = 0;
        for (const Node* n : items) {
            const auto& cst = style_of(n);
            int r_start = cst.grid_row_start;
            int r_span = std::max(1, cst.grid_row_span);
            int c_start = cst.grid_col_start;
            int c_span = std::max(1, cst.grid_col_span);
            if (!cst.grid_area_name.empty()) {
                auto ait = st.grid_areas.find(cst.grid_area_name);
                if (ait != st.grid_areas.end()) {
                    r_start = ait->second.row_start;
                    r_span = std::max(1, ait->second.row_span);
                    c_start = ait->second.col_start;
                    c_span = std::max(1, ait->second.col_span);
                }
            }
            size_t span = std::clamp(static_cast<size_t>(c_span), size_t{1}, ncols);
            size_t row_span = static_cast<size_t>(r_span);
            size_t col = cur_col;
            size_t row = cur_row;
            if (r_start > 0 && c_start > 0) {
                row = static_cast<size_t>(r_start - 1);
                col = std::min(static_cast<size_t>(c_start - 1), ncols - 1);
            } else if (r_start > 0) {
                row = static_cast<size_t>(r_start - 1);
                if (col + span > ncols) col = 0;
            } else if (c_start > 0) {
                col = std::min(static_cast<size_t>(c_start - 1), ncols - 1);
                if (col < cur_col) ++row;
            } else if (col + span > ncols) {
                col = 0;
                ++row;
            }
            if (col + span > ncols) span = ncols - col;
            placed.push_back({n, col, span, row, row_span, nullptr});
            max_row = std::max(max_row, row + row_span - 1);
            if (!(r_start > 0 && c_start > 0)) {
                cur_row = row;
                cur_col = col + span;
                if (cur_col >= ncols) { cur_col = 0; ++cur_row; }
            }
        }

        float total_cgap = (ncols > 1) ? st.col_gap * static_cast<float>(ncols - 1) : 0.0f;
        std::vector<float> col_w(ncols, 0.0f), col_x(ncols, 0.0f);
        float fixed_sum = 0.0f, fr_sum = 0.0f;
        for (size_t c = 0; c < ncols; ++c) {
            Length track = (c < st.grid_cols.size()) ? st.grid_cols[c]
                         : (st.grid_auto_flow_col ? st.grid_auto_col : Length::auto_len());
            if (track.is_intrinsic()) {
                float mw = 0.0f;
                for (const auto& pl : placed)
                    if (pl.col == c && pl.span == 1)
                        mw = std::max(mw, compute_intrinsic_width(pl.node, content_w));
                col_w[c] = mw;
                fixed_sum += col_w[c];
            } else if (track.is_auto()) {
                fr_sum += 1.0f;
            } else if (track.unit == Length::Unit::Fr) {
                fr_sum += std::max(0.01f, track.value);
            } else {
                col_w[c] = len(track, content_w, st.font_size);
                fixed_sum += col_w[c];
            }
        }
        float rem = std::max(0.0f, content_w - total_cgap - fixed_sum);
        float used_cols_w = total_cgap;
        for (size_t c = 0; c < ncols; ++c) {
            Length track = (c < st.grid_cols.size()) ? st.grid_cols[c]
                         : (st.grid_auto_flow_col ? st.grid_auto_col : Length::auto_len());
            if (track.is_auto())
                col_w[c] = (fr_sum > 0.0f) ? rem * (1.0f / fr_sum) : 0.0f;
            else if (track.unit == Length::Unit::Fr)
                col_w[c] = (fr_sum > 0.0f) ? rem * (std::max(0.01f, track.value) / fr_sum) : 0.0f;
            used_cols_w += col_w[c];
        }
        float col_start_x = content_x;
        float extra_cgap = 0.0f;
        if (used_cols_w < content_w - 0.5f) {
            float free_w = content_w - used_cols_w;
            if (st.justify_content == JustifyContent::Center) col_start_x += free_w * 0.5f;
            else if (st.justify_content == JustifyContent::FlexEnd) col_start_x += free_w;
            else if (st.justify_content == JustifyContent::SpaceBetween && ncols > 1) extra_cgap = free_w / static_cast<float>(ncols - 1);
            else if (st.justify_content == JustifyContent::SpaceAround && ncols > 0) { extra_cgap = free_w / static_cast<float>(ncols); col_start_x += extra_cgap * 0.5f; }
            else if (st.justify_content == JustifyContent::SpaceEvenly && ncols > 0) { extra_cgap = free_w / static_cast<float>(ncols + 1); col_start_x += extra_cgap; }
        }
        for (size_t c = 0; c < ncols; ++c) {
            col_x[c] = (c == 0) ? col_start_x : (col_x[c - 1] + col_w[c - 1] + st.col_gap + extra_cgap);
        }
        size_t nrows = placed.empty() ? 0 : (max_row + 1);
        std::vector<float> row_h(nrows, 0.0f);

        for (auto& pl : placed) {
            float item_w = 0.0f;
            for (size_t c = 0; c < pl.span; ++c) {
                if (c > 0) item_w += st.col_gap + extra_cgap;
                item_w += col_w[pl.col + c];
            }
            const auto& cst = style_of(pl.node);
            AlignItems jal = (cst.justify_self != AlignItems::Auto) ? cst.justify_self : st.justify_items;
            bool is_rep = pl.node->is_element() && (pl.node->tag == "img" || pl.node->tag == "video" || pl.node->tag == "canvas" || pl.node->tag == "iframe" || pl.node->tag == "svg");
            bool stretch_x = (jal == AlignItems::Stretch && cst.width.is_auto() && !is_rep);
            pl.box = stretch_x
                ? layout_element_fixed_w(pl.node, item_w, content_h, 0.0f, 0.0f)
                : layout_element(pl.node, item_w, content_h, 0.0f, 0.0f, cst.width.is_auto());
            if (pl.box && pl.row_span == 1) {
                row_h[pl.row] = std::max(row_h[pl.row], pl.box->border_box.h + pl.box->mar_t + pl.box->mar_b);
            }
        }

        // Apply explicit grid-template-rows and multi-row span minimum heights
        for (size_t r = 0; r < nrows; ++r) {
            if (r < st.grid_rows.size() && !st.grid_rows[r].is_auto() && st.grid_rows[r].unit != Length::Unit::Fr)
                row_h[r] = std::max(row_h[r], len(st.grid_rows[r], content_h > 0 ? content_h : vh, st.font_size));
            else if (nrows == 1 && content_h > 0.0f)
                row_h[r] = std::max(row_h[r], content_h);
        }
        for (const auto& pl : placed) {
            if (!pl.box || pl.row_span <= 1) continue;
            float span_h = 0.0f;
            for (size_t k = 0; k < pl.row_span && pl.row + k < nrows; ++k) {
                if (k > 0) span_h += st.row_gap;
                span_h += row_h[pl.row + k];
            }
            float needed = pl.box->border_box.h + pl.box->mar_t + pl.box->mar_b;
            if (needed > span_h) {
                size_t last_r = std::min(nrows - 1, pl.row + pl.row_span - 1);
                row_h[last_r] += (needed - span_h);
            }
        }

        float total_rows_h = (nrows > 1) ? st.row_gap * static_cast<float>(nrows - 1) : 0.0f;
        for (float rh : row_h) total_rows_h += rh;
        float row_start_y = content_y;
        float extra_rgap = 0.0f;
        if (content_h > 0.0f && total_rows_h < content_h - 0.5f) {
            float free_h = content_h - total_rows_h;
            if (st.align_content == JustifyContent::Center) row_start_y += free_h * 0.5f;
            else if (st.align_content == JustifyContent::FlexEnd) row_start_y += free_h;
            else if (st.align_content == JustifyContent::SpaceBetween && nrows > 1) extra_rgap = free_h / static_cast<float>(nrows - 1);
            else if (st.align_content == JustifyContent::SpaceAround && nrows > 0) { extra_rgap = free_h / static_cast<float>(nrows); row_start_y += extra_rgap * 0.5f; }
            else if (st.align_content == JustifyContent::SpaceEvenly && nrows > 0) { extra_rgap = free_h / static_cast<float>(nrows + 1); row_start_y += extra_rgap; }
        }
        std::vector<float> row_y(nrows, row_start_y);
        for (size_t r = 1; r < nrows; ++r) {
            row_y[r] = row_y[r - 1] + row_h[r - 1] + st.row_gap + extra_rgap;
        }

        for (auto& pl : placed) {
            if (!pl.box) continue;
            auto& ch = *pl.box;
            float cell_w = 0.0f;
            for (size_t c = 0; c < pl.span; ++c) {
                if (c > 0) cell_w += st.col_gap + extra_cgap;
                cell_w += col_w[pl.col + c];
            }
            float cell_h = 0.0f;
            for (size_t k = 0; k < pl.row_span && pl.row + k < nrows; ++k) {
                if (k > 0) cell_h += st.row_gap + extra_rgap;
                cell_h += row_h[pl.row + k];
            }
            AlignItems jal = (ch.style.justify_self != AlignItems::Auto) ? ch.style.justify_self : st.justify_items;
            float ix = col_x[pl.col] + ch.mar_l;
            float iw = ch.border_box.w + ch.mar_l + ch.mar_r;
            if (jal == AlignItems::Center && iw < cell_w) ix = col_x[pl.col] + (cell_w - iw) * 0.5f + ch.mar_l;
            else if (jal == AlignItems::FlexEnd && iw < cell_w) ix = col_x[pl.col] + (cell_w - iw) + ch.mar_l;

            float iy = row_y[pl.row] + ch.mar_t;
            float ih = ch.border_box.h + ch.mar_t + ch.mar_b;
            AlignItems al = (ch.style.align_self != AlignItems::Auto) ? ch.style.align_self : st.align_items;
            if (al == AlignItems::Center && ih < cell_h) {
                iy = row_y[pl.row] + (cell_h - ih) * 0.5f + ch.mar_t;
            } else if (al == AlignItems::FlexEnd && ih < cell_h) {
                iy = row_y[pl.row] + (cell_h - ih) + ch.mar_t;
            } else if (al == AlignItems::Stretch && ch.style.height.is_auto()) {
                float dh = cell_h - ih;
                if (dh > 0.0f) { ch.border_box.h += dh; ch.content_box.h += dh; }
            }
            offset_tree(ch, ix - ch.border_box.x, iy - ch.border_box.y);
            box.children.push_back(std::move(pl.box));
        }

        box.content_box.h = nrows ? (row_y.back() + row_h.back() - content_y) : 0.0f;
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
        const bool box_is_cb = (box.style.position != Position::Static);
        const Rect abs_cb = box_is_cb
            ? Rect{box.border_box.x, box.border_box.y, box.border_box.w, std::max(box.content_box.h + vert_pb, 1.0f)}
            : cur_abs_cb;
        for (const Node* oof : out_of_flow) {
            const auto& ost = style_of(oof);
            const bool is_fixed = (ost.position == Position::Fixed);
            float ref_x = is_fixed ? 0.0f : abs_cb.x;
            float ref_y = is_fixed ? 0.0f : abs_cb.y;
            float ref_w = is_fixed ? vw : abs_cb.w;
            float ref_h = is_fixed ? vh : std::max(abs_cb.h, 1.0f);
            bool has_lr = !ost.left.is_auto() && !ost.right.is_auto() && ost.width.is_auto();
            bool has_tb = !ost.top.is_auto() && !ost.bottom.is_auto() && ost.height.is_auto();
            float target_w = ref_w;
            if (has_lr) target_w = std::max(0.0f, ref_w - len(ost.left, ref_w, ost.font_size) - len(ost.right, ref_w, ost.font_size));
            float target_h = ref_h;
            if (has_tb) target_h = std::max(0.0f, ref_h - len(ost.top, ref_h, ost.font_size) - len(ost.bottom, ref_h, ost.font_size));
            auto ob = layout_element_impl(oof, ref_w, has_tb ? target_h : ref_h,
                                          ref_x, ref_y, !has_lr && ost.width.is_auto(),
                                          has_lr ? target_w : -1.0f, nullptr,
                                          has_tb ? target_h : -1.0f);
            if (!ob) continue;
            float nx = ob->border_box.x, ny = ob->border_box.y;
            if (!ost.left.is_auto() && !ost.right.is_auto() && ost.margin.left.is_auto() && ost.margin.right.is_auto()) {
                float lpx = len(ost.left, ref_w, ost.font_size);
                float rpx = len(ost.right, ref_w, ost.font_size);
                nx = ref_x + lpx + std::max(0.0f, (ref_w - lpx - rpx - ob->border_box.w) * 0.5f);
            } else if (!ost.left.is_auto()) {
                nx = ref_x + len(ost.left, ref_w, ost.font_size) + ob->mar_l;
            } else if (!ost.right.is_auto()) {
                nx = ref_x + ref_w - len(ost.right, ref_w, ost.font_size) - ob->border_box.w - ob->mar_r;
            }
            if (!ost.top.is_auto() && !ost.bottom.is_auto() && ost.margin.top.is_auto() && ost.margin.bottom.is_auto()) {
                float tpx = len(ost.top, ref_h, ost.font_size);
                float bpx = len(ost.bottom, ref_h, ost.font_size);
                ny = ref_y + tpx + std::max(0.0f, (ref_h - tpx - bpx - ob->border_box.h) * 0.5f);
            } else if (!ost.top.is_auto()) {
                ny = ref_y + len(ost.top, ref_h, ost.font_size) + ob->mar_t;
            } else if (!ost.bottom.is_auto()) {
                ny = ref_y + ref_h - len(ost.bottom, ref_h, ost.font_size) - ob->border_box.h - ob->mar_b;
            }
            offset_tree(*ob, nx - ob->border_box.x, ny - ob->border_box.y);
            box.children.push_back(std::move(ob));
        }
    }

    std::unique_ptr<LayoutBox> layout_element_fixed_w(const Node* node, float forced_border_w, float containing_h, float x, float y) {
        return layout_element_impl(node, forced_border_w, containing_h, x, y, false, forced_border_w);
    }

    std::unique_ptr<LayoutBox> layout_element(const Node* node, float containing_w, float containing_h, float x, float y, bool shrink_to_fit) {
        return layout_element_impl(node, containing_w, containing_h, x, y, shrink_to_fit, -1.0f);
    }

    std::unique_ptr<LayoutBox> layout_pseudo_box(const Node* owner, const ComputedStyle& pst,
                                                 float containing_w, float containing_h,
                                                 float x, float y, uint32_t ord) {
        if (pst.display == Display::None || !pst.has_content) return nullptr;
        auto pb = std::make_unique<LayoutBox>();
        pb->node = owner;
        pb->style = pst;
        pb->dom_order = ord;
        resolve_edges(*pb, containing_w);
        if (!pst.background_image.empty()) {
            auto bit = images.find(pst.background_image);
            if (bit != images.end() && bit->second && bit->second->valid()) pb->bg_image = bit->second;
        }
        const float hpb = pb->pad_l + pb->pad_r + pst.border_left + pst.border_right;
        const float vpb = pb->pad_t + pb->pad_b + pst.border_top + pst.border_bottom;

        float bw = 0.0f;
        if (!pst.width.is_auto() && !pst.width.is_intrinsic()) {
            float w = len(pst.width, containing_w, pst.font_size);
            bw = (pst.box_sizing == BoxSizing::BorderBox) ? w : (w + hpb);
        } else if (is_block_level(pst.display)) {
            bw = std::max(0.0f, containing_w - pb->mar_l - pb->mar_r);
        } else if (!pst.content.empty()) {
            bw = fonts.measure_text(pst.content, pst.font_family, pst.font_size, pst.font_weight, pst.font_italic) + hpb;
        } else {
            bw = hpb;
        }
        float cw = std::max(0.0f, bw - hpb);
        float bx = x + pb->mar_l;
        float by = y + pb->mar_t;
        float cx = bx + pst.border_left + pb->pad_l;
        float cy = by + pst.border_top + pb->pad_t;

        float ch = 0.0f;
        if (!pst.content.empty()) {
            float lh = pst.font_size * pst.line_height;
            InlineRun run;
            run.node = owner;
            run.text = pst.content;
            run.rect = {cx, cy, cw, lh};
            run.color = pst.color;
            run.font_size = pst.font_size;
            run.font_weight = pst.font_weight;
            run.font_italic = pst.font_italic;
            run.font_family = pst.font_family;
            run.visible = pst.visible;
            pb->inline_runs.push_back(std::move(run));
            ch = lh;
        }
        if (has_definite_h(pst.height, containing_h)) {
            float h = len(pst.height, std::max(0.0f, containing_h), pst.font_size);
            ch = (pst.box_sizing == BoxSizing::BorderBox) ? std::max(0.0f, h - vpb) : h;
        }
        if (has_definite_h(pst.min_height, containing_h)) {
            float mh = len(pst.min_height, std::max(0.0f, containing_h), pst.font_size);
            if (pst.box_sizing == BoxSizing::BorderBox) mh = std::max(0.0f, mh - vpb);
            ch = std::max(ch, mh);
        }
        pb->border_box = {bx, by, bw, ch + vpb};
        pb->content_box = {cx, cy, cw, ch};
        return pb;
    }

    std::unique_ptr<LayoutBox> layout_element_impl(const Node* node, float containing_w, float containing_h, float x, float y,
                                                   bool shrink_to_fit, float forced_border_w, float* out_float_bottom = nullptr,
                                                   float forced_border_h = -1.0f) {
        if (!node) return nullptr;
        const auto& st = style_of(node);
        if (st.display == Display::None) return nullptr;

        auto box = std::make_unique<LayoutBox>();
        box->node = node;
        box->style = st;
        box->dom_order = order_of(node);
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
        const bool has_forced_w = (forced_border_w >= 0.0f);

        const bool is_replaced = node->is_element() && (node->tag == "img" || node->tag == "video" || node->tag == "canvas" || node->tag == "iframe" || node->tag == "svg");
        if (has_forced_w) {
            border_w = forced_width_clamp(forced_border_w, st, containing_w);
        } else if (st.width.is_intrinsic()) {
            border_w = compute_intrinsic_width(node, std::max(0.0f, containing_w - box->mar_l - box->mar_r));
        } else if (!st.width.is_auto()) {
            float w = len(st.width, containing_w, st.font_size);
            border_w = (st.box_sizing == BoxSizing::BorderBox) ? w : (w + horiz_pb);
        } else if (is_replaced) {
            // CSS 2.1 §10.3.4 / CSS Images L3 §5.3: replaced elements with `width: auto`
            // use intrinsic width (or height * aspect ratio), while viewBox-only <svg>
            // (intrinsic aspect ratio only, no width/height attributes) fits its containing block.
            float iw = 0.0f, ih = 0.0f;
            bool svg_ratio_only = false;
            if (node->tag == "svg") {
                get_svg_intrinsic(node, iw, ih, &svg_ratio_only);
            } else if (auto img = find_img_for(node)) {
                iw = static_cast<float>(img->width);
                ih = static_cast<float>(img->height);
            } else {
                if (node->has_attr("width")) parse_float(node->attr("width"), iw);
                if (node->has_attr("height")) parse_float(node->attr("height"), ih);
                if ((node->tag == "video" || node->tag == "canvas" || node->tag == "iframe") && iw <= 0.0f && ih <= 0.0f) { iw = 300.0f; ih = 150.0f; }
            }
            if (has_definite_h(st.height, containing_h) && iw > 0.0f && ih > 0.0f) {
                float rh = len(st.height, std::max(0.0f, containing_h), st.font_size);
                if (st.box_sizing == BoxSizing::BorderBox) rh = std::max(0.0f, rh - vert_pb);
                iw = rh * (iw / ih);
            } else if (svg_ratio_only) {
                float avail = std::max(0.0f, containing_w - box->mar_l - box->mar_r - horiz_pb);
                iw = shrink_to_fit ? std::min(avail, std::min(iw, 300.0f)) : avail;
            }
            border_w = (iw > 0.0f) ? (iw + horiz_pb)
                                   : (shrink_to_fit ? 0.0f : std::max(0.0f, containing_w - box->mar_l - box->mar_r));
        } else if (shrink_to_fit) {
            border_w = compute_intrinsic_width(node, std::max(0.0f, containing_w - box->mar_l - box->mar_r));
        } else {
            border_w = std::max(0.0f, containing_w - box->mar_l - box->mar_r);
        }

        if (!has_forced_w) {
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
        if (!has_forced_w && !shrink_to_fit && st.margin.left.is_auto() && st.margin.right.is_auto() && border_w < containing_w) {
            bx = x + (containing_w - border_w) * 0.5f;
        } else if (!has_forced_w && !shrink_to_fit && st.margin.left.is_auto() && border_w < containing_w) {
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

        // CSS 2.1 §10.1: any positioned element establishes the absolute containing block for
        // all positioned descendants (including grandchildren nested inside static children).
        Rect saved_abs_cb = cur_abs_cb;
        if (st.position != Position::Static) {
            float cb_h = (forced_border_h >= 0.0f) ? forced_border_h
                       : ((child_ch >= 0.0f) ? (child_ch + vert_pb) : cur_abs_cb.h);
            cur_abs_cb = {bx, by, border_w, cb_h};
        }

        std::vector<const Node*> deferred_out_of_flow;
        if (node->is_element() && node->tag == "svg") {
            float iw = 0, ih = 0;
            get_svg_intrinsic(node, iw, ih);
            bool def_h = has_definite_h(st.height, containing_h);
            float rw = content_w > 0 ? content_w : iw;
            float rh = def_h ? len(st.height, std::max(0.0f, containing_h), st.font_size) : (iw > 0 ? rw * (ih / iw) : ih);
            if (def_h && st.box_sizing == BoxSizing::BorderBox) rh = std::max(0.0f, rh - vert_pb);
            if (st.width.is_auto() && def_h && ih > 0) rw = rh * (iw / ih);
            box->content_box.w = rw;
            box->border_box.w = rw + horiz_pb;
            box->content_box.h = rh;
            if (rw >= 1.0f && rh >= 1.0f) {
                auto svg_img = std::make_shared<Image>();
                Color svg_col = st.svg_fill.transparent() ? st.color : st.svg_fill;
                if (rasterize_svg_node(node, static_cast<int>(std::round(rw)), static_cast<int>(std::round(rh)), svg_col, *svg_img, &fonts))
                    box->image = std::move(svg_img);
            }
        } else if (node->is_element() && (node->tag == "img" || node->tag == "video" || node->tag == "canvas" || node->tag == "iframe")) {
            bool def_h = has_definite_h(st.height, containing_h);
            if (auto img = find_img_for(node)) {
                box->image = std::move(img);
                float ih = static_cast<float>(box->image->height);
                float iw = static_cast<float>(box->image->width);
                if (def_h) {
                    float rh = len(st.height, std::max(0.0f, containing_h), st.font_size);
                    if (st.box_sizing == BoxSizing::BorderBox) rh = std::max(0.0f, rh - vert_pb);
                    if (st.width.is_auto() && !has_forced_w && ih > 0.0f && iw > 0.0f) {
                        float rw = rh * (iw / ih);
                        if (!st.max_width.is_auto()) {
                            float mw = len(st.max_width, containing_w, st.font_size);
                            if (st.box_sizing == BoxSizing::BorderBox) mw = std::max(0.0f, mw - horiz_pb);
                            if (rw > mw) { rw = mw; rh = rw * (ih / iw); }
                        }
                        if (!st.min_width.is_auto()) {
                            float mw = len(st.min_width, containing_w, st.font_size);
                            if (st.box_sizing == BoxSizing::BorderBox) mw = std::max(0.0f, mw - horiz_pb);
                            if (rw < mw) rw = mw;
                        }
                        box->content_box.w = rw;
                        box->border_box.w = rw + horiz_pb;
                    }
                    ih = rh;
                } else if (st.aspect_ratio > 0.0f && content_w > 0.0f) {
                    ih = content_w / st.aspect_ratio;
                } else if (iw > 0.0f && content_w > 0.0f) {
                    ih = content_w * (ih / iw);
                }
                box->content_box.h = ih;
            } else {
                float ah = 0, aw = 0;
                if (def_h) ah = len(st.height, std::max(0.0f, containing_h), st.font_size);
                else if (st.aspect_ratio > 0.0f && content_w > 0.0f) ah = content_w / st.aspect_ratio;
                else if (node->has_attr("height") && parse_float(node->attr("height"), ah)) {
                    if (node->has_attr("width") && parse_float(node->attr("width"), aw) && aw > 0.0f && content_w > 0.0f)
                        ah = content_w * (ah / aw);
                } else if (node->tag == "video" || node->tag == "canvas" || node->tag == "iframe") {
                    // CSS 2.1 §10.3.2 / §10.6.2 default 300x150 intrinsic box for <video>/<canvas>/<iframe>
                    ah = (content_w > 0.0f) ? (content_w * (150.0f / 300.0f)) : 150.0f;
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
                Color bc = node->focused ? Color::rgb(37, 99, 235) : Color::rgb(100, 116, 139);
                box->style.border_top_color = box->style.border_right_color = box->style.border_bottom_color = box->style.border_left_color = bc;
                box->style.border_radius = ascii_ieq(type, "radio") ? 7.0f : 3.0f;
                box->style.border_radius_pct = false;
                box->style.background = node->is_checked() ? Color::rgb(37, 99, 235) : Color::white();
            } else if (node->tag == "select") {
                float lh = st.font_size * st.line_height;
                std::string label = node->selected_option_label();
                if (!label.empty()) {
                    InlineRun r;
                    r.node = node;
                    r.text = std::move(label);
                    r.rect = {content_x, content_y, std::max(10.0f, content_w - 16.0f), lh};
                    r.color = st.color;
                    r.font_size = st.font_size;
                    r.font_family = st.font_family;
                    r.visible = st.visible;
                    box->inline_runs.push_back(std::move(r));
                }
                box->content_box.h = lh;
            } else {
                const bool is_btn = (node->tag == "input" &&
                                     (ascii_ieq(type, "submit") || ascii_ieq(type, "button") || ascii_ieq(type, "reset")));
                const bool is_pw = (node->tag == "input" && ascii_ieq(type, "password"));
                std::string raw_val = node->get_control_value();
                if (is_btn && raw_val.empty()) {
                    if (ascii_ieq(type, "submit")) raw_val = "Submit";
                    else if (ascii_ieq(type, "reset")) raw_val = "Reset";
                }
                const bool showing_placeholder = (!is_btn && raw_val.empty());
                std::string disp_val = showing_placeholder ? std::string(node->attr("placeholder")) : raw_val;
                if (is_pw && !showing_placeholder) {
                    size_t cp = 0;
                    for (unsigned char c : raw_val) if ((c & 0xC0) != 0x80) ++cp;
                    disp_val.assign(cp, '*');
                }
                float lh = st.font_size * st.line_height;
                Color text_col = showing_placeholder ? Color::rgb(148, 163, 184) : st.color;
                if (node->tag == "textarea") {
                    // Split multi-line textarea content on '\n'
                    size_t start = 0;
                    int line_idx = 0;
                    size_t caret_byte = std::min(node->caret_pos, raw_val.size());
                    float caret_x = content_x;
                    float caret_y = content_y;
                    while (true) {
                        size_t nl = disp_val.find('\n', start);
                        size_t end = (nl == std::string::npos) ? disp_val.size() : nl;
                        std::string line = disp_val.substr(start, end - start);
                        float ly = content_y + static_cast<float>(line_idx) * lh;
                        if (!line.empty()) {
                            InlineRun r;
                            r.node = node;
                            r.text = line;
                            r.rect = {content_x, ly, content_w, lh};
                            r.color = text_col;
                            r.font_size = st.font_size;
                            r.font_family = st.font_family;
                            r.visible = st.visible;
                            box->inline_runs.push_back(std::move(r));
                        }
                        if (!showing_placeholder && caret_byte >= start && caret_byte <= end) {
                            std::string prefix = line.substr(0, caret_byte - start);
                            caret_x = content_x + fonts.measure_text(prefix, st.font_family, st.font_size, st.font_weight, st.font_italic);
                            caret_y = ly;
                        }
                        if (nl == std::string::npos) break;
                        start = nl + 1;
                        ++line_idx;
                    }
                    if (node->focused && !node->has_attr("disabled")) {
                        box->has_caret = true;
                        box->caret_rect = {caret_x, caret_y + 1.0f, 1.5f, std::max(10.0f, lh - 2.0f)};
                    }
                    box->content_box.h = std::max(lh * 3.0f, static_cast<float>(line_idx + 1) * lh);
                } else {
                    if (!disp_val.empty()) {
                        InlineRun r;
                        r.node = node;
                        r.text = disp_val;
                        r.rect = {content_x, content_y, content_w, lh};
                        r.color = text_col;
                        r.font_size = st.font_size;
                        r.font_family = st.font_family;
                        r.visible = st.visible;
                        box->inline_runs.push_back(std::move(r));
                    }
                    if (!is_btn && node->focused && !node->has_attr("disabled")) {
                        size_t caret_byte = std::min(node->caret_pos, raw_val.size());
                        std::string prefix;
                        if (is_pw) {
                            size_t cp = 0;
                            for (size_t i = 0; i < caret_byte; ++i)
                                if ((static_cast<unsigned char>(raw_val[i]) & 0xC0) != 0x80) ++cp;
                            prefix.assign(cp, '*');
                        } else {
                            prefix = raw_val.substr(0, caret_byte);
                        }
                        float cx = content_x + fonts.measure_text(prefix, st.font_family, st.font_size, st.font_weight, st.font_italic);
                        box->has_caret = true;
                        box->caret_rect = {cx, content_y + 1.0f, 1.5f, std::max(10.0f, lh - 2.0f)};
                    }
                    box->content_box.h = lh;
                }
            }
        } else if (st.display == Display::Flex || st.display == Display::InlineFlex) {
            layout_flex(*box, content_x, content_y, content_w, child_ch, deferred_out_of_flow);
        } else if (st.display == Display::Grid || st.display == Display::InlineGrid) {
            layout_grid(*box, content_x, content_y, content_w, child_ch, deferred_out_of_flow);
        } else if (st.display == Display::Table) {
            layout_table(*box, content_x, content_y, content_w);
        } else {
            // Block Formatting Context with float: left/right, clear, and inline groups
            float cur_y = content_y;
            float protruding_float_y = content_y;
            std::vector<const Node*> raw_children;
            collect_flow_children(node, raw_children);

            std::vector<const Node*> inline_batch;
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
                cur_y += layout_inline_group(*box, inline_batch, lx, cur_y, avail, child_ch);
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

            if (st.before_style && !is_out_of_flow(*st.before_style) && is_block_level(st.before_style->display)) {
                if (auto pb = layout_pseudo_box(node, *st.before_style, content_w, child_ch, content_x, cur_y, box->dom_order)) {
                    cur_y += pb->mar_t + pb->border_box.h + pb->mar_b;
                    box->children.push_back(std::move(pb));
                }
            }

            for (const Node* ch : raw_children) {
                if (ch->is_element()) {
                    const auto& cst = style_of(ch);
                    if (cst.display == Display::None) continue;
                    if (is_out_of_flow(cst)) {
                        deferred_out_of_flow.push_back(ch);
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
                        auto cbox = layout_element_impl(ch, bw_avail, child_ch, bx_start, cur_y, false, -1.0f, &child_fbot);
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

            if (st.after_style && !is_out_of_flow(*st.after_style) && is_block_level(st.after_style->display)) {
                if (auto pb = layout_pseudo_box(node, *st.after_style, content_w, child_ch, content_x, cur_y, box->dom_order + 1u)) {
                    cur_y += pb->mar_t + pb->border_box.h + pb->mar_b;
                    box->children.push_back(std::move(pb));
                }
            }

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
        }

        if (forced_border_h >= 0.0f) {
            box->content_box.h = std::max(0.0f, forced_border_h - vert_pb);
        } else if (has_definite_h(st.height, containing_h)) {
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

        // Lay out absolute/fixed children AFTER own height/min-height/max-height are finalized (CSS 2.1 §10.1)
        if (!deferred_out_of_flow.empty()) {
            if (st.position != Position::Static) cur_abs_cb = box->border_box;
            layout_out_of_flow(*box, deferred_out_of_flow);
        }
        cur_abs_cb = saved_abs_cb;

        // Out-of-flow ::before / ::after pseudo-elements
        auto place_oof_pseudo = [&](const std::shared_ptr<ComputedStyle>& pst, uint32_t ord) {
            if (!pst || !is_out_of_flow(*pst) || !pst->has_content) return;
            const bool is_fixed = (pst->position == Position::Fixed);
            float ref_x = is_fixed ? 0.0f : box->border_box.x;
            float ref_y = is_fixed ? 0.0f : box->border_box.y;
            float ref_w = is_fixed ? vw : box->border_box.w;
            float ref_h = is_fixed ? vh : std::max(box->border_box.h, 1.0f);
            float tw = ref_w;
            if (!pst->left.is_auto() && !pst->right.is_auto() && pst->width.is_auto())
                tw = std::max(0.0f, ref_w - len(pst->left, ref_w, pst->font_size) - len(pst->right, ref_w, pst->font_size));
            auto pb = layout_pseudo_box(node, *pst, tw, ref_h, ref_x, ref_y, ord);
            if (!pb) return;
            if (!pst->top.is_auto() && !pst->bottom.is_auto() && pst->height.is_auto()) {
                float th = std::max(0.0f, ref_h - len(pst->top, ref_h, pst->font_size) - len(pst->bottom, ref_h, pst->font_size));
                float vpb = pb->pad_t + pb->pad_b + pst->border_top + pst->border_bottom;
                pb->border_box.h = th;
                pb->content_box.h = std::max(0.0f, th - vpb);
            }
            float nx = pb->border_box.x, ny = pb->border_box.y;
            if (!pst->left.is_auto()) nx = ref_x + len(pst->left, ref_w, pst->font_size) + pb->mar_l;
            else if (!pst->right.is_auto()) nx = ref_x + ref_w - len(pst->right, ref_w, pst->font_size) - pb->border_box.w - pb->mar_r;
            if (!pst->top.is_auto()) ny = ref_y + len(pst->top, ref_h, pst->font_size) + pb->mar_t;
            else if (!pst->bottom.is_auto()) ny = ref_y + ref_h - len(pst->bottom, ref_h, pst->font_size) - pb->border_box.h - pb->mar_b;
            offset_tree(*pb, nx - pb->border_box.x, ny - pb->border_box.y);
            box->children.push_back(std::move(pb));
        };
        place_oof_pseudo(st.before_style, box->dom_order);
        place_oof_pseudo(st.after_style, box->dom_order + 1u);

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

    // CSS Transforms L1: apply translate(x, y) after all parent positioning is finalized
    // so absolute/fixed/flex/grid offset_tree() never clobbers transform offsets.
    void apply_transforms(LayoutBox& box) const {
        const auto& st = box.style;
        if (st.translate_x.value != 0.0f || st.translate_x.calc_pct != 0.0f ||
            st.translate_y.value != 0.0f || st.translate_y.calc_pct != 0.0f) {
            float tx = len(st.translate_x, box.border_box.w, st.font_size);
            float ty = len(st.translate_y, box.border_box.h, st.font_size);
            offset_tree(box, tx, ty);
        }
        if (std::fabs(st.scale_x - 1.0f) > 1e-3f || std::fabs(st.scale_y - 1.0f) > 1e-3f) {
            float sx = std::max(0.0f, st.scale_x);
            float sy = std::max(0.0f, st.scale_y);
            float cx = box.border_box.x + box.border_box.w * 0.5f;
            float cy = box.border_box.y + box.border_box.h * 0.5f;
            float nw = box.border_box.w * sx, nh = box.border_box.h * sy;
            box.border_box = {cx - nw * 0.5f, cy - nh * 0.5f, nw, nh};
            float cw = box.content_box.w * sx, ch = box.content_box.h * sy;
            box.content_box = {cx - cw * 0.5f, cy - ch * 0.5f, cw, ch};
        }
        for (auto& ch : box.children) apply_transforms(*ch);
    }

    // CSS Positioned Layout L3 §3.4: compute vertical scroll clamping bounds for position: sticky boxes
    void compute_sticky_bounds(LayoutBox& box, const LayoutBox* parent) const {
        if (box.style.position == Position::Sticky && !box.style.top.is_auto()) {
            box.is_sticky = true;
            box.sticky_top = len(box.style.top, vh, box.style.font_size);
            box.sticky_min_y = box.border_box.y;
            float parent_bot = parent ? (parent->content_box.y + parent->content_box.h) : box.border_box.y + box.border_box.h;
            box.sticky_max_y = std::max(box.border_box.y, parent_bot - box.border_box.h);
        }
        for (auto& ch : box.children) compute_sticky_bounds(*ch, &box);
    }

    float forced_width_clamp(float w, const ComputedStyle& st, float ref) const {
        float hpb = (st.box_sizing == BoxSizing::ContentBox)
            ? (std::max(0.0f, len(st.padding.left, ref, st.font_size)) +
               std::max(0.0f, len(st.padding.right, ref, st.font_size)) +
               st.border_left + st.border_right)
            : 0.0f;
        if (!st.min_width.is_auto()) w = std::max(w, len(st.min_width, ref, st.font_size) + hpb);
        if (!st.max_width.is_auto()) w = std::min(w, len(st.max_width, ref, st.font_size) + hpb);
        return w;
    }
};

} // namespace

const Node* LayoutBox::hit_test(float px, float py) const {
    if (style.visually_hidden) return nullptr;
    // Respect overflow clipping: descendants outside a clipped container cannot receive pointer hits.
    if (style.overflow != Overflow::Visible && !border_box.contains(px, py)) return nullptr;

    // Test children in reverse CSS stacking/paint order:
    // highest z-index positioned boxes first, then non-positioned, then negative z-index,
    // breaking ties by reverse DOM/child order (later painted on top).
    auto layer_rank = [](const LayoutBox* b) -> int {
        const bool pos = (b->style.position != Position::Static);
        if (pos && !b->style.z_index_auto) {
            return (b->style.z_index < 0) ? -1 : 2;
        }
        return pos ? 1 : 0;
    };
    std::vector<size_t> order(children.size());
    for (size_t i = 0; i < children.size(); ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        const LayoutBox* ba = children[a].get();
        const LayoutBox* bb = children[b].get();
        int ra = layer_rank(ba), rb = layer_rank(bb);
        if (ra != rb) return ra > rb;
        if (ra == 2 || ra == -1) {
            if (ba->style.z_index != bb->style.z_index) return ba->style.z_index > bb->style.z_index;
        }
        return a > b;
    });
    for (size_t idx : order) {
        if (const Node* hit = children[idx]->hit_test(px, py)) return hit;
    }

    if (!style.visible || style.pointer_events_none) return nullptr;
    for (size_t i = inline_runs.size(); i-- > 0;) {
        if (inline_runs[i].rect.contains(px, py)) return inline_runs[i].node;
    }
    if (border_box.contains(px, py)) return node;
    return nullptr;
}

const LayoutBox* LayoutBox::find_box(const Node* target) const {
    if (!target) return nullptr;
    if (node == target) return this;
    for (const auto& ch : children) {
        if (const LayoutBox* found = ch->find_box(target)) return found;
    }
    return nullptr;
}

std::unique_ptr<LayoutBox> compute_layout(const Document& doc,
                                          const StyleMap& styles,
                                          FontEngine& fonts,
                                          const ImageCache& images,
                                          float viewport_w,
                                          float viewport_h) {
    LayoutCtx ctx{styles, fonts, images, viewport_w, viewport_h, 16.0f, Rect{0.0f, 0.0f, viewport_w, viewport_h}, {}};
    Node* root_elem = doc.document_element();
    if (!root_elem) return nullptr;

    uint32_t next_ord = 1;
    std::function<void(const Node*)> assign_order = [&](const Node* n) {
        if (!n) return;
        ctx.dom_order[n] = next_ord;
        next_ord += 2;
        if (n->shadow_root) {
            for (const auto& ch : n->shadow_root->children) assign_order(ch.get());
        }
        for (const auto& ch : n->children) assign_order(ch.get());
    };
    assign_order(root_elem);

    ctx.root_font = ctx.style_of(root_elem).font_size;
    auto root_box = ctx.layout_element(root_elem, viewport_w, viewport_h, 0.0f, 0.0f, false);
    if (root_box) {
        if (root_box->border_box.h < viewport_h) {
            root_box->border_box.h = viewport_h;
            root_box->content_box.h = std::max(root_box->content_box.h, viewport_h);
        }
        ctx.apply_transforms(*root_box);
        ctx.compute_sticky_bounds(*root_box, nullptr);
    }
    return root_box;
}

} // namespace brwsr
