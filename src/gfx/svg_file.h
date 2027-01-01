// SVG files that <use> elements of a page take parts of (SVG 2, 5.5)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "gfx/image.h"

#include <string_view>

namespace brwsr {

// Parses the file and matches the rules of its own sheets. Its elements are in `svg_doc`, it has no picture; null without an <svg>.
std::shared_ptr<Image> load_svg_file(const uint8_t* data, size_t len, std::string url);
bool is_svg_file_type(std::string_view content_type);

// The file that a <use> refers to: in the page, or in `in` if that is its own file. Null if there is none, or not yet.
std::shared_ptr<const Image> svg_file_of(const Node* use, const SvgDocument* in);
std::string_view svg_href(const Node* n);
bool takes_svg_picture(const Node* n); // <image> and <feImage>
// For a <use> whose reference has the address of its own page before the fragment
std::shared_ptr<Image> svg_own_page();
bool is_own_page(const Node* use);
// By the fragment of a reference to the file, the whole file without one
const Node* svg_file_target(const SvgDocument& file, std::string_view id);

} // namespace brwsr
