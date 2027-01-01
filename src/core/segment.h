// Where text may be split: characters as users see them, words and lines, by UAX 29 and UAX 14. All offsets are bytes.
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <utility>
#include <vector>

namespace brwsr {

// The end of the grapheme cluster that begins at `pos`, and the begin of the one that ends there
size_t next_grapheme(std::string_view text, size_t pos);
size_t previous_grapheme(std::string_view text, size_t pos);
// The most of `text` from its start that has at most `bytes` and no cluster cut
std::string_view cut_text(std::string_view text, size_t bytes);

struct WordSpan {
    size_t from, to;
    bool letters; // has letters or digits, so it is more than space and punctuation
};
// The word, space or punctuation around `pos`; the last one for the end of the text
WordSpan word_at(std::string_view text, size_t pos);

struct LineBreak {
    size_t at;
    bool must;
};
// Appends each place inside `text` where a line may or must end; the end of the text is not one
void line_breaks(std::string_view text, std::vector<LineBreak>& out);

// Ideographs and what is set like them (line breaking class ID)
bool is_ideographic(uint32_t c);

} // namespace brwsr
