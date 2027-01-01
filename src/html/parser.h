// HTML5 tokenizer and tree builder
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "html/dom.h"

#include <memory>
#include <string>
#include <string_view>

namespace brwsr {

std::string decode_html_entities(std::string_view input);
// With `scripting` the content of <noscript> is text
std::unique_ptr<Document> parse_html(std::string_view html, bool scripting = false);
// Replaces the content of `container` by what `html` is inside of `context`, by default the container itself
void parse_html_fragment(Document& doc, Node* container, std::string_view html, const Node* context = nullptr, bool scripting = false);
// Elements nest as written. Names are in lower case here, too
void parse_xml(Document& doc, Node* container, std::string_view xml);

} // namespace brwsr
