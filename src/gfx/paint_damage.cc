// Finds the parts of a page that changed between two display lists
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/paint_damage.h"

#include "gfx/blur.h"
#include "gfx/display_index.h"
#include "gfx/layer_ops.h"
#include "gfx/tile_cache.h"

#include <algorithm>
#include <cmath>

namespace brwsr {

namespace {

// Rows and columns a backdrop may read beyond the painted area; blurs wider than this end there.
constexpr int kMaxBackdropMargin = 512;

int64_t area_of(const PixelRect& r) {
    return r.empty() ? 0 : static_cast<int64_t>(r.x1 - r.x0) * (r.y1 - r.y0);
}

PixelRect join(const PixelRect& a, const PixelRect& b) {
    return {std::min(a.x0, b.x0), std::min(a.y0, b.y0), std::max(a.x1, b.x1), std::max(a.y1, b.y1)};
}

PixelRect grow(const PixelRect& r, int m) { return {r.x0 - m, r.y0 - m, r.x1 + m, r.y1 + m}; }

PixelRect to_pixels(const Rect& r, float pad) {
    auto px = [](float v) { return static_cast<int>(std::clamp(v, -1e9f, 1e9f)); };
    return {px(std::floor(r.x - pad)), px(std::floor(r.y - pad)), px(std::ceil(r.x + r.w + pad)), px(std::ceil(r.y + r.h + pad))};
}

uint64_t mix(uint64_t h, uint64_t v) {
    h = (h ^ v) * 0x9E3779B97F4A7C15ULL;
    return h ^ (h >> 32);
}

} // namespace

void PixelRegion::add(PixelRect r) {
    if (r.empty()) return;
    // Rects that overlap, or would waste little, become one.
    for (size_t i = 0; i < _rects.size();) {
        const PixelRect u = join(_rects[i], r);
        if (!_rects[i].intersect(r).empty() || area_of(u) <= area_of(_rects[i]) + area_of(r) + 4096) {
            r = u;
            _rects.erase(_rects.begin() + static_cast<ptrdiff_t>(i));
            i = 0;
        } else {
            ++i;
        }
    }
    _rects.push_back(r);
    if (_rects.size() <= kMaxRects) return;
    size_t bi = 0, bj = 1;
    int64_t best = INT64_MAX;
    for (size_t i = 0; i < _rects.size(); ++i) {
        for (size_t j = i + 1; j < _rects.size(); ++j) {
            const int64_t waste = area_of(join(_rects[i], _rects[j])) - area_of(_rects[i]) - area_of(_rects[j]);
            if (waste < best) { best = waste; bi = i; bj = j; }
        }
    }
    const PixelRect u = join(_rects[bi], _rects[bj]);
    _rects.erase(_rects.begin() + static_cast<ptrdiff_t>(bj));
    _rects.erase(_rects.begin() + static_cast<ptrdiff_t>(bi));
    add(u);
}

void PixelRegion::clip(const PixelRect& to) {
    for (PixelRect& r : _rects) r = r.intersect(to);
    _rects.erase(std::remove_if(_rects.begin(), _rects.end(), [](const PixelRect& r) { return r.empty(); }), _rects.end());
}

int64_t PixelRegion::area() const {
    int64_t sum = 0;
    for (const PixelRect& r : _rects) sum += area_of(r);
    return sum;
}

PaintSnapshot::PaintSnapshot(const DisplayList& dl, float raster_scale)
    : generation(dl.generation), scale(raster_scale), clear_color(dl.clear_color) {
    constexpr float kFar = 1e9f;
    struct State {
        uint64_t context = 14695981039346656037ULL;
        Rect     clip{-kFar, -kFar, 2.0f * kFar, 2.0f * kFar}; // in document pixels
    };
    struct Group {
        State  outer;
        size_t clip_base;
        float  m[6];
        float  scale;
        float  spread;
        size_t item;
        Rect   bounds;
        int    layer;
    };
    State st;
    float m[6] = {raster_scale, 0.0f, 0.0f, raster_scale, 0.0f, 0.0f};
    float unit = raster_scale; // largest scale of `m`
    float spread = 0.0f;       // how far the filters of the open layers carry content, in pixels
    std::vector<State> clips;
    std::vector<Group> groups;
    int layer = -1; // innermost open one
    items.reserve(dl.cmds.size());

    auto extent = [&](const Rect& r) -> Rect {
        const Rect d = rect_transform(m, r);
        return {d.x - spread, d.y - spread, d.w + spread * 2.0f, d.h + spread * 2.0f};
    };
    auto visible = [&](const Rect& r) { return rect_intersect(extent(r), st.clip); };
    auto close_group = [&]() {
        const Group g = groups.back();
        groups.pop_back();
        clips.resize(g.clip_base);
        st = g.outer;
        std::copy(g.m, g.m + 6, m);
        unit = g.scale;
        spread = g.spread;
        layer = g.layer;
        items[g.item].bounds = g.bounds;
        // The end is an item too, so that joining or splitting groups counts as a change.
        items.push_back({mix(items[g.item].hash, 1), g.bounds, items[g.item].cmd, unit});
        if (!groups.empty()) groups.back().bounds = rect_union(groups.back().bounds, g.bounds);
    };

    for (size_t i = 0; i < dl.cmds.size(); ++i) {
        const DrawCmd& cmd = dl.cmds[i];
        switch (cmd.op) {
        case DrawOp::PushClip:
            clips.push_back(st);
            st.clip = visible(cmd.rect);
            st.context = hash_draw_cmd(st.context, cmd);
            continue;
        case DrawOp::PopClip:
            if (clips.size() > (groups.empty() ? 0u : groups.back().clip_base)) {
                st = clips.back();
                clips.pop_back();
            }
            continue;
        case DrawOp::PushTransform:
        case DrawOp::PushLayer: {
            Group g{st, clips.size(), {}, unit, spread, items.size(), {}, layer};
            // These layers change all that the group has painted so far
            if (cmd.layer && cmd.layer->covers_group() && !groups.empty()) g.bounds = groups.back().bounds;
            std::copy(m, m + 6, g.m);
            groups.push_back(g);
            st.context = hash_draw_cmd(st.context, cmd);
            items.push_back({st.context, {}, static_cast<uint32_t>(i), unit});
            if (cmd.op == DrawOp::PushLayer) {
                if (cmd.layer) spread += filter_outset(cmd.layer->filters) * unit;
                layers.push_back({items.size() - 1, spread, layer});
                layer = static_cast<int>(layers.size()) - 1;
                continue;
            }
            const float* t = cmd.transform;
            if (!std::all_of(t, t + 6, [](float v) { return std::isfinite(v); })) {
                st.clip = {}; // not drawn
                continue;
            }
            const float n[6] = {m[0] * t[0] + m[2] * t[1], m[1] * t[0] + m[3] * t[1],
                                m[0] * t[2] + m[2] * t[3], m[1] * t[2] + m[3] * t[3],
                                m[0] * t[4] + m[2] * t[5] + m[4], m[1] * t[4] + m[3] * t[5] + m[5]};
            std::copy(n, n + 6, m);
            unit = std::max(std::hypot(m[0], m[1]), std::hypot(m[2], m[3]));
            continue;
        }
        case DrawOp::PopTransform:
        case DrawOp::PopLayer:
            if (!groups.empty()) close_group();
            continue;
        default:
            break;
        }
        if (st.clip.empty()) continue;
        Rect ink = cmd_ink_bounds(cmd);
        if (cmd.op == DrawOp::Text && unit > 0.0f && cmd.font_size > 0.0f) {
            // Glyphs come in whole pixel sizes, so a run can get wider than its layout.
            const float want = cmd.font_size * unit;
            ink.w += cmd.rect.w * (std::max(1.0f, std::clamp(std::round(want), 6.0f, 128.0f) / want) * 1.1f - 1.0f);
        }
        const Rect r = visible(ink);
        if (r.empty()) continue;
        items.push_back({hash_draw_cmd(st.context, cmd), r, static_cast<uint32_t>(i), unit});
        if (!groups.empty()) groups.back().bounds = rect_union(groups.back().bounds, r);
        if (cmd.op == DrawOp::BackdropBlur)
            backdrops.push_back({r, rect_intersect(extent(ink), State().clip), std::min(blur_margin(cmd.blur * unit * 0.5f), kMaxBackdropMargin)});
    }
    while (!groups.empty()) close_group();
}

void diff_snapshots(const PaintSnapshot& a, const PaintSnapshot& b, std::vector<Rect>& changed) {
    if (a.clear_color.r != b.clear_color.r || a.clear_color.g != b.clear_color.g ||
        a.clear_color.b != b.clear_color.b || a.clear_color.a != b.clear_color.a || a.scale != b.scale) {
        changed.push_back({-1e9f, -1e9f, 2e9f, 2e9f});
        return;
    }
    size_t lo = 0, ea = a.items.size(), eb = b.items.size();
    while (lo < ea && lo < eb && a.items[lo].hash == b.items[lo].hash) ++lo;
    while (ea > lo && eb > lo && a.items[ea - 1].hash == b.items[eb - 1].hash) { --ea; --eb; }

    // Items found in both lists in the same order are unchanged; everything else is damage.
    std::vector<std::pair<uint64_t, size_t>> old;
    old.reserve(ea - lo);
    for (size_t i = lo; i < ea; ++i) old.emplace_back(a.items[i].hash, i);
    std::sort(old.begin(), old.end());
    size_t next = lo;
    auto skip_to = [&](size_t end) {
        for (; next < end; ++next) if (!a.items[next].bounds.empty()) changed.push_back(a.items[next].bounds);
    };
    for (size_t i = lo; i < eb; ++i) {
        const PaintItem& it = b.items[i];
        const auto at = std::lower_bound(old.begin(), old.end(), std::make_pair(it.hash, next));
        if (at != old.end() && at->first == it.hash) {
            skip_to(at->second);
            next = at->second + 1;
        } else if (!it.bounds.empty()) {
            changed.push_back(it.bounds);
        }
    }
    skip_to(ea);
}

PixelRegion damage_within(const PaintSnapshot& now, const std::vector<Rect>& changed, const PixelRect& area) {
    const PixelRect around = raster_input(now, area); // changes outside of it cannot be seen in the area
    PixelRegion region;
    for (const Rect& r : changed) {
        region.add(to_pixels(r, 2.0f).intersect(around));
        if (region.rects().size() == 1 && area_of(region.rects()[0]) == area_of(around)) break;
    }
    for (const auto& b : now.backdrops) {
        const PixelRect source = to_pixels(b.source, 0.0f), shown = to_pixels(b.rect, 0.0f).intersect(around);
        if (shown.empty()) continue;
        const std::vector<PixelRect> below = region.rects();
        for (const PixelRect& r : below) {
            const PixelRect hit = r.intersect(source);
            if (!hit.empty()) region.add(grow(hit, b.margin).intersect(shown));
        }
    }
    region.clip(area);
    return region;
}

PixelRect raster_input(const PaintSnapshot& snap, const PixelRect& area) {
    PixelRect need = area;
    const PixelRect limit = grow(area, kMaxBackdropMargin);
    for (size_t i = snap.backdrops.size(); i-- > 0;) {
        const PaintSnapshot::Backdrop& b = snap.backdrops[i];
        const PixelRect hit = need.intersect(to_pixels(b.rect, 0.0f));
        if (!hit.empty()) need = join(need, grow(hit, b.margin).intersect(to_pixels(b.source, 0.0f))).intersect(limit);
    }
    return need;
}

int64_t layer_pixels(const PaintSnapshot& snap, const PixelRect& area) {
    std::vector<int64_t> sum(snap.layers.size());
    int64_t most = 0;
    for (size_t i = 0; i < sum.size(); ++i) {
        const PaintSnapshot::Layer& l = snap.layers[i];
        const int reach = static_cast<int>(std::min(std::ceil(l.reach), 1e8f));
        sum[i] = area_of(to_pixels(snap.items[l.item].bounds, 0.0f).intersect(grow(area, reach)));
        if (sum[i] > 0 && l.parent >= 0) sum[i] += sum[static_cast<size_t>(l.parent)];
        most = std::max(most, sum[i]);
    }
    return most;
}

} // namespace brwsr
