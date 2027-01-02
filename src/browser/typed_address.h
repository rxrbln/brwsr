// What people type into the address bar: an address, or words for the search engine
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <string>
#include <string_view>

namespace brwsr {

struct TypedAddress {
    std::string url;
    std::string search; // asked when the server of url can not be reached; empty: that is an error
};

TypedAddress typed_address(std::string_view text);
std::string search_address(std::string_view words);

} // namespace brwsr
