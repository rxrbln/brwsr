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
std::unique_ptr<Document> parse_html(std::string_view html);
void parse_html_fragment(Document& doc, Node* container, std::string_view html);

} // namespace brwsr
