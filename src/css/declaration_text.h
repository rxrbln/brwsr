// Text of CSS declarations for scripts: element.style, cssText (CSSOM 6.7.2)
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "css/css.h"

#include <string>
#include <string_view>
#include <vector>

namespace brwsr {

std::string css_value_text(std::string_view prop, std::string_view val);
// Whether a known property takes this value
bool is_valid_declaration(std::string_view prop, std::string_view val, bool quirks);
// Where the text of a block is from: plain text is what style_text() gives, nothing of it has to be checked again
enum class StyleText : uint8_t { Plain, Author, Quirks };

// The valid declarations of a style attribute, each longhand once; the value is empty if var() decides it
std::vector<Declaration> style_declarations(std::string_view style, StyleText kind);
// The same as text, with shorthands where they say it (cssText)
std::string style_text(std::string_view style, StyleText kind);
// The value of a longhand or shorthand; empty without one
std::string declared_value(std::string_view style, std::string_view prop, StyleText kind, bool* important = nullptr);
// Whether setting `prop` can change more than its own declaration in a text of style_text()
bool changes_others(std::string_view style, std::string_view prop);
// Sets a property to a value of css_value_text(), or removes it if `val` is empty. False if it makes no difference, else `out` is the new text
bool change_declaration(std::string_view style, std::string_view prop, std::string_view val, bool important, StyleText kind, std::string& out);

} // namespace brwsr
