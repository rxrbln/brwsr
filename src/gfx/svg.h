// Dependency-free SVG vector rasterizer (inline <svg> and image/svg+xml)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/color.h"
#include "gfx/font.h"
#include "gfx/image.h"
#include "html/dom.h"

#include <string_view>

namespace brwsr {

// Memory that the picture of one <svg> may take.
size_t svg_picture_bytes();

// Rounds a size to pixels. One that needs more memory than that is made smaller in the same ratio.
void fit_svg_picture(float& w, float& h);

// Rasterizes an inline <svg> DOM subtree into an RGBA8 Image for a box of this size. Very large ones get fewer pixels.
bool rasterize_svg_node(const Node* svg_node, int target_w, int target_h, const SvgColors& colors,
                        Image& out, FontEngine* fonts = nullptr, const std::shared_ptr<const CustomPropMap>& vars = nullptr, bool as_image = false);

// Parses and rasterizes a standalone SVG document (e.g. <img src="...svg"> or data:image/svg+xml).
bool decode_svg(std::string_view svg_xml, int target_w, int target_h, Color current_color,
                Image& out, FontEngine* fonts = nullptr);

// The image drawn at another size if it comes from an SVG file, else the image itself (thread-safe).
std::shared_ptr<Image> svg_at_size(const std::shared_ptr<Image>& img, float w, float h);

// Materializes a deferred below-the-fold inline <svg> Image on demand (thread-safe).
bool materialize_deferred_svg(Image& img, FontEngine* fonts = nullptr);

} // namespace brwsr
