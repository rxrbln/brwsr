// LayoutBox tree to viewport-independent layered DisplayList painter
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "gfx/display_list.h"
#include "layout/layout.h"

#include <functional>

namespace brwsr {

// Builds document-space scrollable commands (`out.cmds`) and what moves in another way above
// them (`out.layers`) once per layout/style change (independent of scroll).
// When `transparent_canvas` is true (nested browsing contexts such as <iframe>),
// transparent root/body backgrounds preserve a transparent canvas per HTML §15.3.2
// and CSS Backgrounds & Borders L3 §2.11.2 instead of defaulting to opaque white.
// Boxes with a filter or a backdrop for which `own_layer` is true are kept out of out.cmds like those that move.
using OwnLayer = std::function<bool(const LayoutBox&)>;
void build_display_list(const LayoutBox* root, DisplayList& out, bool transparent_canvas = false, FontEngine* fonts = nullptr, const OwnLayer& own_layer = {});

// A picture of w x h pixels of a box and all in it, as it stands on `area` of the page
std::shared_ptr<Image> draw_box_picture(const LayoutBox& box, const Rect& area, int w, int h, FontEngine& fonts);

// What a box leaves visible of its children, in the coordinates of the layout; false if that is all
bool visible_part(const LayoutBox& box, Rect& out);

} // namespace brwsr
