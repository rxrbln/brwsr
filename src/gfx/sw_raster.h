// Fast antialiased software 2D DisplayList rasterizer (RGBA8 framebuffer)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "gfx/display_index.h"
#include "gfx/display_list.h"
#include "gfx/font.h"
#include "gfx/path_raster.h"
#include "gfx/tile_cache.h"

#include <cstdint>
#include <vector>

namespace brwsr {

// Premultiplied pixels of a layer. (x, y) is the position of the first pixel
// in the scaled coordinates of the group's commands.
struct LayerBitmap {
    int x = 0, y = 0, w = 0, h = 0;
    std::vector<uint8_t> rgba;
};

// The gradient of a DrawOp::Gradient command as an image of its own.
std::shared_ptr<Image> rasterize_gradient(const DrawCmd& cmd, int w, int h);

// Pixels [x0, x1) of row y that a clip with round corners or another shape hides, or shows in part: left is 0 to 254.
struct ClipRun {
    int     y = 0, x0 = 0, x1 = 0;
    uint8_t left = 0;
};
// `box` and `radii` are in pixels, the points of `geo` become so by the scale and the shifts.
std::vector<ClipRun> clip_runs(const Rect& box, const CornerRadii& radii, const ClipGeo* geo, float scale, float shift_x, float shift_y, const PixelRect& area);

class SoftwareRenderer {
public:
    void resize(int width, int height);
    void render(const DisplayList& dl, FontEngine& fonts, float scroll_y = 0.0f);
    void render_tiled(TileCache& cache, const DisplayList& dl, FontEngine& fonts,
                      float scroll_y, float chrome_y, int scroll_dir = 1);
    void render_tiled(TileCache& cache, const DisplayList& dl, FontEngine& fonts,
                      const ViewTransform& vt,
                      const std::vector<DrawCmd>* chrome_override = nullptr);
    // Without `fonts` it draws no text
    static void render_band(const DisplayList& dl, FontEngine* fonts,
                            uint8_t* dst_rgba, int dst_w, int dst_h, float origin_y,
                            float scale = 1.0f);
    // Paints only the pixels in `area` of a `dst_w` wide buffer whose origin is at (-shift_x, -shift_y).
    static void render_area(const DisplayList& dl, const DisplayIndex& index, FontEngine& fonts,
                            uint8_t* dst_rgba, int dst_w, const PixelRect& area,
                            float shift_x, float shift_y, float scale);
    // Paints the sticky, fixed and chrome commands of a tiled frame. Window units are `px_scale` pixels.
    static void render_overlays(const DisplayList& dl, FontEngine& fonts, const ViewTransform& vt,
                                const std::vector<DrawCmd>& chrome, uint8_t* dst_rgba, int dst_w, int dst_h,
                                float px_scale = 1.0f);
    // One of those layers, and the chrome, alone
    static void render_moving_layer(const MovingLayer& layer, FontEngine& fonts, const ViewTransform& vt,
                                    uint8_t* dst_rgba, int dst_w, int dst_h, float px_scale = 1.0f);
    static void render_window_cmds(const std::vector<DrawCmd>& cmds, FontEngine& fonts,
                                   uint8_t* dst_rgba, int dst_w, int dst_h, float px_scale = 1.0f);
    // Draws the layer starting at command `push` with its filters, but without its opacity and blend
    // mode. The result covers `visible`, which is in command coordinates.
    static bool render_layer(const std::vector<DrawCmd>& cmds, const DisplayIndex& index, size_t push,
                             FontEngine& fonts, float scale, const Rect& visible, LayerBitmap& out, bool filters = true);

    int width() const { return _w; }
    int height() const { return _h; }
    std::shared_ptr<Image> image() const; // what is drawn, not premultiplied
    const uint8_t* pixels() const { return _fb.empty() ? nullptr : _fb.data(); }
    uint8_t* pixels() { return _fb.empty() ? nullptr : _fb.data(); }

private:
    void ensure_fb();
    int _w = 0, _h = 0;
    std::vector<uint8_t> _fb; // RGBA8, _w * _h * 4
};

} // namespace brwsr
