// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
//
// Math functions of CSS Values 4 (chapter 10) for numbers, percentages, angles and times.

#pragma once

#include <cstddef>
#include <string_view>

namespace brwsr {

struct CssNumber {
    enum class Type : unsigned char { Number, Percent, Angle, Time };
    double value = 0.0; // an angle in degrees, a time in seconds
    Type type = Type::Number;
};

// A word that stands for a number, as the parts of a relative color
struct CssKeyword {
    std::string_view name;
    double value = 0.0;
};

// Reads one value, a plain one or a math function. False if it is anything else, or its types do not fit.
bool parse_css_number(std::string_view s, CssNumber& out, const CssKeyword* keys = nullptr, size_t key_count = 0);

// <number>, or <percentage> as a part of 1
bool parse_number_or_percent(std::string_view s, float& out);
bool parse_number(std::string_view s, float& out);
// Degrees. A plain 0 has no unit; `unitless` allows it for all numbers, as in hsl()
bool parse_degrees(std::string_view s, float& out, bool unitless = false);
bool parse_seconds(std::string_view s, float& out);

} // namespace brwsr
