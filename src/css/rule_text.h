// Text of selectors and conditions as scripts see it (CSSOM 6.6, 4.2)
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <string>
#include <string_view>

namespace brwsr {

// nested: in a style rule, where a selector without & is relative to it
std::string selector_text(std::string_view selectors, bool nested);
std::string media_text(std::string_view queries);
// of @container and the like; `plain` only takes out comments and superfluous white space
std::string condition_text(std::string_view condition, bool plain = false);
std::string css_string_text(std::string_view s);

} // namespace brwsr
