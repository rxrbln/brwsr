// The shared text library (krnl/lib/unicode) for string views
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "unicode/graphemes.h"
#include "unicode/host.h"
#include "unicode/segments.h"
#include "unicode/text.h"

#include <string>
#include <string_view>

namespace brwsr {

inline bool is_valid_utf8(std::string_view s) { return utf8::is_valid(s.data(), s.size()); }

// Offsets of characters as people see them
inline size_t next_grapheme(std::string_view s, size_t pos) { return utf8::next_grapheme(s.data(), s.size(), pos); }
inline size_t previous_grapheme(std::string_view s, size_t pos) { return utf8::previous_grapheme(s.data(), s.size(), pos); }
// The most of `s` from its start that has at most `bytes` and no such character cut
inline std::string_view cut_text(std::string_view s, size_t bytes) { return s.substr(0, utf8::cut(s.data(), s.size(), bytes)); }
inline utf8::Word word_at(std::string_view s, size_t pos) { return utf8::word_at(s.data(), s.size(), pos); }
// Ideographs and what is set like them (line breaking class ID)
inline bool is_ideographic(uint32_t c) { return utf8::data::segment(c).line == utf8::data::Line::ID; }

// The border to scripts, which count in units of UTF-16
inline size_t utf16_length(std::string_view s) { return utf8::units(s.data(), s.size()); }
inline size_t utf16_offset(std::string_view s, size_t byte) { return utf8::byte_to_unit(s.data(), s.size(), byte); }
// Where the character begins that has this unit; the end of the text if there are fewer
inline size_t byte_offset(std::string_view s, size_t unit) { return utf8::unit_to_byte(s.data(), s.size(), unit).byte; }

// Empty if this is no name of a host
inline std::string host_to_ascii(std::string_view host) {
    std::string out;
    utf8::host_to_ascii(host, out);
    return out;
}

} // namespace brwsr
