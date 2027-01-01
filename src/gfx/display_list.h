// Backend-agnostic flat DisplayList for GPU OpenGL and Software 2D rasterizers
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/color.h"
#include "css/style.h"
#include "gfx/font.h"
#include "gfx/image.h"
#include "gfx/matrix.h"

#include <algorithm>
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
    bool operator==(const Rect&) const = default;
};

enum class DrawOp : uint8_t {
    FillRect,
    BorderRect,
    ShadowRect,
    Backdrop, // `layer` has the filters, without one it is a blur
    Gradient,
    Text,
    Image,
    PushClip,
    PopClip,
    PushTransform,
    PopTransform,
    PushLayer,
    PopLayer,
    PushMove, // around a box that does not scroll along, only until split_moving_layers()
    PopMove,
};

static constexpr int kMaxGpuGradientStops = 16; // more of them are drawn from an image

struct GpuGradientStop {
    Color color;
    float position = 0.0f; // normalized stop position (typically 0..1)
};

enum class GpuGradientKind : uint8_t {
    Linear = 0,
    Radial = 1,
    Conic  = 2,
};

struct GpuGradientParams {
    GpuGradientKind kind = GpuGradientKind::Linear;
    bool            repeating = false;
    // Rect-local pixel coordinates (origin at top-left of destination rect):
    //   Linear: (x0, y0) -> (x1, y1) gradient line
    //   Radial: center (x0, y0), ellipse radii (x1, y1)
    //   Conic:  center (x0, y0), x1 = start angle in radians (0 = 12 o'clock, clockwise)
    float           x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
    std::vector<GpuGradientStop> stops; // positions go up
    CornerRadii     radii{};
    float           opacity = 1.0f;
};

enum class ClipShape : uint8_t {
    Rect,
    Circle,
    Ellipse,
    Polygon,
};

struct ClipGeo {
    ClipShape shape = ClipShape::Rect;
    float cx = 0.0f, cy = 0.0f, rx = 0.0f, ry = 0.0f;
    std::vector<std::pair<float, float>> poly;
    bool even_odd = false;
};

// How a layer meets what its group has painted so far. DstIn and SrcOut also act where the layer is empty.
enum class LayerComposite : uint8_t { SrcOver, DstIn, SrcOut, Xor };

// Effects applied to the content between PushLayer and PopLayer as a whole.
struct LayerParams {
    float      opacity = 1.0f;
    BlendMode  blend = BlendMode::Normal;
    FilterList filters; // run before opacity and blending
    LayerComposite composite = LayerComposite::SrcOver; // others only inside of another layer
    bool       luminance = false; // the brightness becomes the alpha

    bool covers_group() const { return composite == LayerComposite::DstIn || composite == LayerComposite::SrcOut; }
};

struct DrawCmd {
    DrawOp op = DrawOp::FillRect;
    Rect   rect;
    Color  color;
    float  radius = 0.0f;
    CornerRadii radii{};
    float  opacity = 1.0f;

    CornerRadii effective_radii() const {
        return radii.any() ? radii : CornerRadii::uniform(radius);
    }

    // Border widths, side colors, and style
    float       bt = 0, br = 0, bb = 0, bl = 0;
    Color       ct, cr, cb, cl;
    BorderStyle border_style = BorderStyle::Solid;

    // Shadow params
    float  blur = 0.0f; // of a shadow twice the standard deviation, of a backdrop the deviation itself
    float  shadow_dx = 0.0f;
    float  shadow_dy = 0.0f;
    float  shadow_spread = 0.0f;
    bool   shadow_inset = false;
    Rect        shadow_cut;       // an outset shadow is not painted in here
    CornerRadii shadow_cut_radii;

    // Text params
    std::string text;
    float       font_size = 16.0f;
    int         font_weight = 400;
    bool        font_italic = false;
    FontFamily  font_family = FontFamily::Sans;
    std::shared_ptr<const FontFamilyList> font_families;
    uint64_t    font_key = 0; // FontEngine::font_cache_key(): another one when a web font came
    TextFlow    flow;
    float       letter_spacing = 0.0f, word_spacing = 0.0f;
    TextSpacing spacing() const { return {letter_spacing, word_spacing}; }
    float       stroke = 0.0f; // the outline of this width only; build_display_list() makes a picture of it
    TextLines   lines;

    // Image payload
    std::shared_ptr<Image> image;
    Rect      object; // where the whole picture would be, if not just in `rect`
    float     filter_invert = 0.0f;
    float     filter_brightness = 1.0f;
    float     filter_grayscale = 0.0f;
    // Tiled images: `rect` is the painted area and `tile` one image cell, repeated along these axes.
    Rect      tile;
    bool      repeat_x = false;
    bool      repeat_y = false;

    // Optional geometric clip shape for PushClip (circle, ellipse, polygon)
    std::shared_ptr<const ClipGeo> clip_geo;

    // Effects for DrawOp::PushLayer
    std::shared_ptr<const LayerParams> layer;

    // Optional analytical gradient payload for DrawOp::Gradient
    std::shared_ptr<const GpuGradientParams> gradient;

    Planar    transform; // for PushTransform, in document coordinates
};

// One axis of a position: sticky box, CSS Positioned Layout 3 §3.4
struct StickyRange {
    static constexpr float kNone = 1e9f;
    float orig = 0.0f;                  // in the flow
    float near = -kNone, far = kNone;   // least and greatest distance from the start of the view, by top and bottom
    float min = 0.0f, max = 0.0f;       // in the containing block
    bool  operator==(const StickyRange&) const = default;
    bool  sticks() const { return near > -kNone || far < kNone; }
    float at(float scroll) const { return std::min(std::max(std::max(std::min(orig, scroll + far), min), scroll + near), max); }
};

// A part of the page above its first commands: a fixed or sticky box, or what scrolls and covers one
// Something in the page that changes from frame to frame: by its opacity or filters, its place too, or also its size or angle
enum class OwnKind : uint8_t { None, Plain, Moves, Scales };

struct MovingLayer {
    StickyRange y;           // document space
    bool  has_clip = false;  // true if enclosed by an ancestor overflow clip
    Rect  clip_rect;         // enclosing overflow clip in document coordinates
    bool  fixed = false;
    OwnKind own = OwnKind::None;
    std::vector<DrawCmd> cmds;

    float shift(float scroll) const { return fixed ? 0.0f : y.at(scroll) - y.orig - scroll; }
};

struct DisplayList {
    Color clear_color = Color::white();
    uint64_t generation = 0;       // bumped whenever document content changes (not on scroll)
    float content_height = 0.0f;   // total scrollable document height in px
    std::vector<DrawCmd> cmds;       // scrollable document commands (document-space Y)
    std::vector<MovingLayer> layers; // above them, in the order of painting
    std::vector<DrawCmd> chrome_cmds; // browser UI chrome commands (window-space Y)

    // For what is drawn on top of all that scrolls
    std::vector<DrawCmd>& top_cmds() {
        for (size_t i = layers.size(); i-- > 0;)
            if (!layers[i].fixed && !layers[i].y.sticks()) return layers[i].cmds;
        return cmds;
    }

    void clear() {
        cmds.clear();
        layers.clear();
        chrome_cmds.clear();
    }
    void fill_rect(Rect r, Color c, float radius = 0.0f, float opacity = 1.0f) {
        fill_rect_into(cmds, r, c, radius, opacity);
    }
    void push_clip(Rect r, float radius = 0.0f) { push_clip_into(cmds, r, radius); }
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
    static void fill_rect_into(std::vector<DrawCmd>& dst, Rect r, Color c, CornerRadii radii, float opacity = 1.0f) {
        if (c.transparent() || r.empty() || opacity <= 0.0f) return;
        DrawCmd cmd;
        cmd.op = DrawOp::FillRect;
        cmd.rect = r;
        cmd.color = c;
        cmd.radii = radii;
        cmd.opacity = opacity;
        dst.push_back(std::move(cmd));
    }
    static void push_clip_into(std::vector<DrawCmd>& dst, Rect r, float radius = 0.0f) {
        DrawCmd cmd;
        cmd.op = DrawOp::PushClip;
        cmd.rect = r;
        cmd.radius = radius;
        dst.push_back(std::move(cmd));
    }
    static void push_clip_into(std::vector<DrawCmd>& dst, Rect r, CornerRadii radii) {
        DrawCmd cmd;
        cmd.op = DrawOp::PushClip;
        cmd.rect = r;
        cmd.radii = radii;
        dst.push_back(std::move(cmd));
    }
    static void push_clip_geo_into(std::vector<DrawCmd>& dst, Rect bounds, std::shared_ptr<const ClipGeo> geo) {
        DrawCmd cmd;
        cmd.op = DrawOp::PushClip;
        cmd.rect = bounds;
        cmd.clip_geo = std::move(geo);
        dst.push_back(std::move(cmd));
    }
    static void pop_clip_into(std::vector<DrawCmd>& dst) {
        DrawCmd cmd;
        cmd.op = DrawOp::PopClip;
        dst.push_back(std::move(cmd));
    }
    static void push_transform_into(std::vector<DrawCmd>& dst, const Planar& m, Rect bounds = {}) {
        DrawCmd cmd;
        cmd.op = DrawOp::PushTransform;
        cmd.rect = bounds;
        cmd.transform = m;
        dst.push_back(std::move(cmd));
    }
    static void pop_transform_into(std::vector<DrawCmd>& dst) {
        DrawCmd cmd;
        cmd.op = DrawOp::PopTransform;
        dst.push_back(std::move(cmd));
    }
    static DrawCmd push_layer_cmd(std::shared_ptr<const LayerParams> params) {
        DrawCmd cmd;
        cmd.op = DrawOp::PushLayer;
        cmd.layer = std::move(params);
        return cmd;
    }
    static void pop_layer_into(std::vector<DrawCmd>& dst) {
        DrawCmd cmd;
        cmd.op = DrawOp::PopLayer;
        dst.push_back(std::move(cmd));
    }
};

} // namespace brwsr
