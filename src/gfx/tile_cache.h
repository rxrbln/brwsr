// Overscanned vertical tile surface cache for zero-repaint GPU & SW scrolling
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "gfx/display_list.h"
#include "gfx/font.h"
#include "gfx/paint_damage.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace brwsr {

struct ViewTransform {
    float scroll_x = 0.0f;      // visual viewport left in layout CSS px
    float scroll_y = 0.0f;      // visual viewport top in layout CSS px
    float zoom = 1.0f;          // current visual zoom scale (CSS px -> window px)
    float tile_scale = 1.0f;    // rasterization scale of cached tiles (kept steady during active pinch!)
    float layout_w = 0.0f;      // layout viewport width in CSS px (0 = window width)
    float overscroll_x = 0.0f;  // rubber-band horizontal offset in window px
    float overscroll_y = 0.0f;  // rubber-band vertical offset in window px
    float chrome_y = 0.0f;      // browser toolbar height in window px
    int   scroll_dir = 1;       // +1 down, -1 up
    float device_scale = 1.0f;  // framebuffer px per window px (2 on Retina); all fields above stay in window px
};

struct SurfaceTile {
    int      index = -1;            // vertical tile index (tile_y_px = index * kTileHeight)
    int      width = 0;             // physical pixel width of this tile
    int      height = 0;            // physical pixel height <= kTileHeight
    int      scale_key = 100;       // round(tile_scale * 100)
    float    scale = 1.0f;
    uint64_t generation = 0;        // DisplayList::generation this tile matches
    std::shared_ptr<const PaintSnapshot> painted; // what the pixels show
    uint64_t last_used = 0;         // LRU frame counter
    std::vector<uint8_t> rgba;      // byte-order RGBA8 backing buffer (big-endian safe)
    uint32_t gl_tex_id = 0;         // optional GL texture ID managed by GlRenderer
    int      gl_tex_w = 0;
    int      gl_tex_h = 0;
    bool     gl_dirty = true;       // the whole texture needs an upload
    PixelRegion gl_damage;          // parts to upload if it does not
};

// Continues hash `h` with everything about a command that affects its pixels.
uint64_t hash_draw_cmd(uint64_t h, const DrawCmd& cmd);

// The same without the places in the page, which go into `places`: what has only moved has the same hash
struct Place {
    enum Axis : uint8_t { X, Y, Size };
    float v = 0.0f;
    Axis  axis = Size;
};
uint64_t hash_draw_cmd(uint64_t h, const DrawCmd& cmd, std::vector<Place>& places);

class TileCache {
public:
    static constexpr int kTileHeight = 512;
    static constexpr size_t kMinTiles = 16; // dynamically scaled via active_memory_profile()

    TileCache() = default;
    ~TileCache();

    TileCache(const TileCache&) = delete;
    TileCache& operator=(const TileCache&) = delete;

    // Prepare all visible tiles for [scroll_y, scroll_y + view_h] (in layout CSS px) at `scale`.
    void prepare(const DisplayList& dl, FontEngine& fonts, int tile_w,
                 float scroll_y, float view_h, int scroll_dir, int overscan_budget = 1,
                 float scale = 1.0f);

    // Pre-render 1 missing overscan tile (within +-2 tiles of viewport) during idle frames.
    bool prerender_one_overscan(const DisplayList& dl, FontEngine& fonts, int tile_w,
                                float scroll_y, float view_h, int scroll_dir,
                                float scale = 1.0f);

    // Lookup an already-rasterized tile valid for `dl.generation`, `tile_w`, and `scale`.
    SurfaceTile* find_tile(int tile_index, uint64_t generation, int tile_w, float scale = 1.0f);
    const SurfaceTile* find_tile(int tile_index, uint64_t generation, int tile_w, float scale = 1.0f) const;

    // Collect GL texture IDs freed by eviction/invalidation so GlRenderer can glDeleteTextures.
    void take_retired_gl_textures(std::vector<uint32_t>& out);

    // Clear all cached tiles (queuing any GL textures for deletion).
    void clear();

    // Tiles are painted at the same time while their layer surfaces stay below this; 0 takes it from the memory profile.
    void set_surface_limit(size_t bytes) { _surface_limit = bytes; }

    // Diagnostics / telemetry
    uint64_t cache_hits() const { return _hits; }
    uint64_t cache_misses() const { return _misses; }
    uint64_t painted_pixels() const { return _painted_px; }
    uint64_t shared_passes() const { return _shared_passes; }
    size_t   tile_count() const { return _tiles.size(); }
    size_t   max_tiles() const { return _max_tiles; }

private:
    static int to_scale_key(float scale);
    struct RasterJob {
        size_t    slot = 0;
        PixelRect area; // in the tile
    };
    struct Diff {
        std::shared_ptr<const PaintSnapshot> from;
        std::vector<Rect> changed;
    };
    void update_snapshot(const DisplayList& dl, float scale);
    const std::vector<Rect>& changes_since(const std::shared_ptr<const PaintSnapshot>& from);
    // Makes the slot of a tile current and appends what has to be painted for that.
    void refresh_tile(const DisplayList& dl, int tile_index, int tile_w, float scale, uint64_t used_tick,
                      std::vector<RasterJob>& jobs);
    void run_jobs(const DisplayList& dl, FontEngine& fonts, const std::vector<RasterJob>& jobs, float scale);
    SurfaceTile* find_slot_any_gen(int tile_index, int tile_w, int scale_key);
    size_t acquire_slot(int tile_index, int tile_w, int scale_key);
    size_t compute_max_tiles(int tile_w, size_t visible_tiles) const;
    void trim_to_max_tiles();
    int tile_height_for(const DisplayList& dl, int tile_index, float scale) const;
    int max_tile_index(const DisplayList& dl, float scale) const;

    std::vector<SurfaceTile> _tiles;
    std::vector<uint32_t>    _retired_gl_textures;
    std::shared_ptr<const PaintSnapshot> _snapshot; // of the display list prepared last
    std::vector<Diff>        _diffs;                // from older snapshots to it
    size_t   _max_tiles = kMinTiles;
    uint64_t _frame_tick = 0;
    int      _last_w = 0;
    int      _last_scale_key = 100;
    uint64_t _hits = 0;
    uint64_t _misses = 0;
    uint64_t _painted_px = 0;
    uint64_t _shared_passes = 0;
    size_t   _surface_limit = 0;
};

} // namespace brwsr
