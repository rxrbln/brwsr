// LayoutBox tree to DisplayList painter implementation
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/paint.h"

#include <algorithm>

namespace brwsr {

namespace {

void paint_box(const LayoutBox& box, DisplayList& out, float offset_y, float inherited_opacity) {
    const auto& st = box.style;
    if (st.visually_hidden) return;
    const float op = inherited_opacity * st.opacity;
    if (op <= 0.0f) return;

    const float oy = (st.position == Position::Fixed) ? 0.0f : offset_y;
    Rect bb = box.border_box;
    bb.y += oy;
    Rect cb = box.content_box;
    cb.y += oy;

    float radius = st.border_radius_pct
        ? (std::min(bb.w, bb.h) * (st.border_radius * 0.01f))
        : st.border_radius;

    if (st.visible) {
        // 1. Box shadow
        if (st.shadow.present && !st.shadow.color.transparent()) {
            DrawCmd cmd;
            cmd.op = DrawOp::ShadowRect;
            cmd.rect = {bb.x + st.shadow.offset_x - st.shadow.spread,
                        bb.y + st.shadow.offset_y - st.shadow.spread,
                        bb.w + st.shadow.spread * 2.0f,
                        bb.h + st.shadow.spread * 2.0f};
            cmd.color = st.shadow.color;
            cmd.radius = radius;
            cmd.blur = st.shadow.blur;
            cmd.opacity = op;
            out.cmds.push_back(std::move(cmd));
        }

        // 2. Background color & background-image
        if (!st.background.transparent()) {
            out.fill_rect(bb, st.background, radius, op);
        }
        if (box.bg_image && box.bg_image->valid()) {
            DrawCmd cmd;
            cmd.op = DrawOp::Image;
            cmd.rect = bb;
            cmd.image = box.bg_image;
            cmd.opacity = op;
            cmd.radius = radius;
            out.cmds.push_back(std::move(cmd));
        }

        // 3. Borders
        if (st.border_top > 0 || st.border_right > 0 || st.border_bottom > 0 || st.border_left > 0) {
            DrawCmd cmd;
            cmd.op = DrawOp::BorderRect;
            cmd.rect = bb;
            cmd.radius = radius;
            cmd.opacity = op;
            cmd.bt = st.border_top; cmd.br = st.border_right;
            cmd.bb = st.border_bottom; cmd.bl = st.border_left;
            cmd.ct = st.border_top_color; cmd.cr = st.border_right_color;
            cmd.cb = st.border_bottom_color; cmd.cl = st.border_left_color;
            out.cmds.push_back(std::move(cmd));
        }
    }

    // 4. Optional clipping
    const bool clip = (st.overflow == Overflow::Hidden || st.overflow == Overflow::Scroll || st.overflow == Overflow::Auto);
    if (clip) out.push_clip(bb);

    // 5. Image / inline SVG payload
    if (st.visible && box.image && box.image->valid()) {
        DrawCmd cmd;
        cmd.op = DrawOp::Image;
        cmd.rect = cb;
        cmd.image = box.image;
        cmd.object_fit = st.object_fit;
        cmd.opacity = op;
        cmd.radius = radius;
        out.cmds.push_back(std::move(cmd));
    }

    // 6. Inline text runs
    for (const auto& run : box.inline_runs) {
        if (!run.visible) continue;
        Rect rr = run.rect;
        rr.y += oy;
        if (!run.background.transparent()) {
            out.fill_rect(rr, run.background, run.border_radius, op);
        }
        DrawCmd cmd;
        cmd.op = DrawOp::Text;
        cmd.rect = {rr.x + run.pad_x, rr.y + run.pad_y, rr.w - run.pad_x * 2.0f, rr.h - run.pad_y * 2.0f};
        cmd.text = run.text;
        cmd.color = run.color;
        cmd.font_size = run.font_size;
        cmd.font_weight = run.font_weight;
        cmd.font_italic = run.font_italic;
        cmd.font_family = run.font_family;
        cmd.underline = run.underline;
        cmd.line_through = run.line_through;
        cmd.opacity = op;
        out.cmds.push_back(std::move(cmd));
    }

    // 7. Children sorted stably by z-index, with positioned boxes above non-positioned at z=0 (CSS 2.1 App. E)
    std::vector<const LayoutBox*> sorted;
    sorted.reserve(box.children.size());
    for (const auto& ch : box.children) sorted.push_back(ch.get());
    std::stable_sort(sorted.begin(), sorted.end(), [](const LayoutBox* a, const LayoutBox* b) {
        if (a->style.z_index != b->style.z_index) return a->style.z_index < b->style.z_index;
        bool pa = (a->style.position != Position::Static);
        bool pb = (b->style.position != Position::Static);
        return (!pa && pb);
    });
    for (const LayoutBox* ch : sorted) paint_box(*ch, out, offset_y, op);

    if (clip) out.pop_clip();
}

} // namespace

void build_display_list(const LayoutBox* root, DisplayList& out, float scroll_y, float chrome_y) {
    if (!root) return;
    Color clear = root->style.background;
    if (clear.transparent()) {
        for (const auto& ch : root->children) {
            if (ch->node && ch->node->tag == "body" && !ch->style.background.transparent()) {
                clear = ch->style.background;
                break;
            }
        }
    }
    if (clear.transparent()) clear = Color::white();
    out.clear_color = clear;

    paint_box(*root, out, chrome_y - scroll_y, 1.0f);
}

} // namespace brwsr
