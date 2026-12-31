// Names for files that are saved, from headers and addresses that anyone may have written
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <string>
#include <string_view>

namespace brwsr {

// Without directories, control characters and what turns the direction of text, at most 255 bytes; never empty
std::string safe_file_name(std::string_view name);
// The last part of the path of an address
std::string path_file_name(std::string_view path);
// filename* or filename of a Content-Disposition (RFC 6266), empty if it has none
std::string disposition_file_name(std::string_view header);

} // namespace brwsr
