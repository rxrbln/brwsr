// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
//
// Math functions of CSS Values 4 (chapter 10).

#pragma once

#include "css/length_math.h"

#include <cstddef>
#include <functional>
#include <string_view>

namespace brwsr {

struct CssNumber {
    enum class Type : unsigned char { Number, Percent, Angle, Time };
    double value = 0.0; // an angle in degrees, a time in seconds
    Type type = Type::Number;
};

// What lengths are within a number, as in calc(20px / 1em); without one they have the sizes of an ordinary page
struct CssNumberUnits {
    bool (*read)(const CssNumberUnits& units, std::string_view unit, double& value); // multiplies the value to get px
};
#ifndef BRWSR_KRNL
inline thread_local const CssNumberUnits* g_css_number_units = nullptr;
#else
inline const CssNumberUnits* g_css_number_units = nullptr;
#endif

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
bool parse_seconds(std::string_view s, double& out);

// A length with the part that is a percentage of a size; `ops` replaces both if it is not a sum of them
struct CssLength {
    double px = 0.0, percent = 0.0;
    MathExpr ops;
    bool number = false; // has no unit
};
// Multiplies the value to get px. False if it is no unit of a length
using CssLengthUnit = std::function<bool(std::string_view unit, double& value)>;
bool is_math_function(std::string_view s); // the whole of it
bool parse_css_length(std::string_view s, const CssLengthUnit& unit, CssLength& out);

} // namespace brwsr
