// Overscanned vertical tile surface cache implementation
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/tile_cache.h"
#include "abi/utf8.h"
#include "core/memory_profile.h"
#include "core/thread_pool.h"
#include "gfx/gl_tex_retire.h"
#include "gfx/layer_ops.h"
#include "gfx/shape_math.h"
#include "gfx/svg.h"
#include "gfx/sw_raster.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <unordered_set>

namespace brwsr {

namespace {

int total_doc_height(const DisplayList& dl, float scale) {
    float s = std::clamp(scale, 0.2f, 4.0f);
    if (dl.content_height <= 0.0f) return TileCache::kTileHeight;
    return std::max(1, static_cast<int>(std::ceil(dl.content_height * s)));
}

inline void fnv_mix_u64(uint64_t& h, uint64_t v) {
    h ^= v;
    h *= 1099511628211ULL;
}

inline void fnv_mix_u32(uint64_t& h, uint32_t v) {
    fnv_mix_u64(h, static_cast<uint64_t>(v));
}

inline void fnv_mix_float(uint64_t& h, float f) {
    if (f == 0.0f) f = 0.0f; // normalize -0.0f to +0.0f
    uint32_t bits = 0;
    std::memcpy(&bits, &f, sizeof(bits));
    fnv_mix_u32(h, bits);
}

inline void fnv_mix_color(uint64_t& h, Color c) {
    uint32_t packed = (static_cast<uint32_t>(c.r) << 24) |
                      (static_cast<uint32_t>(c.g) << 16) |
                      (static_cast<uint32_t>(c.b) << 8) |
                      static_cast<uint32_t>(c.a);
    fnv_mix_u32(h, packed);
}

inline void fnv_mix_rect(uint64_t& h, const Rect& r) {
    fnv_mix_float(h, r.x);
    fnv_mix_float(h, r.y);
    fnv_mix_float(h, r.w);
    fnv_mix_float(h, r.h);
}

inline void fnv_mix_bytes(uint64_t& h, const void* data, size_t len) {
    const auto* p = static_cast<const uint8_t*>(data);
    size_t i = 0;
    while (i + 8 <= len) {
        uint64_t w = 0;
        std::memcpy(&w, p + i, 8);
        fnv_mix_u64(h, w);
        i += 8;
    }
    while (i < len) {
        h ^= static_cast<uint64_t>(p[i++]);
        h *= 1099511628211ULL;
    }
}

void prewarm_glyphs_for_range(const DisplayList& dl, FontEngine& fonts,
                              float min_y0_css, float max_y1_css, float scale) {
    int xform_depth = 0;
    int culled_clip_depth = 0;
    std::unordered_set<uint64_t> seen_metrics;
    struct SeenGlyphKey {
        uint64_t fkey;
        uint32_t cp;
        uint16_t px;
        bool operator==(const SeenGlyphKey& o) const noexcept {
            return cp == o.cp && px == o.px && fkey == o.fkey;
        }
    };
    struct SeenGlyphHash {
        size_t operator()(const SeenGlyphKey& k) const noexcept {
            uint64_t h = k.fkey ^ (static_cast<uint64_t>(k.cp) << 16) ^ k.px;
            h ^= h >> 33; h *= 0xFF51AFD7ED558CCDULL; h ^= h >> 33;
            return static_cast<size_t>(h);
        }
    };
    std::unordered_set<SeenGlyphKey, SeenGlyphHash> seen_glyphs;
    std::vector<PrewarmGlyphReq> uniq_reqs;
    uniq_reqs.reserve(128);

    for (const auto& cmd : dl.cmds) {
        if (cmd.op == DrawOp::PushClip) {
            if (culled_clip_depth > 0) { ++culled_clip_depth; continue; }
            if (xform_depth == 0 && (cmd.rect.y + cmd.rect.h <= min_y0_css || cmd.rect.y >= max_y1_css)) {
                culled_clip_depth = 1;
                continue;
            }
            continue;
        }
        if (cmd.op == DrawOp::PopClip) {
            if (culled_clip_depth > 0) --culled_clip_depth;
            continue;
        }
        if (culled_clip_depth > 0) continue;
        if (cmd.op == DrawOp::PushTransform) { ++xform_depth; continue; }
        if (cmd.op == DrawOp::PopTransform) { if (xform_depth > 0) --xform_depth; continue; }

        if (cmd.op == DrawOp::Image && cmd.image && cmd.image->has_deferred_svg.load(std::memory_order_acquire)) {
            if (xform_depth != 0 || (cmd.rect.y + cmd.rect.h >= min_y0_css && cmd.rect.y <= max_y1_css)) {
                materialize_deferred_svg(*cmd.image, &fonts);
            }
            continue;
        }
        if (cmd.op != DrawOp::Text || cmd.text.empty()) continue;
        if (xform_depth == 0) {
            const float pad = std::max(8.0f, cmd.font_size * 0.75f) + 8.0f;
            if (cmd.rect.y + cmd.rect.h + pad < min_y0_css || cmd.rect.y - pad > max_y1_css) continue;
        }
        const float fsz = std::max(4.0f, cmd.font_size * scale);
        const int px = std::clamp(static_cast<int>(std::round(fsz)), 6, 128);
        const uint64_t fkey = fonts.font_cache_key(cmd.font_family, cmd.font_weight, cmd.font_italic,
                                                   cmd.font_families.get());
        const uint64_t mkey = fkey ^ (static_cast<uint64_t>(px) * 0x9E3779B97F4A7C15ULL);
        if (seen_metrics.insert(mkey).second) {
            (void)fonts.metrics(cmd.font_family, fsz, cmd.font_weight, cmd.font_italic, cmd.font_families.get());
        }
        utf8::decode(cmd.text.data(), cmd.text.size(), [&](uint32_t cp) {
            if (cp == utf8::kInvalid) cp = utf8::kReplacement;
            if (seen_glyphs.insert({fkey, cp, static_cast<uint16_t>(px)}).second) {
                uniq_reqs.push_back({cp, cmd.font_family, fsz, cmd.font_weight, cmd.font_italic, cmd.font_families});
            }
        });
    }
    if (!uniq_reqs.empty()) {
        fonts.prewarm_glyphs(uniq_reqs);
    }
}

} // namespace

TileCache::~TileCache() {
    for (uint32_t id : _retired_gl_textures) {
        if (id != 0) retire_gl_texture(id);
    }
    _retired_gl_textures.clear();
    for (auto& t : _tiles) {
        if (t.gl_tex_id != 0) {
            retire_gl_texture(t.gl_tex_id);
            t.gl_tex_id = 0;
        }
    }
}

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

size_t TileCache::compute_max_tiles(int tile_w, size_t visible_tiles) const {
    const MemoryProfile prof = active_memory_profile();
    const size_t tile_bytes = static_cast<size_t>(std::max(1, tile_w)) *
                              static_cast<size_t>(kTileHeight) * 4u;
    const size_t budget_tiles = (tile_bytes > 0)
        ? (prof.tile_cache_max_bytes / tile_bytes)
        : prof.tile_cache_min_tiles;
    const size_t min_floor = std::max<size_t>(prof.tile_cache_min_tiles, visible_tiles + 2u);
    const size_t desired = std::max<size_t>(prof.tile_cache_min_tiles, visible_tiles * 3u);
    return std::max(min_floor, std::min(desired, budget_tiles));
}

void TileCache::trim_to_max_tiles() {
    while (_tiles.size() > _max_tiles) {
        size_t victim = 0;
        for (size_t i = 1; i < _tiles.size(); ++i) {
            if (_tiles[i].last_used < _tiles[victim].last_used) {
                victim = i;
            }
        }
        if (_tiles[victim].gl_tex_id != 0) {
            _retired_gl_textures.push_back(_tiles[victim].gl_tex_id);
            _tiles[victim].gl_tex_id = 0;
        }
        if (victim + 1 < _tiles.size()) {
            _tiles[victim] = std::move(_tiles.back());
        }
        _tiles.pop_back();
    }
}

uint64_t hash_draw_cmd(uint64_t h, const DrawCmd& cmd) {
    fnv_mix_u32(h, static_cast<uint32_t>(cmd.op) + 0x300u);
    fnv_mix_rect(h, cmd.rect);
    fnv_mix_color(h, cmd.color);
    const CornerRadii cr = cmd.effective_radii();
    fnv_mix_float(h, cr.tl);
    fnv_mix_float(h, cr.tr);
    fnv_mix_float(h, cr.br);
    fnv_mix_float(h, cr.bl);
    fnv_mix_float(h, cmd.opacity);

    switch (cmd.op) {
    case DrawOp::BorderRect:
        fnv_mix_float(h, cmd.bt);
        fnv_mix_float(h, cmd.br);
        fnv_mix_float(h, cmd.bb);
        fnv_mix_float(h, cmd.bl);
        fnv_mix_color(h, cmd.ct);
        fnv_mix_color(h, cmd.cr);
        fnv_mix_color(h, cmd.cb);
        fnv_mix_color(h, cmd.cl);
        fnv_mix_u32(h, static_cast<uint32_t>(cmd.border_style));
        break;
    case DrawOp::ShadowRect:
        fnv_mix_float(h, cmd.blur);
        fnv_mix_float(h, cmd.shadow_dx);
        fnv_mix_float(h, cmd.shadow_dy);
        fnv_mix_float(h, cmd.shadow_spread);
        fnv_mix_u32(h, cmd.shadow_inset ? 1u : 0u);
        break;
    case DrawOp::BackdropBlur:
        fnv_mix_float(h, cmd.blur);
        break;
    case DrawOp::Gradient:
        if (cmd.gradient) {
            const auto& g = *cmd.gradient;
            fnv_mix_u32(h, static_cast<uint32_t>(g.kind) | (g.repeating ? 0x10u : 0u) |
                           (static_cast<uint32_t>(g.stop_count) << 8));
            fnv_mix_float(h, g.x0);
            fnv_mix_float(h, g.y0);
            fnv_mix_float(h, g.x1);
            fnv_mix_float(h, g.y1);
            fnv_mix_float(h, g.radii.tl);
            fnv_mix_float(h, g.radii.tr);
            fnv_mix_float(h, g.radii.br);
            fnv_mix_float(h, g.radii.bl);
            fnv_mix_float(h, g.opacity);
            const int n = std::clamp(g.stop_count, 0, kMaxGpuGradientStops);
            for (int i = 0; i < n; ++i) {
                fnv_mix_color(h, g.stops[i].color);
                fnv_mix_float(h, g.stops[i].position);
            }
        }
        break;
    case DrawOp::Text:
        fnv_mix_float(h, cmd.font_size);
        fnv_mix_u32(h, static_cast<uint32_t>(cmd.font_weight));
        fnv_mix_u32(h, (cmd.font_italic ? 1u : 0u) |
                       (cmd.underline ? 2u : 0u) |
                       (cmd.line_through ? 4u : 0u) |
                       (static_cast<uint32_t>(cmd.font_family) << 3));
        fnv_mix_u32(h, cmd.font_families ? cmd.font_families->hash : 0u);
        fnv_mix_float(h, cmd.letter_spacing);
        fnv_mix_u64(h, cmd.text.size());
        if (!cmd.text.empty()) fnv_mix_bytes(h, cmd.text.data(), cmd.text.size());
        break;
    case DrawOp::Image:
        fnv_mix_u32(h, static_cast<uint32_t>(cmd.object_fit) | (cmd.repeat_x ? 0x100u : 0u) |
                       (cmd.repeat_y ? 0x200u : 0u));
        fnv_mix_rect(h, cmd.tile);
        fnv_mix_float(h, cmd.filter_invert);
        fnv_mix_float(h, cmd.filter_brightness);
        fnv_mix_float(h, cmd.filter_grayscale);
        if (cmd.image) {
            int iw = 0, ih = 0;
            {
#ifndef BRWSR_KRNL
                std::lock_guard<std::mutex> lk(cmd.image->pixels_mu);
#endif
                iw = cmd.image->width;
                ih = cmd.image->height;
            }
            fnv_mix_u64(h, cmd.image->image_id);
            fnv_mix_u32(h, static_cast<uint32_t>(iw));
            fnv_mix_u32(h, static_cast<uint32_t>(ih));
            fnv_mix_u32(h, cmd.image->content_version.load(std::memory_order_acquire));
            fnv_mix_u64(h, cmd.image->anim_version.load(std::memory_order_acquire));
        }
        break;
    case DrawOp::PushLayer:
        if (cmd.layer) {
            fnv_mix_float(h, cmd.layer->opacity);
            fnv_mix_u32(h, static_cast<uint32_t>(cmd.layer->blend));
            for (const FilterOp& f : cmd.layer->filters) {
                fnv_mix_u32(h, static_cast<uint32_t>(f.kind));
                fnv_mix_float(h, f.amount);
                fnv_mix_float(h, f.dx);
                fnv_mix_float(h, f.dy);
                fnv_mix_color(h, f.color);
            }
        }
        break;
    case DrawOp::PushClip:
        if (cmd.clip_geo) {
            fnv_mix_u32(h, static_cast<uint32_t>(cmd.clip_geo->shape) + (cmd.clip_geo->even_odd ? 0x10u : 0u));
            fnv_mix_float(h, cmd.clip_geo->cx);
            fnv_mix_float(h, cmd.clip_geo->cy);
            fnv_mix_float(h, cmd.clip_geo->rx);
            fnv_mix_float(h, cmd.clip_geo->ry);
            fnv_mix_u64(h, cmd.clip_geo->poly.size());
            for (const auto& pt : cmd.clip_geo->poly) {
                fnv_mix_float(h, pt.first);
                fnv_mix_float(h, pt.second);
            }
        }
        break;
    case DrawOp::PushTransform:
        for (float v : cmd.transform) fnv_mix_float(h, v);
        break;
    default:
        break;
    }
    return h;
}

uint64_t TileCache::compute_band_hash(const DisplayList& dl, int tile_index, int tile_h, float scale) {
    uint64_t h = 14695981039346656037ULL;
    fnv_mix_color(h, dl.clear_color);
    fnv_mix_u32(h, static_cast<uint32_t>(tile_index));
    fnv_mix_u32(h, static_cast<uint32_t>(tile_h));
    fnv_mix_u32(h, static_cast<uint32_t>(to_scale_key(scale)));

    const float y0_css = static_cast<float>(tile_index * kTileHeight) / scale;
    const float y1_css = static_cast<float>(tile_index * kTileHeight + tile_h) / scale;

    int xform_depth = 0;
    int culled_clip_depth = 0;
    float layer_pad = 0.0f; // how far the filters of the open layers spread content
    std::vector<float> layer_outsets;

    for (const auto& cmd : dl.cmds) {
        if (cmd.op == DrawOp::PushClip) {
            if (culled_clip_depth > 0) {
                ++culled_clip_depth;
                continue;
            }
            if (xform_depth == 0 && (cmd.rect.y + cmd.rect.h + 1.0f + layer_pad <= y0_css || cmd.rect.y - 1.0f - layer_pad >= y1_css)) {
                culled_clip_depth = 1;
                continue;
            }
            h = hash_draw_cmd(h, cmd);
            continue;
        }
        if (cmd.op == DrawOp::PopClip) {
            if (culled_clip_depth > 0) {
                --culled_clip_depth;
                continue;
            }
            h = hash_draw_cmd(h, cmd);
            continue;
        }
        if (culled_clip_depth > 0) continue;

        if (cmd.op == DrawOp::PushTransform) {
            ++xform_depth;
            h = hash_draw_cmd(h, cmd);
            continue;
        }
        if (cmd.op == DrawOp::PopTransform) {
            if (xform_depth > 0) --xform_depth;
            h = hash_draw_cmd(h, cmd);
            continue;
        }

        if (cmd.op == DrawOp::PushLayer) {
            const float o = cmd.layer ? filter_outset(cmd.layer->filters) : 0.0f;
            layer_outsets.push_back(o);
            layer_pad += o;
            h = hash_draw_cmd(h, cmd);
            continue;
        }
        if (cmd.op == DrawOp::PopLayer) {
            if (!layer_outsets.empty()) {
                layer_pad -= layer_outsets.back();
                layer_outsets.pop_back();
            }
            h = hash_draw_cmd(h, cmd);
            continue;
        }

        if (xform_depth == 0) {
            float pad = 2.0f;
            if (cmd.op == DrawOp::ShadowRect) {
                pad = cmd.shadow_inset ? 2.0f : (shadow_extent(cmd.blur) + 2.0f);
            } else if (cmd.op == DrawOp::Text) {
                pad = std::max(8.0f, cmd.font_size * 0.75f) + 4.0f;
            } else if (cmd.op == DrawOp::BackdropBlur) {
                pad = std::clamp(std::ceil(cmd.blur), 1.0f, 32.0f) + 2.0f;
            }
            pad += layer_pad;
            if (cmd.rect.y + cmd.rect.h + pad < y0_css || cmd.rect.y - pad > y1_css) continue;
        }

        h = hash_draw_cmd(h, cmd);
    }
    return h;
}

SurfaceTile* TileCache::find_slot_any_gen(int tile_index, int tile_w, int scale_key) {
    for (auto& t : _tiles) {
        if (t.index == tile_index && t.width == tile_w && t.scale_key == scale_key) {
            return &t;
        }
    }
    return nullptr;
}

size_t TileCache::acquire_slot(int tile_index, int tile_w, int scale_key) {
    // Prefer reusing the exact slot for this tile_index (preserves its GL texture for glTexSubImage2D!)
    for (size_t i = 0; i < _tiles.size(); ++i) {
        if (_tiles[i].index == tile_index && _tiles[i].width == tile_w && _tiles[i].scale_key == scale_key) {
            return i;
        }
    }
    if (_tiles.size() < _max_tiles) {
        _tiles.emplace_back();
        return _tiles.size() - 1;
    }
    size_t victim = 0;
    for (size_t i = 1; i < _tiles.size(); ++i) {
        if (_tiles[i].last_used < _tiles[victim].last_used) {
            victim = i;
        }
    }
    // Keep victim's gl_tex_id so GlRenderer updates it in-place with glTexSubImage2D/glTexImage2D
    // instead of retiring & calling glGenTextures on every scroll eviction.
    return victim;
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
            t.gl_tex_w = 0;
            t.gl_tex_h = 0;
        }
    }
    _tiles.clear();
    _last_w = 0;
}

void TileCache::prepare(const DisplayList& dl, FontEngine& fonts, int tile_w,
                        float scroll_y, float view_h, int scroll_dir, int overscan_budget,
                        float scale) {
    if (tile_w <= 0 || view_h <= 0.0f) return;
    const float s = std::clamp(scale, 0.2f, 4.0f);
    const int sk = to_scale_key(s);

    // Only drop all tiles when tile geometry or scale changes; when only dl.generation
    // bumps, keep cached tiles and validate each band via content_hash!
    if (tile_w != _last_w || sk != _last_scale_key) {
        clear();
        _last_w = tile_w;
        _last_scale_key = sk;
    }
    _last_gen = dl.generation;

    // Advance tick by 2 so visible tiles (_frame_tick) strictly outrank
    // same-frame overscan tiles (_frame_tick - 1) during LRU eviction.
    _frame_tick += 2;

    const int max_tile = max_tile_index(dl, s);
    const int y0 = std::max(0, static_cast<int>(std::floor(scroll_y * s)));
    const int y1 = std::max(y0, static_cast<int>(std::ceil((scroll_y + std::max(1.0f, view_h)) * s)) - 1);
    const int first_tile = std::clamp(y0 / kTileHeight, 0, max_tile);
    const int last_tile  = std::clamp(y1 / kTileHeight, first_tile, max_tile);
    const size_t visible_tiles = static_cast<size_t>(last_tile - first_tile + 1);
    _max_tiles = compute_max_tiles(tile_w, visible_tiles);

    struct PrecomputedBand {
        int      th = 0;
        uint64_t hash = 0;
        bool     valid = false;
    };
    std::vector<PrecomputedBand> vis_bands(visible_tiles);

    // Protect all already-cached visible tiles (same gen OR matching band hash) before eviction,
    // caching (th, band_hash) so schedule_tile() never scans the DisplayList a second time.
    for (int idx = first_tile; idx <= last_tile; ++idx) {
        if (SurfaceTile* t = find_slot_any_gen(idx, tile_w, sk)) {
            if (t->generation == dl.generation) {
                t->last_used = _frame_tick;
            } else {
                const int th = tile_height_for(dl, idx, s);
                const uint64_t bh = compute_band_hash(dl, idx, th, s);
                vis_bands[static_cast<size_t>(idx - first_tile)] = {th, bh, true};
                if (t->height == th && t->content_hash == bh) {
                    t->generation = dl.generation;
                    t->last_used = _frame_tick;
                }
            }
        }
    }

    trim_to_max_tiles();
    _tiles.reserve(_max_tiles);

    struct RasterJob {
        size_t   slot_idx = 0;
        int      tile_index = 0;
        int      tile_h = 0;
    };
    std::vector<RasterJob> jobs;
    jobs.reserve(visible_tiles + static_cast<size_t>(std::max(0, overscan_budget)));

    auto schedule_tile = [&](int idx, uint64_t used_tick, const PrecomputedBand* pre = nullptr) -> bool {
        if (SurfaceTile* existing = find_tile(idx, dl.generation, tile_w, s)) {
            existing->last_used = used_tick;
            ++_hits;
            return false;
        }
        const int th = (pre && pre->valid) ? pre->th : tile_height_for(dl, idx, s);
        const uint64_t band_hash = (pre && pre->valid) ? pre->hash : compute_band_hash(dl, idx, th, s);
        if (SurfaceTile* stale = find_slot_any_gen(idx, tile_w, sk)) {
            if (stale->height == th && stale->content_hash == band_hash) {
                stale->generation = dl.generation;
                stale->last_used = used_tick;
                ++_hits;
                return false;
            }
        }

        ++_misses;
        const size_t slot_idx = acquire_slot(idx, tile_w, sk);
        SurfaceTile& slot = _tiles[slot_idx];
        slot.index = idx;
        slot.width = tile_w;
        slot.height = th;
        slot.scale = s;
        slot.scale_key = sk;
        slot.generation = dl.generation;
        slot.content_hash = band_hash;
        slot.last_used = used_tick;
        slot.gl_dirty = true;
        slot.rgba.resize(static_cast<size_t>(tile_w) * static_cast<size_t>(th) * 4u);
        jobs.push_back({slot_idx, idx, th});
        return true;
    };

    for (int idx = first_tile; idx <= last_tile; ++idx) {
        schedule_tile(idx, _frame_tick, &vis_bands[static_cast<size_t>(idx - first_tile)]);
    }

    if (overscan_budget > 0) {
        const std::array<int, 3> candidates = (scroll_dir >= 0)
            ? std::array<int, 3>{last_tile + 1, last_tile + 2, first_tile - 1}
            : std::array<int, 3>{first_tile - 1, first_tile - 2, last_tile + 1};

        int built = 0;
        for (int cand : candidates) {
            if (built >= overscan_budget) break;
            if (cand < 0 || cand > max_tile) continue;
            if (schedule_tile(cand, _frame_tick - 1)) {
                ++built;
            }
        }
    }

    if (jobs.empty()) return;

    // Deduplicate & parallel-prewarm missing glyphs (and materialize any deferred SVGs) across all dirty bands.
    float min_y0_css = static_cast<float>(jobs[0].tile_index * kTileHeight) / s;
    float max_y1_css = static_cast<float>(jobs[0].tile_index * kTileHeight + jobs[0].tile_h) / s;
    for (size_t i = 1; i < jobs.size(); ++i) {
        float y0c = static_cast<float>(jobs[i].tile_index * kTileHeight) / s;
        float y1c = static_cast<float>(jobs[i].tile_index * kTileHeight + jobs[i].tile_h) / s;
        min_y0_css = std::min(min_y0_css, y0c);
        max_y1_css = std::max(max_y1_css, y1c);
    }
    prewarm_glyphs_for_range(dl, fonts, min_y0_css, max_y1_css, s);

    if (jobs.size() == 1) {
        const auto& job = jobs[0];
        SurfaceTile& slot = _tiles[job.slot_idx];
        const float origin_y_css = static_cast<float>(job.tile_index * kTileHeight) / s;
        SoftwareRenderer::render_band(dl, fonts, slot.rgba.data(), tile_w, job.tile_h, origin_y_css, s);
        return;
    }

    global_thread_pool().parallel_for(jobs.size(), [&](size_t j) {
        const auto& job = jobs[j];
        SurfaceTile& slot = _tiles[job.slot_idx];
        const float origin_y_css = static_cast<float>(job.tile_index * kTileHeight) / s;
        SoftwareRenderer::render_band(dl, fonts, slot.rgba.data(), tile_w, job.tile_h, origin_y_css, s);
    });
}

bool TileCache::prerender_one_overscan(const DisplayList& dl, FontEngine& fonts, int tile_w,
                                       float scroll_y, float view_h, int scroll_dir,
                                       float scale) {
    if (tile_w <= 0 || view_h <= 0.0f) return false;
    const float s = std::clamp(scale, 0.2f, 4.0f);
    const int sk = to_scale_key(s);

    if (tile_w != _last_w || sk != _last_scale_key) {
        clear();
        _last_w = tile_w;
        _last_scale_key = sk;
    }
    _last_gen = dl.generation;

    const int max_tile = max_tile_index(dl, s);
    const int y0 = std::max(0, static_cast<int>(std::floor(scroll_y * s)));
    const int y1 = std::max(y0, static_cast<int>(std::ceil((scroll_y + std::max(1.0f, view_h)) * s)) - 1);
    const int first_tile = std::clamp(y0 / kTileHeight, 0, max_tile);
    const int last_tile  = std::clamp(y1 / kTileHeight, first_tile, max_tile);
    const size_t visible_tiles = static_cast<size_t>(last_tile - first_tile + 1);
    _max_tiles = compute_max_tiles(tile_w, visible_tiles);

    const std::array<int, 4> candidates = (scroll_dir >= 0)
        ? std::array<int, 4>{last_tile + 1, last_tile + 2, first_tile - 1, first_tile - 2}
        : std::array<int, 4>{first_tile - 1, first_tile - 2, last_tile + 1, last_tile + 2};

    for (int cand : candidates) {
        if (cand < 0 || cand > max_tile) continue;
        if (find_tile(cand, dl.generation, tile_w, s)) continue;

        const int th = tile_height_for(dl, cand, s);
        const uint64_t band_hash = compute_band_hash(dl, cand, th, s);
        if (SurfaceTile* stale = find_slot_any_gen(cand, tile_w, sk)) {
            if (stale->height == th && stale->content_hash == band_hash) {
                stale->generation = dl.generation;
                ++_hits;
                continue;
            }
        }

        _frame_tick += 2;
        for (int idx = first_tile; idx <= last_tile; ++idx) {
            if (SurfaceTile* t = find_tile(idx, dl.generation, tile_w, s)) {
                t->last_used = _frame_tick;
            }
        }
        trim_to_max_tiles();

        ++_misses;
        const size_t slot_idx = acquire_slot(cand, tile_w, sk);
        SurfaceTile& slot = _tiles[slot_idx];
        slot.index = cand;
        slot.width = tile_w;
        slot.height = th;
        slot.scale = s;
        slot.scale_key = sk;
        slot.generation = dl.generation;
        slot.content_hash = band_hash;
        slot.last_used = _frame_tick - 1;
        slot.gl_dirty = true;
        slot.rgba.resize(static_cast<size_t>(tile_w) * static_cast<size_t>(th) * 4u);

        const float origin_y_css = static_cast<float>(cand * kTileHeight) / s;
        SoftwareRenderer::render_band(dl, fonts, slot.rgba.data(), tile_w, th, origin_y_css, s);
        return true;
    }

    return false;
}

} // namespace brwsr
