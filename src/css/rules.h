// Text of style sheets taken apart into rules, for the CSS Object Model
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace brwsr {

// What a list of rules or declarations is made of (CSS Syntax 5.4): `head { block }`, or `head` up to a semicolon
struct CssItem {
    std::string_view head; // without white space and comments around it
    std::string block;     // text between the braces; what is open at the end of the sheet is closed
    bool has_block = false;
};

// in_block: of the text between braces, where a semicolon ends everything
std::vector<CssItem> css_items(std::string_view text, bool in_block = true);

// Position behind the comment, string, escape or character at i
size_t css_token_end(std::string_view s, size_t i);

} // namespace brwsr
