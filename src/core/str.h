// ASCII string helpers, and UTF-8 from krnl's shared library
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "unicode/utf8.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace brwsr {

inline bool is_ascii_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

inline bool is_ascii_alpha(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

inline bool is_ascii_digit(char c) {
    return c >= '0' && c <= '9';
}

inline bool is_ascii_hex(char c) {
    return is_ascii_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

inline int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

inline char ascii_lower_char(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
}

inline std::string ascii_lower(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) out.push_back(ascii_lower_char(c));
    return out;
}

inline bool ascii_ieq(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (ascii_lower_char(a[i]) != ascii_lower_char(b[i])) return false;
    return true;
}

inline bool ascii_istarts_with(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && ascii_ieq(s.substr(0, prefix.size()), prefix);
}

inline std::string_view trim_view(std::string_view s) {
    size_t a = 0, b = s.size();
    while (a < b && is_ascii_space(s[a])) ++a;
    while (b > a && is_ascii_space(s[b - 1])) --b;
    return s.substr(a, b - a);
}

inline std::string trim(std::string_view s) {
    return std::string(trim_view(s));
}

inline std::string collapse_whitespace(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    bool in_ws = false;
    for (char c : s) {
        if (is_ascii_space(c)) {
            if (!in_ws) {
                out.push_back(' ');
                in_ws = true;
            }
        } else {
            out.push_back(c);
            in_ws = false;
        }
    }
    return out;
}

inline std::vector<std::string_view> split_ws(std::string_view s) {
    std::vector<std::string_view> out;
    size_t i = 0, n = s.size();
    while (i < n) {
        while (i < n && is_ascii_space(s[i])) ++i;
        size_t start = i;
        while (i < n && !is_ascii_space(s[i])) ++i;
        if (i > start) out.push_back(s.substr(start, i - start));
    }
    return out;
}

inline void append_utf8(std::string& out, uint32_t cp) {
    char buf[utf8::kMostBytes];
    size_t len = utf8::encode(cp, buf);
    out.append(buf, len);
}

inline bool parse_float(std::string_view s, float& out) {
    s = trim_view(s);
    if (s.empty()) return false;
    char stack_buf[64];
    char* end = nullptr;
    float v = 0.0f;
    if (s.size() < sizeof(stack_buf)) {
        std::memcpy(stack_buf, s.data(), s.size());
        stack_buf[s.size()] = '\0';
        v = std::strtof(stack_buf, &end);
        if (end == stack_buf) return false;
    } else {
        std::string tmp(s);
        v = std::strtof(tmp.c_str(), &end);
        if (end == tmp.c_str()) return false;
    }
    out = v;
    return true;
}

inline bool parse_int(std::string_view s, int& out) {
    s = trim_view(s);
    if (s.empty()) return false;
    char stack_buf[64];
    char* end = nullptr;
    long v = 0;
    if (s.size() < sizeof(stack_buf)) {
        std::memcpy(stack_buf, s.data(), s.size());
        stack_buf[s.size()] = '\0';
        v = std::strtol(stack_buf, &end, 10);
        if (end == stack_buf) return false;
    } else {
        std::string tmp(s);
        v = std::strtol(tmp.c_str(), &end, 10);
        if (end == tmp.c_str()) return false;
    }
    out = static_cast<int>(std::clamp<long>(v, std::numeric_limits<int>::min(), std::numeric_limits<int>::max()));
    return true;
}

} // namespace brwsr
