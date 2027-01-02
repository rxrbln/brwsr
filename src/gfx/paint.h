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
// Asked for boxes with effects or transforms, and for all others too if some changed their place:
// what is not None is kept out of out.cmds like boxes that move.
struct OwnLayer {
    std::function<OwnKind(const LayoutBox&)> kind;
    bool places = false;
};
void build_display_list(const LayoutBox* root, DisplayList& out, bool transparent_canvas = false, FontEngine* fonts = nullptr, const OwnLayer& own_layer = {});

// A picture of w x h pixels of a box and all in it, as it stands on `area` of the page
std::shared_ptr<Image> draw_box_picture(const LayoutBox& box, const Rect& area, int w, int h, FontEngine& fonts);

// The elements with a `view-transition-name`, as far as they are painted
std::vector<const Node*> named_in_paint_order(const LayoutBox& root);

// The same for the old state of a view transition: with what of it is painted outside, which is in `place` then, from the corner of
// the border box; without the boxes that have a picture of their own. Of the root box it is what is seen of the page in `view`
std::shared_ptr<Image> draw_element_picture(const LayoutBox& box, const Rect& view, float scale, FontEngine& fonts, Rect& place);

// What a box leaves visible of its children, in the coordinates of the layout; false if that is all
bool visible_part(const LayoutBox& box, Rect& out);

// A picture of a mask; that of a <mask> has its place in pixels. Without effect is a reference to nothing
struct MaskPicture {
    std::shared_ptr<Image> image;
    Rect at;
};

// The layers of a mask on w x h transparent pixels: for an element of an <svg> with these boxes; `all` is for mask-clip: no-clip
void draw_svg_mask_layers(const FillStyle& m, const std::vector<MaskPicture>& pictures, const Rect& stroke, const Rect& fill, const Rect& view, const Rect& all, float font_size, const Planar& to_px, uint8_t* rgba, int w, int h);

} // namespace brwsr
