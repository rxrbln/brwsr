// Extents of display list commands and groups, shared by the renderers and the tile cache
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/display_index.h"
#include "gfx/layer_ops.h"
#include "gfx/shape_math.h"

#include <algorithm>
#include <cmath>

namespace brwsr {

Rect rect_union(const Rect& a, const Rect& b) {
    if (a.empty()) return b;
    if (b.empty()) return a;
    const float x0 = std::min(a.x, b.x), y0 = std::min(a.y, b.y);
    const float x1 = std::max(a.x + a.w, b.x + b.w), y1 = std::max(a.y + a.h, b.y + b.h);
    return {x0, y0, x1 - x0, y1 - y0};
}

Rect rect_transform(const float m[6], const Rect& r) {
    const float xs[2] = {r.x, r.x + r.w};
    const float ys[2] = {r.y, r.y + r.h};
    float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
    for (int i = 0; i < 4; ++i) {
        const float px = xs[i & 1], py = ys[i >> 1];
        const float x = m[0] * px + m[2] * py + m[4];
        const float y = m[1] * px + m[3] * py + m[5];
        if (i == 0) { x0 = x1 = x; y0 = y1 = y; continue; }
        x0 = std::min(x0, x); x1 = std::max(x1, x);
        y0 = std::min(y0, y); y1 = std::max(y1, y);
    }
    return {x0, y0, x1 - x0, y1 - y0};
}

Rect cmd_ink_bounds(const DrawCmd& cmd) {
    auto grown = [&](float px, float py) -> Rect {
        return {cmd.rect.x - px, cmd.rect.y - py, cmd.rect.w + px * 2.0f, cmd.rect.h + py * 2.0f};
    };
    switch (cmd.op) {
    case DrawOp::FillRect:
    case DrawOp::BorderRect:
    case DrawOp::Gradient:
    case DrawOp::Image:
    case DrawOp::Backdrop:
        return cmd.rect.empty() ? Rect{} : grown(1.0f, 1.0f);
    case DrawOp::ShadowRect: {
        if (cmd.shadow_inset) return cmd.rect.empty() ? Rect{} : grown(1.0f, 1.0f);
        const float pad = shadow_extent(cmd.blur) + 1.0f;
        return grown(pad, pad);
    }
    case DrawOp::Text:
        if (cmd.text.empty()) return {};
        return grown(std::max(4.0f, cmd.font_size * 0.5f), std::max(8.0f, cmd.font_size * 0.75f) + 4.0f);
    case DrawOp::PushClip:
    case DrawOp::PopClip:
    case DrawOp::PushTransform:
    case DrawOp::PopTransform:
    case DrawOp::PushLayer:
    case DrawOp::PopLayer:
    case DrawOp::PushMove:
    case DrawOp::PopMove:
        break;
    }
    return {};
}

void DisplayIndex::build(const std::vector<DrawCmd>& cmds) {
    _groups.clear();
    struct Open {
        size_t group;
        size_t clip_base;
    };
    std::vector<Open> open;
    std::vector<Rect> clips;
    size_t clip_base = 0;

    auto add_font = [](GroupInfo& g, float size) {
        if (!(size > 0.0f)) return;
        g.min_font = g.max_font > 0.0f ? std::min(g.min_font, size) : size;
        g.max_font = std::max(g.max_font, size);
    };

    auto close = [&](size_t end) {
        const Open o = open.back();
        open.pop_back();
        GroupInfo& g = _groups[o.group];
        g.end = end;
        clips.resize(clip_base);
        clip_base = o.clip_base;
        if (open.empty() || (cmds[g.start].layer && cmds[g.start].layer->composite == LayerComposite::DstIn)) return;
        // A <filter> also draws where its box has no content
        if (cmds[g.start].layer && has_svg_filter(cmds[g.start].layer->filters)) g.content = rect_union(g.content, cmds[g.start].rect);
        const Planar& m = cmds[g.start].transform; // identity for layers
        Rect r = m.bounds(g.content);
        if (cmds[g.start].layer && !r.empty()) {
            const float o = filter_outset(cmds[g.start].layer->filters);
            r = {r.x - o, r.y - o, r.w + o * 2.0f, r.h + o * 2.0f};
        }
        if (clips.size() > clip_base) r = rect_intersect(r, clips.back());
        GroupInfo& parent = _groups[open.back().group];
        parent.content = rect_union(parent.content, r);
        const float s = m.stretch(g.content);
        add_font(parent, g.min_font * s);
        add_font(parent, g.max_font * s);
    };

    for (size_t i = 0; i < cmds.size(); ++i) {
        const DrawCmd& cmd = cmds[i];
        if (cmd.op == DrawOp::PushTransform || cmd.op == DrawOp::PushLayer) {
            open.push_back({_groups.size(), clip_base});
            clip_base = clips.size();
            _groups.push_back({i, cmds.size(), {}, 0.0f, 0.0f});
            continue;
        }
        if (open.empty()) continue;
        switch (cmd.op) {
        case DrawOp::PopTransform:
        case DrawOp::PopLayer:
            close(i);
            break;
        case DrawOp::PushClip:
            clips.push_back(clips.size() > clip_base ? rect_intersect(clips.back(), cmd.rect) : cmd.rect);
            break;
        case DrawOp::PopClip:
            if (clips.size() > clip_base) clips.pop_back();
            break;
        default: {
            GroupInfo& g = _groups[open.back().group];
            Rect r = cmd_ink_bounds(cmd);
            if (clips.size() > clip_base) r = rect_intersect(r, clips.back());
            g.content = rect_union(g.content, r);
            if (cmd.op == DrawOp::Text) add_font(g, cmd.font_size);
            break;
        }
        }
    }
    while (!open.empty()) close(cmds.size());
}

const GroupInfo* DisplayIndex::group_at(size_t cmd_index) const {
    auto it = std::lower_bound(_groups.begin(), _groups.end(), cmd_index,
                               [](const GroupInfo& g, size_t i) { return g.start < i; });
    return (it != _groups.end() && it->start == cmd_index) ? &*it : nullptr;
}

} // namespace brwsr
