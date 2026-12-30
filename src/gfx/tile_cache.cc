// Overscanned vertical tile surface cache implementation
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/tile_cache.h"
#include "gfx/sw_raster.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace brwsr {

namespace {

int total_doc_height(const DisplayList& dl, float scale) {
    float s = std::clamp(scale, 0.2f, 4.0f);
    if (dl.content_height <= 0.0f) return TileCache::kTileHeight;
    return std::max(1, static_cast<int>(std::ceil(dl.content_height * s)));
}

} // namespace

int TileCache::to_scale_key(float scale) {
    return std::max(10, static_cast<int>(std::round(std::clamp(scale, 0.2f, 4.0f) * 100.0f)));
}

int TileCache::max_tile_index(const DisplayList& dl, float scale) const {
    const int total_h = total_doc_height(dl, scale);
    return std::max(0, (total_h - 1) / kTileHeight);
}

int TileCache::tile_height_for(const DisplayList& dl, int tile_index, float scale) const {
    const int total_h = total_doc_height(dl, scale);
    const int rem = total_h - tile_index * kTileHeight;
    return std::clamp(rem, 1, kTileHeight);
}

SurfaceTile* TileCache::find_tile(int tile_index, uint64_t generation, int tile_w, float scale) {
    const int sk = to_scale_key(scale);
    for (auto& t : _tiles) {
        if (t.index == tile_index && t.generation == generation && t.width == tile_w && t.scale_key == sk) {
            return &t;
        }
    }
    return nullptr;
}

const SurfaceTile* TileCache::find_tile(int tile_index, uint64_t generation, int tile_w, float scale) const {
    const int sk = to_scale_key(scale);
    for (const auto& t : _tiles) {
        if (t.index == tile_index && t.generation == generation && t.width == tile_w && t.scale_key == sk) {
            return &t;
        }
    }
    return nullptr;
}

void TileCache::take_retired_gl_textures(std::vector<uint32_t>& out) {
    if (_retired_gl_textures.empty()) return;
    out.insert(out.end(), _retired_gl_textures.begin(), _retired_gl_textures.end());
    _retired_gl_textures.clear();
}

void TileCache::clear() {
    for (auto& t : _tiles) {
        if (t.gl_tex_id != 0) {
            _retired_gl_textures.push_back(t.gl_tex_id);
            t.gl_tex_id = 0;
        }
    }
    _tiles.clear();
    _last_w = 0;
}

SurfaceTile& TileCache::ensure_tile(const DisplayList& dl, FontEngine& fonts, int tile_w, int tile_index, float scale) {
    if (SurfaceTile* existing = find_tile(tile_index, dl.generation, tile_w, scale)) {
        existing->last_used = _frame_tick;
        ++_hits;
        return *existing;
    }

    ++_misses;

    SurfaceTile* slot = nullptr;
    if (_tiles.size() < _max_tiles) {
        _tiles.emplace_back();
        slot = &_tiles.back();
    } else {
        size_t victim = 0;
        for (size_t i = 1; i < _tiles.size(); ++i) {
            if (_tiles[i].last_used < _tiles[victim].last_used) {
                victim = i;
            }
        }
        slot = &_tiles[victim];
        if (slot->gl_tex_id != 0) {
            _retired_gl_textures.push_back(slot->gl_tex_id);
            slot->gl_tex_id = 0;
            slot->gl_tex_w = 0;
            slot->gl_tex_h = 0;
        }
    }

    const float s = std::clamp(scale, 0.2f, 4.0f);
    const int th = tile_height_for(dl, tile_index, s);
    slot->index = tile_index;
    slot->width = tile_w;
    slot->height = th;
    slot->scale = s;
    slot->scale_key = to_scale_key(s);
    slot->generation = dl.generation;
    slot->last_used = _frame_tick;
    slot->gl_dirty = true;
    slot->rgba.resize(static_cast<size_t>(tile_w) * static_cast<size_t>(th) * 4);

    const float origin_y_css = static_cast<float>(tile_index * kTileHeight) / s;
    SoftwareRenderer::render_band(dl, fonts, slot->rgba.data(), tile_w, th, origin_y_css, s);
    return *slot;
}

void TileCache::prepare(const DisplayList& dl, FontEngine& fonts, int tile_w,
                        float scroll_y, float view_h, int scroll_dir, int overscan_budget,
                        float scale) {
    if (tile_w <= 0 || view_h <= 0.0f) return;
    const float s = std::clamp(scale, 0.2f, 4.0f);
    const int sk = to_scale_key(s);

    if (dl.generation != _last_gen || tile_w != _last_w || sk != _last_scale_key) {
        clear();
        _last_gen = dl.generation;
        _last_w = tile_w;
        _last_scale_key = sk;
    }

    // Advance tick by 2 so visible tiles (_frame_tick) strictly outrank
    // same-frame overscan tiles (_frame_tick - 1) during LRU eviction.
    _frame_tick += 2;

    const int max_tile = max_tile_index(dl, s);
    const int y0 = std::max(0, static_cast<int>(std::floor(scroll_y * s)));
    const int y1 = std::max(y0, static_cast<int>(std::ceil((scroll_y + std::max(1.0f, view_h)) * s)) - 1);
    const int first_tile = std::clamp(y0 / kTileHeight, 0, max_tile);
    const int last_tile  = std::clamp(y1 / kTileHeight, first_tile, max_tile);
    const size_t visible_tiles = static_cast<size_t>(last_tile - first_tile + 1);
    _max_tiles = std::max<size_t>(kMinTiles, visible_tiles * 3);

    // Protect all already-cached visible tiles from eviction before rasterizing missing ones.
    for (int idx = first_tile; idx <= last_tile; ++idx) {
        if (SurfaceTile* t = find_tile(idx, dl.generation, tile_w, s)) {
            t->last_used = _frame_tick;
        }
    }

    for (int idx = first_tile; idx <= last_tile; ++idx) {
        ensure_tile(dl, fonts, tile_w, idx, s);
    }

    if (overscan_budget <= 0) return;

    const std::array<int, 3> candidates = (scroll_dir >= 0)
        ? std::array<int, 3>{last_tile + 1, last_tile + 2, first_tile - 1}
        : std::array<int, 3>{first_tile - 1, first_tile - 2, last_tile + 1};

    int built = 0;
    for (int cand : candidates) {
        if (built >= overscan_budget) break;
        if (cand < 0 || cand > max_tile) continue;
        if (SurfaceTile* existing = find_tile(cand, dl.generation, tile_w, s)) {
            existing->last_used = _frame_tick - 1;
            continue;
        }
        SurfaceTile& t = ensure_tile(dl, fonts, tile_w, cand, s);
        t.last_used = _frame_tick - 1;
        ++built;
    }
}

bool TileCache::prerender_one_overscan(const DisplayList& dl, FontEngine& fonts, int tile_w,
                                       float scroll_y, float view_h, int scroll_dir,
                                       float scale) {
    if (tile_w <= 0 || view_h <= 0.0f) return false;
    const float s = std::clamp(scale, 0.2f, 4.0f);
    const int sk = to_scale_key(s);

    if (dl.generation != _last_gen || tile_w != _last_w || sk != _last_scale_key) {
        clear();
        _last_gen = dl.generation;
        _last_w = tile_w;
        _last_scale_key = sk;
    }

    const int max_tile = max_tile_index(dl, s);
    const int y0 = std::max(0, static_cast<int>(std::floor(scroll_y * s)));
    const int y1 = std::max(y0, static_cast<int>(std::ceil((scroll_y + std::max(1.0f, view_h)) * s)) - 1);
    const int first_tile = std::clamp(y0 / kTileHeight, 0, max_tile);
    const int last_tile  = std::clamp(y1 / kTileHeight, first_tile, max_tile);
    const size_t visible_tiles = static_cast<size_t>(last_tile - first_tile + 1);
    _max_tiles = std::max<size_t>(kMinTiles, visible_tiles * 3);

    const std::array<int, 4> candidates = (scroll_dir >= 0)
        ? std::array<int, 4>{last_tile + 1, last_tile + 2, first_tile - 1, first_tile - 2}
        : std::array<int, 4>{first_tile - 1, first_tile - 2, last_tile + 1, last_tile + 2};

    for (int cand : candidates) {
        if (cand < 0 || cand > max_tile) continue;
        if (find_tile(cand, dl.generation, tile_w, s)) continue;

        _frame_tick += 2;
        for (int idx = first_tile; idx <= last_tile; ++idx) {
            if (SurfaceTile* t = find_tile(idx, dl.generation, tile_w, s)) {
                t->last_used = _frame_tick;
            }
        }

        SurfaceTile& t = ensure_tile(dl, fonts, tile_w, cand, s);
        t.last_used = _frame_tick - 1;
        return true;
    }

    return false;
}

} // namespace brwsr
