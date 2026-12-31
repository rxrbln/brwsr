// Finds the parts of a page that changed between two display lists
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "gfx/display_list.h"
#include "gfx/path_raster.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace brwsr {

// A few disjoint pixel rectangles that together cover everything added.
class PixelRegion {
public:
    void add(PixelRect r);
    void clip(const PixelRect& to);
    void clear() { _rects.clear(); }
    bool empty() const { return _rects.empty(); }
    const std::vector<PixelRect>& rects() const { return _rects; }
    int64_t area() const;

private:
    static constexpr size_t kMaxRects = 8; // more are merged, as every rect is a pass over the display list
    std::vector<PixelRect> _rects;
};

// One drawing command or group border: what it draws and where, in document pixels.
struct PaintItem {
    uint64_t hash = 0;     // of the command and all groups and clips around it
    Rect     bounds;
    uint32_t cmd = 0;      // index in the display list
    float    scale = 1.0f; // from command units to pixels
};

// What a display list paints at one scale. Later lists are compared with it.
struct PaintSnapshot {
    struct Backdrop {
        Rect rect;       // visible part
        Rect source;     // what it reads, also where a clip hides the element
        int  margin = 0; // distance over which it spreads what is below
    };

    struct Layer {
        size_t item = 0;     // of the group, for its bounds
        float  reach = 0.0f; // distance over which it and the layers around it spread content
        int    parent = -1;
    };

    PaintSnapshot(const DisplayList& dl, float raster_scale);

    uint64_t generation = 0;
    float    scale = 1.0f;
    Color    clear_color;
    std::vector<PaintItem> items;
    std::vector<Backdrop>  backdrops; // in paint order
    std::vector<Layer>     layers;    // every layer after its parent
};

// Adds the bounds of everything that `a` and `b` do not paint the same way and in the same order.
void diff_snapshots(const PaintSnapshot& a, const PaintSnapshot& b, std::vector<Rect>& changed);

// The part of `area` to paint again after changes in `changed`, including backdrops that show them.
PixelRegion damage_within(const PaintSnapshot& now, const std::vector<Rect>& changed, const PixelRect& area);

// The area that has to be painted to get the right pixels in `area`, larger if a backdrop blur reads beyond it.
PixelRect raster_input(const PaintSnapshot& snap, const PixelRect& area);

// Pixels of the layer surfaces that exist at the same time while `area` is painted.
int64_t layer_pixels(const PaintSnapshot& snap, const PixelRect& area);

} // namespace brwsr
