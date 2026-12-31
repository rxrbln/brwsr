// International host names: the form of the network (UTS 46, as the URL Standard asks for) and the one for people
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <string>
#include <string_view>

namespace brwsr {

// In small letters and ASCII, "xn--" where it needs to be; empty if this is no host name
std::string host_to_ascii(std::string_view host);

// With the characters of its language, except names that could be taken for others: these stay as they are
std::string host_for_display(std::string_view host);

} // namespace brwsr
