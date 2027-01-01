// The text of an element as rendered, for innerText: HTML 3.2.7; also of a selection
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "css/style.h"

#include <string>

namespace brwsr {

struct Node;

// `styles` has the elements that are rendered. False, and no text, if `root` is not one of them.
bool rendered_text(const Node& root, const StyleMap& styles, std::string& out);

// A part of a document: bytes of a text, children of an element
struct TextSpan {
    const Node* start;
    size_t from;
    const Node* end; // not before the start
    size_t to;
};
bool rendered_text(const TextSpan& span, const StyleMap& styles, std::string& out);

} // namespace brwsr
