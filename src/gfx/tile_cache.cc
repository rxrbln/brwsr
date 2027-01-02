// Overscanned vertical tile surface cache implementation
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/tile_cache.h"
#include "unicode/utf8.h"
#include "core/memory_profile.h"
#include "core/thread_pool.h"
#include "gfx/display_index.h"
#include "gfx/gl_tex_retire.h"
#include "gfx/svg.h"
#include "gfx/svg_filter.h"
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

inline void fnv_mix_radii(uint64_t& h, const CornerRadii& r) {
    for (float v : {r.tl, r.tr, r.br, r.bl, r.tl_y, r.tr_y, r.br_y, r.bl_y}) fnv_mix_float(h, v);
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

// Loads the glyphs and images of all items in the areas (document pixels), before threads need them.
void prewarm_areas(const DisplayList& dl, const PaintSnapshot& snap, FontEngine& fonts,
                   const std::vector<PixelRect>& areas) {
    PixelRect all = areas.front();
    for (const PixelRect& a : areas)
        all = {std::min(all.x0, a.x0), std::min(all.y0, a.y0), std::max(all.x1, a.x1), std::max(all.y1, a.y1)};
    auto touches = [](const Rect& r, const PixelRect& a) {
        return r.x - 2.0f < static_cast<float>(a.x1) && r.x + r.w + 2.0f > static_cast<float>(a.x0) &&
               r.y - 2.0f < static_cast<float>(a.y1) && r.y + r.h + 2.0f > static_cast<float>(a.y0);
    };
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

    for (const PaintItem& item : snap.items) {
        if (item.cmd >= dl.cmds.size() || !touches(item.bounds, all)) continue;
        const DrawCmd& cmd = dl.cmds[item.cmd];
        const bool svg = cmd.op == DrawOp::Image && cmd.image && cmd.image->has_deferred_svg.load(std::memory_order_acquire);
        if (!svg && (cmd.op != DrawOp::Text || cmd.text.empty())) continue;
        if (std::none_of(areas.begin(), areas.end(), [&](const PixelRect& a) { return touches(item.bounds, a); })) continue;
        if (svg) {
            materialize_deferred_svg(*cmd.image, fonts);
            continue;
        }
        const float fsz = std::max(1.0f, cmd.font_size * item.scale);
        const int px = static_cast<int>(std::round(std::clamp(fsz, 6.0f, 128.0f)));
        const uint64_t fkey = fonts.font_cache_key(cmd.font_family, cmd.font_weight, cmd.font_italic,
                                                   cmd.font_families.get());
        const uint64_t mkey = fkey ^ (static_cast<uint64_t>(px) * 0x9E3779B97F4A7C15ULL);
        if (seen_metrics.insert(mkey).second) {
            (void)fonts.metrics(cmd.font_family, fsz, cmd.font_weight, cmd.font_italic, cmd.font_families.get());
        }
        utf8::decode_shown(cmd.text.data(), cmd.text.size(), [&](uint32_t cp) {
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

namespace {

uint64_t hash_cmd(uint64_t h, const DrawCmd& cmd, std::vector<Place>* places) {
    const auto mix_at = [&](float v, Place::Axis axis) {
        if (places) places->push_back({v, axis});
        else fnv_mix_float(h, v);
    };
    const auto mix_place = [&](const Rect& r) {
        mix_at(r.x, Place::X);
        mix_at(r.y, Place::Y);
        mix_at(r.w, Place::Size);
        mix_at(r.h, Place::Size);
    };
    const auto mix_if_any = [&](const Rect& r) {
        if (r.empty()) fnv_mix_rect(h, r);
        else mix_place(r);
    };
    const auto mix_filters = [&h](const FilterList& filters) {
        for (const FilterOp& f : filters) {
            fnv_mix_u32(h, static_cast<uint32_t>(f.kind));
            fnv_mix_float(h, f.amount);
            fnv_mix_float(h, f.dx);
            fnv_mix_float(h, f.dy);
            fnv_mix_color(h, f.color);
            if (f.svg) fnv_mix_u32(h, static_cast<uint32_t>(f.svg->hash)), fnv_mix_u32(h, static_cast<uint32_t>(f.svg->hash >> 32));
        }
    };
    fnv_mix_u32(h, static_cast<uint32_t>(cmd.op) + 0x300u);
    mix_place(cmd.rect);
    fnv_mix_color(h, cmd.color);
    fnv_mix_radii(h, cmd.effective_radii());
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
        mix_if_any(cmd.shadow_cut);
        fnv_mix_radii(h, cmd.shadow_cut_radii);
        break;
    case DrawOp::Backdrop:
        fnv_mix_float(h, cmd.blur);
        if (cmd.layer) mix_filters(cmd.layer->filters);
        break;
    case DrawOp::Gradient:
        if (cmd.gradient) {
            const auto& g = *cmd.gradient;
            fnv_mix_u32(h, static_cast<uint32_t>(g.kind) | (g.repeating ? 0x10u : 0u) |
                           (static_cast<uint32_t>(g.stops.size()) << 8));
            fnv_mix_float(h, g.x0);
            fnv_mix_float(h, g.y0);
            fnv_mix_float(h, g.x1);
            fnv_mix_float(h, g.y1);
            fnv_mix_radii(h, g.radii);
            fnv_mix_float(h, g.opacity);
            for (const GpuGradientStop& s : g.stops) {
                fnv_mix_color(h, s.color);
                fnv_mix_float(h, s.position);
            }
        }
        break;
    case DrawOp::Text:
        fnv_mix_float(h, cmd.font_size);
        fnv_mix_u32(h, static_cast<uint32_t>(cmd.font_weight));
        fnv_mix_u32(h, (cmd.font_italic ? 1u : 0u) |
                       (cmd.lines.under ? 2u : 0u) |
                       (cmd.lines.through ? 4u : 0u) |
                       (cmd.lines.over ? 8u : 0u) | (cmd.lines.skip_ink ? 16u : 0u) |
                       (static_cast<uint32_t>(cmd.lines.under_style) << 5) | (static_cast<uint32_t>(cmd.lines.through_style) << 8) |
                       (static_cast<uint32_t>(cmd.lines.over_style) << 11) | (static_cast<uint32_t>(cmd.font_family) << 14) |
                       (static_cast<uint32_t>(cmd.flow.direction) << 24) | (cmd.flow.joins_before ? 1u << 27 : 0u) | (cmd.flow.joins_after ? 1u << 28 : 0u));
        fnv_mix_u32(h, cmd.font_families ? cmd.font_families->key() : 0u);
        fnv_mix_u64(h, cmd.font_key);
        fnv_mix_float(h, cmd.letter_spacing);
        fnv_mix_float(h, cmd.word_spacing);
        if (cmd.lines.any()) {
            fnv_mix_u32(h, cmd.lines.under_color.to_rgba32());
            fnv_mix_u32(h, cmd.lines.through_color.to_rgba32());
            fnv_mix_u32(h, cmd.lines.over_color.to_rgba32());
            fnv_mix_float(h, cmd.lines.thickness);
            fnv_mix_float(h, cmd.lines.offset);
        }
        fnv_mix_u64(h, cmd.text.size());
        if (!cmd.text.empty()) fnv_mix_bytes(h, cmd.text.data(), cmd.text.size());
        break;
    case DrawOp::Image:
        fnv_mix_u32(h, (cmd.repeat_x ? 1u : 0u) | (cmd.repeat_y ? 2u : 0u));
        mix_if_any(cmd.object);
        mix_if_any(cmd.tile);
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
            fnv_mix_u32(h, static_cast<uint32_t>(cmd.layer->blend) | static_cast<uint32_t>(cmd.layer->composite) << 8 |
                               static_cast<uint32_t>(cmd.layer->luminance) << 16);
            mix_filters(cmd.layer->filters);
        }
        break;
    case DrawOp::PushClip:
        if (cmd.clip_geo) {
            fnv_mix_u32(h, static_cast<uint32_t>(cmd.clip_geo->shape) + (cmd.clip_geo->even_odd ? 0x10u : 0u));
            mix_at(cmd.clip_geo->cx, Place::X);
            mix_at(cmd.clip_geo->cy, Place::Y);
            fnv_mix_float(h, cmd.clip_geo->rx);
            fnv_mix_float(h, cmd.clip_geo->ry);
            fnv_mix_u64(h, cmd.clip_geo->poly.size());
            for (const auto& pt : cmd.clip_geo->poly) {
                mix_at(pt.first, Place::X);
                mix_at(pt.second, Place::Y);
            }
        }
        break;
    case DrawOp::PushTransform:
        for (int i = 0; i < 9; ++i)
            if (!places || !cmd.transform.affine() || (i != 4 && i != 5)) fnv_mix_float(h, cmd.transform.v[i]);
        if (places && cmd.transform.affine()) { // where it puts the corner of its box
            float x = cmd.rect.x, y = cmd.rect.y;
            cmd.transform.map(x, y);
            mix_at(x, Place::X);
            mix_at(y, Place::Y);
        }
        break;
    default:
        break;
    }
    return h;
}

} // namespace

uint64_t hash_draw_cmd(uint64_t h, const DrawCmd& cmd) { return hash_cmd(h, cmd, nullptr); }
uint64_t hash_draw_cmd(uint64_t h, const DrawCmd& cmd, std::vector<Place>& places) { return hash_cmd(h, cmd, &places); }

void TileCache::update_snapshot(const DisplayList& dl, float scale) {
    if (_snapshot && _snapshot->generation == dl.generation && _snapshot->scale == scale) return;
    _snapshot = std::make_shared<const PaintSnapshot>(dl, scale);
    _diffs.clear();
}

const std::vector<Rect>& TileCache::changes_since(const std::shared_ptr<const PaintSnapshot>& from) {
    for (const Diff& d : _diffs) if (d.from == from) return d.changed;
    _diffs.push_back({from, {}});
    diff_snapshots(*from, *_snapshot, _diffs.back().changed);
    return _diffs.back().changed;
}

void TileCache::refresh_tile(const DisplayList& dl, int tile_index, int tile_w, float scale, uint64_t used_tick,
                             std::vector<RasterJob>& jobs) {
    const int th = tile_height_for(dl, tile_index, scale);
    const size_t slot_idx = acquire_slot(tile_index, tile_w, to_scale_key(scale));
    SurfaceTile& slot = _tiles[slot_idx];
    const bool same = slot.painted && slot.index == tile_index && slot.width == tile_w && slot.scale == scale &&
                      slot.height == th;
    slot.last_used = used_tick;
    if (same && slot.generation == dl.generation) {
        ++_hits;
        return;
    }
    slot.generation = dl.generation;
    if (same) {
        const int top = tile_index * kTileHeight;
        const PixelRegion damage = damage_within(*_snapshot, changes_since(slot.painted), {0, top, tile_w, top + th});
        slot.painted = _snapshot;
        if (damage.empty()) {
            ++_hits;
            return;
        }
        ++_misses;
        for (const PixelRect& r : damage.rects()) {
            const PixelRect local{r.x0, r.y0 - top, r.x1, r.y1 - top};
            if (!slot.gl_dirty) slot.gl_damage.add(local);
            jobs.push_back({slot_idx, local});
        }
        return;
    }
    ++_misses;
    slot.index = tile_index;
    slot.width = tile_w;
    slot.height = th;
    slot.scale = scale;
    slot.scale_key = to_scale_key(scale);
    slot.painted = _snapshot;
    slot.gl_dirty = true;
    slot.gl_damage.clear();
    slot.rgba.resize(static_cast<size_t>(tile_w) * static_cast<size_t>(th) * 4u);
    jobs.push_back({slot_idx, {0, 0, tile_w, th}});
}

void TileCache::run_jobs(const DisplayList& dl, FontEngine& fonts, const std::vector<RasterJob>& jobs, float scale) {
    if (jobs.empty()) return;
    std::vector<PixelRect> input; // in document pixels
    input.reserve(jobs.size());
    int64_t total = 0;
    for (const RasterJob& job : jobs) {
        const int top = _tiles[job.slot].index * kTileHeight;
        const PixelRect& a = job.area;
        PixelRect in = raster_input(*_snapshot, {a.x0, a.y0 + top, a.x1, a.y1 + top});
        input.push_back(in.intersect({0, 0, _tiles[job.slot].width, INT32_MAX}));
        total += static_cast<int64_t>(a.x1 - a.x0) * (a.y1 - a.y0);
    }
    _painted_px += static_cast<uint64_t>(total);
    prewarm_areas(dl, *_snapshot, fonts, input);
    const DisplayIndex index(dl.cmds);

    // Paints the area `in` once for the jobs [first, last), whose input it contains.
    auto paint = [&](const PixelRect& in, size_t first, size_t last) {
        const SurfaceTile& only = _tiles[jobs[first].slot];
        const int only_top = only.index * kTileHeight;
        const PixelRect& o = jobs[first].area;
        if (last - first == 1 && in.x0 == o.x0 && in.x1 == o.x1 && in.y0 == o.y0 + only_top && in.y1 == o.y1 + only_top) {
            SoftwareRenderer::render_area(dl, index, fonts, _tiles[jobs[first].slot].rgba.data(), only.width, o, 0.0f,
                                          static_cast<float>(-only_top), scale);
            return;
        }
        // A backdrop blur reads beyond the area, so that part is painted too, but not kept.
        const int w = in.x1 - in.x0, h = in.y1 - in.y0;
        std::vector<uint8_t> tmp(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
        SoftwareRenderer::render_area(dl, index, fonts, tmp.data(), w, {0, 0, w, h},
                                      static_cast<float>(-in.x0), static_cast<float>(-in.y0), scale);
        for (size_t j = first; j < last; ++j) {
            SurfaceTile& slot = _tiles[jobs[j].slot];
            const PixelRect& a = jobs[j].area;
            const int top = slot.index * kTileHeight;
            for (int y = a.y0; y < a.y1; ++y)
                std::memcpy(slot.rgba.data() + (static_cast<size_t>(y) * static_cast<size_t>(slot.width) + static_cast<size_t>(a.x0)) * 4u,
                            tmp.data() + (static_cast<size_t>(y + top - in.y0) * static_cast<size_t>(w) + static_cast<size_t>(a.x0 - in.x0)) * 4u,
                            static_cast<size_t>(a.x1 - a.x0) * 4u);
        }
    };
    auto run = [&](size_t j) { paint(input[j], j, j + 1); };

    // Wide blurs make every tile paint nearly the whole stack of layers. If that needs too much memory at the same
    // time, neighbouring tiles share one pass, and the passes follow each other.
    const int64_t limit = static_cast<int64_t>(_surface_limit ? _surface_limit : active_memory_profile().tile_cache_max_bytes * 2u) / 4;
    int64_t surfaces = 0;
    if (jobs.size() > 1) for (const PixelRect& in : input) surfaces += layer_pixels(*_snapshot, in);
    if (surfaces > limit) {
        for (size_t first = 0; first < jobs.size();) {
            PixelRect in = input[first];
            size_t last = first + 1;
            for (; last < jobs.size(); ++last) {
                const PixelRect& n = input[last];
                const PixelRect u{std::min(in.x0, n.x0), std::min(in.y0, n.y0), std::max(in.x1, n.x1), std::max(in.y1, n.y1)};
                if (static_cast<int64_t>(u.x1 - u.x0) * (u.y1 - u.y0) > limit) break;
                in = u;
            }
            paint(in, first, last);
            ++_shared_passes;
            first = last;
        }
        return;
    }
    constexpr int64_t kSerialPixels = 128 * 1024; // less than this is done before other threads have started
    if (jobs.size() == 1 || total <= kSerialPixels) {
        for (size_t j = 0; j < jobs.size(); ++j) run(j);
        return;
    }
    global_thread_pool().parallel_for(jobs.size(), run);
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
    _snapshot.reset();
    _diffs.clear();
    _last_w = 0;
}

void TileCache::prepare(const DisplayList& dl, FontEngine& fonts, int tile_w,
                        float scroll_y, float view_h, int scroll_dir, int overscan_budget,
                        float scale) {
    if (tile_w <= 0 || view_h <= 0.0f) return;
    const float s = std::clamp(scale, 0.2f, 4.0f);
    const int sk = to_scale_key(s);

    // Only drop all tiles when tile geometry or scale changes; when only dl.generation
    // bumps, keep cached tiles and repaint what differs!
    if (tile_w != _last_w || sk != _last_scale_key) {
        clear();
        _last_w = tile_w;
        _last_scale_key = sk;
    }
    update_snapshot(dl, s);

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

    // Keep the visible tiles that exist when others have to go.
    for (int idx = first_tile; idx <= last_tile; ++idx)
        if (SurfaceTile* t = find_slot_any_gen(idx, tile_w, sk)) t->last_used = _frame_tick;
    trim_to_max_tiles();
    _tiles.reserve(_max_tiles);

    std::vector<RasterJob> jobs;
    for (int idx = first_tile; idx <= last_tile; ++idx) refresh_tile(dl, idx, tile_w, s, _frame_tick, jobs);

    if (overscan_budget > 0) {
        const std::array<int, 3> candidates = (scroll_dir >= 0)
            ? std::array<int, 3>{last_tile + 1, last_tile + 2, first_tile - 1}
            : std::array<int, 3>{first_tile - 1, first_tile - 2, last_tile + 1};

        int built = 0;
        for (int cand : candidates) {
            if (built >= overscan_budget) break;
            if (cand < 0 || cand > max_tile) continue;
            const size_t before = jobs.size();
            refresh_tile(dl, cand, tile_w, s, _frame_tick - 1, jobs);
            if (jobs.size() > before) ++built;
        }
    }
    run_jobs(dl, fonts, jobs, s);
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
    update_snapshot(dl, s);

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

        _frame_tick += 2;
        for (int idx = first_tile; idx <= last_tile; ++idx) {
            if (SurfaceTile* t = find_tile(idx, dl.generation, tile_w, s)) {
                t->last_used = _frame_tick;
            }
        }
        trim_to_max_tiles();

        std::vector<RasterJob> jobs;
        refresh_tile(dl, cand, tile_w, s, _frame_tick - 1, jobs);
        if (jobs.empty()) continue;
        run_jobs(dl, fonts, jobs, s);
        return true;
    }

    return false;
}

} // namespace brwsr
