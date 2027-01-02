// Properties of getComputedStyle() that stand for others: aliases, logical ones and shorthands
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace brwsr {

using PropertyText = std::function<bool(std::string_view, std::string&)>;
// The value of any property, made of those that `longhand` answers
bool computed_text(std::string_view prop, const PropertyText& longhand, std::string& out);

// The longhands that CSSStyleDeclaration lists, in order
const std::vector<std::string_view>& computed_longhands();

struct StyleName {
    std::string css, script; // background-color, backgroundColor
};
const std::vector<StyleName>& style_names(); // all properties, in the order of their names for scripts
const StyleName* find_style_name(std::string_view key); // in any of the spellings that a style object has

} // namespace brwsr
