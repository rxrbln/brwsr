// Apple Metal GPU compositor for macOS
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "gfx/display_list.h"
#include "gfx/font.h"
#include "gfx/tile_cache.h"

#include <memory>
#include <vector>

namespace brwsr {

// Composites cached page tiles as Metal textures. Above them, layers of their own are pictures that
// the GPU moves, turns and fades; the other sticky and fixed layers and the chrome are painted by the
// software rasterizer into premultiplied planes between them.
class MetalRenderer {
public:
    MetalRenderer();
    ~MetalRenderer();

    MetalRenderer(const MetalRenderer&) = delete;
    MetalRenderer& operator=(const MetalRenderer&) = delete;

    // `layer` is the CAMetalLayer of the window.
    bool init(void* layer);
    void shutdown();
    // Device pixels per window unit (the layer's contentsScale).
    float pixel_scale() const;
    // Draws and presents one frame; the window is `viewport_w` x `viewport_h` units large.
    void render_tiled(TileCache& cache, const DisplayList& dl, FontEngine& fonts,
                      const ViewTransform& vt, int viewport_w, int viewport_h,
                      const std::vector<DrawCmd>* chrome_override = nullptr);

private:
    struct Impl;
    std::unique_ptr<Impl> _impl;
};

} // namespace brwsr
