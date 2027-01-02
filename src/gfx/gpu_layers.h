// What a GPU compositor draws above the page tiles: pictures of the layers of their own, moved, turned and
// faded by the GPU, and planes that the software rasterizer paints the other layers and the chrome into
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "gfx/display_list.h"
#include "gfx/font.h"
#include "gfx/sw_raster.h"
#include "gfx/tile_cache.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <vector>

namespace brwsr {

struct RowSpan {
    int y0 = 0, y1 = 0;
    bool empty() const { return y1 <= y0; }
    RowSpan unite(RowSpan o) const {
        if (empty()) return o;
        if (o.empty()) return *this;
        return {std::min(y0, o.y0), std::max(y1, o.y1)};
    }
};

class GpuLayers {
public:
    // Premultiplied RGBA at the size of the drawable
    struct Plane {
        std::vector<uint8_t> rgba;
        int      w = 0, h = 0;
        uint64_t key = 0;
        uint64_t version = 0; // goes up when the pixels change
        RowSpan  rows;        // that may hold content
    };
    struct Step {
        int      plane = -1;  // draws this plane, or else the picture
        uint32_t picture = 0;
        float    x[4] = {}, y[4] = {}; // corners in device pixels: top left, top right, bottom left, bottom right
        float    opacity = 1.0f;
        int      clip[4] = {}; // x0, y0, x1, y1 in device pixels
        bool     exact = false; // one texel per pixel
    };
    struct NewPicture {
        uint32_t id = 0;
        int      w = 0, h = 0;
        const uint8_t* rgba = nullptr; // valid until the next plan()
    };

    static constexpr size_t kMaxPlanes = 4;
    static constexpr size_t kMaxPictureBytes = size_t{128} << 20;

    // What to draw above the tiles, in order, for a drawable of `pw` x `ph` pixels with `s` per window unit
    void plan(const DisplayList& dl, FontEngine& fonts, const ViewTransform& vt,
              const std::vector<DrawCmd>& chrome, int pw, int ph, float s);

    const std::vector<Step>& steps() const { return _steps; }
    std::vector<Plane>& planes() { return _planes; }
    const std::vector<NewPicture>& added() const { return _added; }
    const std::vector<uint32_t>& dropped() const { return _dropped; }
    // Layers whose pictures were painted, of all plan() calls
    uint64_t pictures_painted() const { return _painted; }
    void clear();

private:
    struct Picture {
        uint32_t id = 0;
        int      x = 0, y = 0, w = 0, h = 0; // in pixels of `scale`
        float    scale = 1.0f;
        float    at_x = 0.0f, at_y = 0.0f;   // of the places when painted
        std::vector<Place> places;
        uint64_t used = 0;
        LayerBitmap bitmap;                  // until it is uploaded
    };
    // How a part of a layer of its own is drawn, see own_plan()
    struct OwnPlan {
        size_t from = 0, to = 0;  // what is in it
        Planar to_device;         // from the coordinates of the content
        float  opacity = 1.0f;
        float  clip[4] = {};      // x0, y0, x1, y1
    };

    bool own_plan(const MovingLayer& l, const ViewTransform& vt, float s, const float page_clip[4],
                  std::vector<OwnPlan>& out) const;
    bool part_step(const MovingLayer& l, const OwnPlan& p, FontEngine& fonts, int pw, int ph, std::vector<Step>& out);
    const Picture* picture(const MovingLayer& l, const OwnPlan& p, FontEngine& fonts, float scale, int pw, int ph,
                           float& dx, float& dy);
    void paint_plane(size_t index, const DisplayList& dl, const std::vector<size_t>& layers, FontEngine& fonts,
                     const ViewTransform& vt, const std::vector<DrawCmd>* chrome, int pw, int ph, float s);
    void drop(std::multimap<uint64_t, Picture>::iterator it);

    std::vector<Step>  _steps;
    std::vector<Plane> _planes;
    std::vector<NewPicture> _added;
    std::vector<uint32_t>   _dropped;
    std::vector<uint32_t>   _free_ids;
    uint32_t _next_id = 1;
    std::multimap<uint64_t, Picture> _pictures; // by the hash of their content
    size_t   _picture_bytes = 0;
    uint64_t _frame = 0, _painted = 0;
};

} // namespace brwsr
