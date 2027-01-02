// Text of math functions in declared values (CSS Values 4, 10.12 and 10.13)
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <string>
#include <string_view>

namespace brwsr {

// A math function as simple as it gets without an element: calc(1in + 2px) is calc(98px). Empty if it cannot be read
std::string math_function_text(std::string_view s);

} // namespace brwsr
