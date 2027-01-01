// Text of style sheets taken apart into rules, for the CSS Object Model
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "css/rules.h"

#include "core/str.h"

namespace brwsr {

namespace {

// Position behind the comment, string, escape or character at i
size_t skip_token(std::string_view s, size_t i, std::string& open, bool* bad = nullptr) {
    const char c = s[i];
    if (c == '\\') return std::min(i + 2, s.size());
    if (c == '/' && i + 1 < s.size() && s[i + 1] == '*') {
        const size_t end = s.find("*/", i + 2);
        return end == std::string_view::npos ? s.size() : end + 2;
    }
    if (c == '"' || c == '\'') {
        for (++i; i < s.size() && s[i] != c; ++i) {
            if (s[i] == '\n' || s[i] == '\f') { // a bad string ends with its line
                if (bad) *bad = true;
                return i;
            }
            if (s[i] == '\\') ++i;
        }
        if (i >= s.size()) open += c;
        return std::min(i + 1, s.size());
    }
    if (c == '(' && i >= 3 && ascii_ieq(s.substr(i - 3, 3), "url")) {
        size_t p = i + 1;
        while (p < s.size() && is_ascii_space(s[p])) ++p;
        if (p < s.size() && (s[p] == '"' || s[p] == '\'')) return i + 1;
        for (bool blank = false; p < s.size() && s[p] != ')'; p += s[p] == '\\' ? 2 : 1) {
            if (is_ascii_space(s[p])) blank = true;
            else if (bad && (blank || s[p] == '"' || s[p] == '\'' || s[p] == '(')) *bad = true;
        }
        return std::min(p, s.size()); // the bracket closes like any other
    }
    return i + 1;
}

size_t skip_blank(std::string_view s, size_t i) {
    for (;;) {
        while (i < s.size() && is_ascii_space(s[i])) ++i;
        if (s.substr(i, 2) == "/*") {
            const size_t end = s.find("*/", i + 2);
            i = end == std::string_view::npos ? s.size() : end + 2;
        } else if (s.substr(i, 4) == "<!--") i += 4;
        else if (s.substr(i, 3) == "-->") i += 3;
        else return i;
    }
}

} // namespace

size_t css_long_token_end(std::string_view s, size_t i, bool* bad) {
    std::string open;
    return skip_token(s, i, open, bad);
}

size_t css_block_end(std::string_view s, size_t i, bool* closed, bool* bad) {
    std::string open;
    do {
        const char c = s[i];
        if (c == '(' || c == '[' || c == '{') open += c == '(' ? ')' : c == '[' ? ']' : '}';
        else if (!open.empty() && c == open.back()) open.pop_back();
        i = css_token_end(s, i, bad);
    } while (i < s.size() && !open.empty());
    if (closed) *closed = open.empty();
    return i;
}

std::vector<CssItem> css_items(std::string_view s, bool in_block) {
    std::vector<CssItem> out;
    for (size_t i = skip_blank(s, 0); i < s.size(); i = skip_blank(s, i)) {
        const size_t start = i;
        size_t brace = std::string_view::npos, end = i;
        std::string open; // what closes the brackets around i
        bool done = false, bad = false;
        while (i < s.size() && !done) {
            const char c = s[i];
            const size_t next = skip_token(s, i, open, brace == std::string_view::npos ? &bad : nullptr);
            if (c == '(' || c == '[' || c == '{') {
                if (c == '{' && open.empty() && brace == std::string_view::npos) brace = i;
                open += c == '(' ? ')' : c == '[' ? ']' : '}';
            } else if (!open.empty() && c == open.back()) {
                open.pop_back();
                done = c == '}' && open.empty();
            } else if (c == ';' && open.empty() && (in_block || s[start] == '@')) {
                done = true;
            }
            end = i;
            i = next;
            if (!done) end = i;
        }
        if (bad && (s[start] != '@' || brace == std::string_view::npos)) continue; // invalid, CSS Syntax 3 §8.1
        CssItem item;
        item.has_block = brace != std::string_view::npos;
        item.head = trim_view(s.substr(start, (item.has_block ? brace : end) - start));
        if (item.has_block) {
            item.block = s.substr(brace + 1, end - brace - 1);
            for (; open.size() > 1; open.pop_back()) item.block += open.back();
        }
        if (item.has_block || !item.head.empty()) out.push_back(std::move(item));
    }
    return out;
}

} // namespace brwsr
