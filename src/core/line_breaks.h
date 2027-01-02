// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// Where the lines of a text can end
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <string_view>
#include <vector>

#include "core/text.h"

namespace brwsr {

// Spaces that hang at the end of a line; CSS Text 3 5: where a line can end is up to the browser, so between two ASCII
// characters as in the others: not at the '/' of a path, and a '-' before digits can be a sign. UAX 14 has all else
class LineBreaks {
public:
    explicit LineBreaks(std::string_view text) : _text(text), _ascii(utf8::ascii_prefix(text.data(), text.size()) == text.size()) {
        if (_ascii) return;
        utf8::LineBreaks found(text.data(), text.size());
        size_t next = 0;
        for (size_t pos = 1; pos < text.size(); ++pos) {
            if ((static_cast<uint8_t>(text[pos]) & 0xC0u) == 0x80u) continue;
            while (next < pos && found.next()) next = found.at();
            if (ascii(pos - 1) && ascii(pos) ? in_ascii(pos) : space(text[pos - 1]) ? !space(text[pos]) : next == pos) _at.push_back(pos);
        }
    }
    std::string_view text() const { return _text; }
    // Inside of the text, its ends are none
    bool has(size_t pos) const { return pos > 0 && pos < _text.size() && (_ascii ? in_ascii(pos) : std::binary_search(_at.begin(), _at.end(), pos)); }
    // The first one behind `pos` and before `end`, or `end`
    size_t behind(size_t pos, size_t end) const {
        if (!_ascii) {
            const auto it = std::upper_bound(_at.begin(), _at.end(), pos);
            return it == _at.end() ? end : std::min(*it, end);
        }
        for (++pos; pos < end && !in_ascii(pos); ++pos) {}
        return std::min(pos, end);
    }

private:
    enum : uint8_t { kBeforeOpening = 1, kAfterHyphen = 2, kAfterQuestion = 4, kDigit = 8, kLetter = 16 };
    static constexpr std::array<uint8_t, 128> kClasses = [] {
        std::array<uint8_t, 128> c{};
        for (size_t i = 33; i < 127; ++i) c[i] = kAfterHyphen | kAfterQuestion;
        for (const char x : std::string_view("!),./:;?]}")) c[static_cast<size_t>(x)] = 0;
        for (const char x : std::string_view("\"'")) c[static_cast<size_t>(x)] = kAfterHyphen;
        c['$'] = kAfterQuestion;
        for (const char x : std::string_view("!\"#%&)*+,.:;=>\\]|}~")) c[static_cast<size_t>(x)] |= kBeforeOpening;
        for (size_t i = '0'; i <= '9'; ++i) c[i] |= kDigit;
        for (size_t i = 'a'; i <= 'z'; ++i) c[i] |= kLetter, c[i - 'a' + 'A'] |= kLetter;
        return c;
    }();
    static constexpr bool space(char c) { return c == ' ' || c == '\t' || c == '\n'; }
    bool ascii(size_t at) const { return static_cast<uint8_t>(_text[at]) < 0x80u; }
    unsigned classes(size_t at) const { return kClasses[static_cast<uint8_t>(_text[at]) & 0x7Fu]; }
    bool in_ascii(size_t pos) const {
        const char before = _text[pos - 1], c = _text[pos];
        if (space(before) || space(c)) return !space(c);
        if (before == '-' && (classes(pos) & kDigit)) return pos > 1 && ascii(pos - 2) && (classes(pos - 2) & (kDigit | kLetter));
        if (before == '-') return classes(pos) & kAfterHyphen;
        if (before == '?') return classes(pos) & kAfterQuestion;
        return (classes(pos - 1) & kBeforeOpening) && (c == '(' || c == '<' || c == '[' || c == '{');
    }

    std::string_view _text;
    bool _ascii;
    std::vector<size_t> _at; // of a text with other characters
};

} // namespace brwsr
