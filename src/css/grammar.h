// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
//
// What the values of properties look like, in the syntax of CSS Values 4 (chapter 2).

#pragma once

#include <string>
#include <string_view>

namespace brwsr {

// A type that a grammar names, as <length> or <integer 1>; `least` and `most` are the limits for plain numbers
struct GrammarType {
    enum class Name : unsigned char { Length, Percentage, LengthPercentage, Number, Integer, Angle, Time, Flex, Resolution, Color, Url, String, Ident, Any, LineName, LineIdent, LineNumber, Dashed, NotAuto, Anchored, Area };
    Name name = Name::Length;
    double least = 0.0, most = 0.0;
};
using GrammarTest = bool (*)(const GrammarType& type, std::string_view token); // is the token a value of the type

enum class GrammarMatch : unsigned char { None, No, Yes }; // None: there is no grammar for the property

// Without the keywords for all properties, and without var()
GrammarMatch match_property(std::string_view prop, std::string_view value, GrammarTest test);
// Keywords in the order in which the grammar of the property names them
std::string words_in_grammar_order(std::string_view prop, std::string_view value);

} // namespace brwsr
