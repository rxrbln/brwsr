// Fast antialiased software 2D DisplayList rasterizer (RGBA8 framebuffer)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "gfx/display_list.h"
#include "gfx/font.h"
#include "gfx/tile_cache.h"

#include <cstdint>
#include <vector>

namespace brwsr {

class SoftwareRenderer {
public:
    void resize(int width, int height);
    void render(const DisplayList& dl, FontEngine& fonts);
    void render_tiled(TileCache& cache, const DisplayList& dl, FontEngine& fonts,
                      float scroll_y, float chrome_y, int scroll_dir = 1);
    void render_tiled(TileCache& cache, const DisplayList& dl, FontEngine& fonts,
                      const ViewTransform& vt,
                      const std::vector<DrawCmd>* chrome_override = nullptr);
    static void render_band(const DisplayList& dl, FontEngine& fonts,
                            uint8_t* dst_rgba, int dst_w, int dst_h, float origin_y,
                            float scale = 1.0f);

    int width() const { return _w; }
    int height() const { return _h; }
    const uint8_t* pixels() const { return _fb.empty() ? nullptr : _fb.data(); }
    uint8_t* pixels() { return _fb.empty() ? nullptr : _fb.data(); }

private:
    void ensure_fb();
    int _w = 0, _h = 0;
    std::vector<uint8_t> _fb; // RGBA8, _w * _h * 4
};

} // namespace brwsr
