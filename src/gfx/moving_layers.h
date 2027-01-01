// Divides what a page paints into the layers that move in their own way when it scrolls
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "gfx/display_list.h"

namespace brwsr {

// Encloses in the list of the painter what a fixed or sticky box paints
DrawCmd push_move_cmd(bool fixed, const StickyRange& y = {});
// The same around a box that moves with what it is in, but shall not be drawn into the tiles of the page; not in a group
DrawCmd push_own_cmd(OwnKind kind);
DrawCmd pop_move_cmd();

// Takes `cmds` apart, which are in the order of painting. All that scrolls goes to out.cmds, unless it lies above
// something that moves in another way: that and each such box go to out.layers.
void split_moving_layers(std::vector<DrawCmd> cmds, DisplayList& out);

// The reverse for a window of w x h px into the page, scrolled by `scroll`, in its coordinates. Boxes that move are still marked.
void flatten_layers(DisplayList& list, float scroll, float w, float h);

} // namespace brwsr
