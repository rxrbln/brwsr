// Geometry shared by the software and GL renderers: pixel snapping and image placement
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/shape_math.h"

#include <algorithm>
#include <cmath>

namespace brwsr {

Rect snap_rect(const Rect& r) {
    if (r.empty()) return r;
    const float x0 = std::round(r.x), y0 = std::round(r.y);
    return {x0, y0, std::max(1.0f, std::round(r.x + r.w) - x0), std::max(1.0f, std::round(r.y + r.h) - y0)};
}

ImagePlacement place_image(const DrawCmd& cmd, const Rect& tile, const Rect& dst) {
    ImagePlacement p;
    if (!tile.empty()) {
        p.area = snap_rect(dst);
        p.cell = {std::round(tile.x), std::round(tile.y), tile.w, tile.h};
        return p;
    }
    Rect r = dst;
    const float src_ar = static_cast<float>(cmd.image->width) / static_cast<float>(std::max(1, cmd.image->height));
    const float dst_ar = dst.w / std::max(0.001f, dst.h);
    if (cmd.object_fit == ObjectFit::Cover) {
        if (src_ar > dst_ar) {
            p.u0 = (1.0f - dst_ar / src_ar) * 0.5f;
            p.u1 = 1.0f - p.u0;
        } else {
            p.v0 = (1.0f - src_ar / dst_ar) * 0.5f;
            p.v1 = 1.0f - p.v0;
        }
    } else if (cmd.object_fit == ObjectFit::Contain) {
        if (src_ar > dst_ar) {
            r.h = dst.w / src_ar;
            r.y += (dst.h - r.h) * 0.5f;
        } else {
            r.w = dst.h * src_ar;
            r.x += (dst.w - r.w) * 0.5f;
        }
    }
    p.area = p.cell = snap_rect(r);
    return p;
}

} // namespace brwsr
