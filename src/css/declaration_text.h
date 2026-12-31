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
// Properties that the engine does not know are valid with any value
bool is_valid_declaration(std::string_view prop, std::string_view val, bool quirks);
// The valid declarations of a style attribute, each property once
std::vector<Declaration> style_declarations(std::string_view style, bool quirks);
std::string declarations_text(const std::vector<Declaration>& decls);
// One property, also from the shorthand for its side; empty without a declaration
std::string declared_value(std::string_view style, std::string_view prop, bool quirks, bool* important = nullptr);
bool is_css_shorthand(std::string_view prop);
// Whether setting `prop` alone could change other declarations of the style, or splits one
bool shares_declarations(std::string_view style, std::string_view prop);
// The style with another value of a property, without it when `val` is empty
std::string change_declaration(std::string_view style, std::string_view prop, std::string_view val, bool important, bool quirks);

} // namespace brwsr
