// Overscanned vertical tile surface cache for zero-repaint GPU & SW scrolling
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "gfx/display_list.h"
#include "gfx/font.h"

#include <cstdint>
#include <vector>

namespace brwsr {

struct SurfaceTile {
    int      index = -1;            // vertical tile index (doc_y = index * kTileHeight)
    int      width = 0;
    int      height = 0;            // <= kTileHeight
    uint64_t generation = 0;        // DisplayList::generation this tile matches
    uint64_t last_used = 0;         // LRU frame counter
    std::vector<uint8_t> rgba;      // byte-order RGBA8 backing buffer (big-endian safe)
    uint32_t gl_tex_id = 0;         // optional GL texture ID managed by GlRenderer
    int      gl_tex_w = 0;
    int      gl_tex_h = 0;
    bool     gl_dirty = true;       // needs GPU texture upload
};

class TileCache {
public:
    static constexpr int kTileHeight = 512;
    static constexpr int kMaxTiles = 12; // up to 6,144px pre-rendered vertically

    // Prepare all visible tiles for [scroll_y, scroll_y + view_h] and optionally
    // pre-render up to `overscan_budget` adjacent off-screen tiles biased toward `scroll_dir` (+1/-1).
    void prepare(const DisplayList& dl, FontEngine& fonts, int width,
                 float scroll_y, float view_h, int scroll_dir, int overscan_budget = 1);

    // Pre-render 1 missing overscan tile (within +-2 tiles of viewport) during idle frames.
    // Returns true if a tile was rasterized.
    bool prerender_one_overscan(const DisplayList& dl, FontEngine& fonts, int width,
                                float scroll_y, float view_h, int scroll_dir);

    // Lookup an already-rasterized tile valid for `dl.generation` and `width`.
    SurfaceTile* find_tile(int tile_index, uint64_t generation, int width);
    const SurfaceTile* find_tile(int tile_index, uint64_t generation, int width) const;

    // Collect GL texture IDs freed by eviction/invalidation so GlRenderer can glDeleteTextures.
    void take_retired_gl_textures(std::vector<uint32_t>& out);

    // Clear all cached tiles (queuing any GL textures for deletion).
    void clear();

    // Diagnostics / telemetry
    uint64_t cache_hits() const { return _hits; }
    uint64_t cache_misses() const { return _misses; }
    size_t   tile_count() const { return _tiles.size(); }

private:
    SurfaceTile& ensure_tile(const DisplayList& dl, FontEngine& fonts, int width, int tile_index);
    int tile_height_for(const DisplayList& dl, int tile_index) const;
    int max_tile_index(const DisplayList& dl) const;

    std::vector<SurfaceTile> _tiles;
    std::vector<uint32_t>    _retired_gl_textures;
    uint64_t _frame_tick = 0;
    uint64_t _last_gen = 0;
    int      _last_w = 0;
    uint64_t _hits = 0;
    uint64_t _misses = 0;
};

} // namespace brwsr
