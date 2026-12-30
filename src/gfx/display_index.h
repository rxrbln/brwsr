// Extents of display list commands and groups, shared by the renderers and the tile cache
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "gfx/display_list.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace brwsr {

inline Rect rect_intersect(const Rect& a, const Rect& b) {
    const float x0 = a.x > b.x ? a.x : b.x;
    const float y0 = a.y > b.y ? a.y : b.y;
    const float x1 = a.x + a.w < b.x + b.w ? a.x + a.w : b.x + b.w;
    const float y1 = a.y + a.h < b.y + b.h ? a.y + a.h : b.y + b.h;
    return {x0, y0, x1 > x0 ? x1 - x0 : 0.0f, y1 > y0 ? y1 - y0 : 0.0f};
}

// Smallest rect holding both; an empty rect adds nothing.
Rect rect_union(const Rect& a, const Rect& b);

// Axis-aligned bounds of `r` mapped by the affine matrix [a, b, c, d, tx, ty].
Rect rect_transform(const float m[6], const Rect& r);

// Area a drawing command can touch, in its own coordinates. Empty for push and pop commands.
Rect cmd_ink_bounds(const DrawCmd& cmd);

// One PushTransform .. PopTransform or PushLayer .. PopLayer range.
struct GroupInfo {
    size_t start = 0;      // index of the push command
    size_t end = 0;        // index of the matching pop, or the command count if it is missing
    Rect   content;        // ink bounds of the content in the coordinates inside the group
    // Smallest and largest text size inside, in the coordinates inside the group; 0 without text.
    float  min_font = 0.0f, max_font = 0.0f;
};

class DisplayIndex {
public:
    DisplayIndex() = default;
    explicit DisplayIndex(const std::vector<DrawCmd>& cmds) { build(cmds); }

    void build(const std::vector<DrawCmd>& cmds);
    const GroupInfo* group_at(size_t cmd_index) const;

private:
    std::vector<GroupInfo> _groups; // sorted by start
};

} // namespace brwsr
