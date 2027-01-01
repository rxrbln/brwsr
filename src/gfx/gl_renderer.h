// GPU-accelerated OpenGL compositor/renderer (Linux OpenGL + krnl libGL)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "gfx/display_list.h"
#include "gfx/font.h"
#include "gfx/tile_cache.h"

#include <cstdint>
#include <memory>

namespace brwsr {

class GlRenderer {
public:
    GlRenderer();
    ~GlRenderer();

    GlRenderer(const GlRenderer&) = delete;
    GlRenderer& operator=(const GlRenderer&) = delete;

    bool init();
    void shutdown();
    // Filters and backdrops at once by shaders, or always by C++, to compare
    void set_gpu_effects(bool on);
    // Textures of layers that were drawn in memory and uploaded
    uint64_t layers_painted() const;
    static constexpr size_t kMaxLayerBytes = size_t{128} << 20; // of their textures
    void render(const DisplayList& dl, FontEngine& fonts, int viewport_w, int viewport_h);
    void render_tiled(TileCache& cache, const DisplayList& dl, FontEngine& fonts,
                      float scroll_y, float chrome_y, int scroll_dir,
                      int viewport_w, int viewport_h);
    void render_tiled(TileCache& cache, const DisplayList& dl, FontEngine& fonts,
                      const ViewTransform& vt, int viewport_w, int viewport_h,
                      const std::vector<DrawCmd>* chrome_override = nullptr);

private:
    struct Impl;
    std::unique_ptr<Impl> _impl;
};

} // namespace brwsr
