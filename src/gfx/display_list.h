// Backend-agnostic flat DisplayList for GPU OpenGL and Software 2D rasterizers
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/color.h"
#include "css/style.h"
#include "gfx/image.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace brwsr {

struct Rect {
    float x = 0, y = 0, w = 0, h = 0;

    bool empty() const { return w <= 0.0f || h <= 0.0f; }
    bool contains(float px, float py) const {
        return px >= x && py >= y && px < x + w && py < y + h;
    }
};

enum class DrawOp : uint8_t {
    FillRect,
    BorderRect,
    ShadowRect,
    Text,
    Image,
    PushClip,
    PopClip,
};

struct DrawCmd {
    DrawOp op = DrawOp::FillRect;
    Rect   rect;
    Color  color;
    float  radius = 0.0f;
    float  opacity = 1.0f;

    // Border widths & side colors
    float  bt = 0, br = 0, bb = 0, bl = 0;
    Color  ct, cr, cb, cl;

    // Shadow params
    float  blur = 0.0f;

    // Text params
    std::string text;
    float       font_size = 16.0f;
    int         font_weight = 400;
    bool        font_italic = false;
    FontFamily  font_family = FontFamily::Sans;
    bool        underline = false;
    bool        line_through = false;

    // Image payload
    std::shared_ptr<Image> image;
    ObjectFit object_fit = ObjectFit::Fill;
    bool      filter_invert = false;
};

struct DisplayList {
    Color clear_color = Color::white();
    uint64_t generation = 0;       // bumped whenever document content changes (not on scroll)
    float content_height = 0.0f;   // total scrollable document height in px
    std::vector<DrawCmd> cmds;       // scrollable document commands (document-space Y)
    std::vector<DrawCmd> fixed_cmds; // position:fixed overlay commands (viewport-space Y)
    std::vector<DrawCmd> chrome_cmds; // browser UI chrome commands (window-space Y)

    void clear() {
        cmds.clear();
        fixed_cmds.clear();
        chrome_cmds.clear();
    }
    void fill_rect(Rect r, Color c, float radius = 0.0f, float opacity = 1.0f) {
        fill_rect_into(cmds, r, c, radius, opacity);
    }
    void push_clip(Rect r) { push_clip_into(cmds, r); }
    void pop_clip() { pop_clip_into(cmds); }

    static void fill_rect_into(std::vector<DrawCmd>& dst, Rect r, Color c, float radius = 0.0f, float opacity = 1.0f) {
        if (c.transparent() || r.empty() || opacity <= 0.0f) return;
        DrawCmd cmd;
        cmd.op = DrawOp::FillRect;
        cmd.rect = r;
        cmd.color = c;
        cmd.radius = radius;
        cmd.opacity = opacity;
        dst.push_back(std::move(cmd));
    }
    static void push_clip_into(std::vector<DrawCmd>& dst, Rect r) {
        DrawCmd cmd;
        cmd.op = DrawOp::PushClip;
        cmd.rect = r;
        dst.push_back(std::move(cmd));
    }
    static void pop_clip_into(std::vector<DrawCmd>& dst) {
        DrawCmd cmd;
        cmd.op = DrawOp::PopClip;
        dst.push_back(std::move(cmd));
    }
};

} // namespace brwsr
