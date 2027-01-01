// Dependency-free SVG vector rasterizer (inline <svg> and image/svg+xml)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/color.h"
#include "gfx/display_list.h"
#include "gfx/font.h"
#include "gfx/image.h"
#include "html/dom.h"

#include <string_view>

namespace brwsr {

enum class MaskMode : uint8_t;

// Memory that the picture of one <svg> may take.
size_t svg_picture_bytes();

// Rounds a size to pixels. One that needs more memory than that is made smaller in the same ratio.
void fit_svg_picture(float& w, float& h);

// Rasterizes an inline <svg> DOM subtree into an RGBA8 Image for a box of this size. Very large ones get fewer pixels.
// An open one is as large as what it draws, see Image::svg_reach.
bool rasterize_svg_node(const Node* svg_node, int target_w, int target_h, const SvgColors& colors,
                        Image& out, FontEngine* fonts = nullptr, const std::shared_ptr<const CustomPropMap>& vars = nullptr, bool as_image = false, bool open = false);

// How far an <svg> with overflow: visible draws beyond its box
SvgReach svg_reach(const Node* svg_node, int target_w, int target_h, const SvgColors& colors, FontEngine* fonts,
                   const std::shared_ptr<const CustomPropMap>& vars);

// Parses and rasterizes a standalone SVG document (e.g. <img src="...svg"> or data:image/svg+xml).
bool decode_svg(std::string_view svg_xml, int target_w, int target_h, Color current_color,
                Image& out, FontEngine* fonts = nullptr);

// What a <mask> leaves of a box at the origin, as the alpha of a picture. `at` is where that is; nothing of it is outside of
// `limit`. Null draws nothing and masks all (as for an ID of no <mask>).
struct SvgMaskUse {
    const Node* mask = nullptr;
    Rect box, limit;
    MaskMode mode{}; // match-source
    Color current = Color::black();
    std::shared_ptr<const CustomPropMap> vars;
};
std::shared_ptr<Image> draw_svg_mask(const SvgMaskUse& use, FontEngine* fonts, Rect& at);

// The image drawn at another size if it comes from an SVG file, else the image itself (thread-safe).
std::shared_ptr<Image> svg_at_size(const std::shared_ptr<Image>& img, float w, float h);

// Materializes a deferred below-the-fold inline <svg> Image on demand (thread-safe).
bool materialize_deferred_svg(Image& img, FontEngine* fonts = nullptr);

} // namespace brwsr
