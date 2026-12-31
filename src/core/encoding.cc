// Which encoding a page, sheet or script has, by the HTML, CSS and XML standards
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "core/encoding.h"
#include "core/str.h"

#include <algorithm>
#include <utility>

namespace brwsr {

namespace {

constexpr size_t kPrescan = 1024;

bool is_space(char c) { return c == '\t' || c == '\n' || c == '\f' || c == '\r' || c == ' '; }

// Text that was found by its ASCII letters cannot be UTF-16
Encoding declared(std::string_view label) {
    const Encoding e = encoding_of_label(label);
    return e == Encoding::Utf16be || e == Encoding::Utf16le ? Encoding::Utf8 : e == Encoding::XUserDefined ? Encoding::Windows1252 : e;
}

// The label in <meta content="text/html; charset=...">
std::string_view charset_in(std::string_view s) {
    for (size_t i = 0; i + 7 <= s.size(); ++i) {
        if (!ascii_ieq(s.substr(i, 7), "charset")) continue;
        size_t p = i + 7;
        while (p < s.size() && is_space(s[p])) ++p;
        if (p >= s.size() || s[p] != '=') { i = p - 1; continue; }
        do ++p; while (p < s.size() && is_space(s[p]));
        if (p >= s.size()) return {};
        if (s[p] == '"' || s[p] == '\'') {
            const size_t end = s.find(s[p], p + 1);
            return end == std::string_view::npos ? std::string_view() : s.substr(p + 1, end - p - 1);
        }
        size_t end = p;
        while (end < s.size() && !is_space(s[end]) && s[end] != ';') ++end;
        return s.substr(p, end - p);
    }
    return {};
}

// "Prescan a byte stream to determine its encoding" of the HTML standard
struct Prescan {
    std::string_view s;
    size_t p = 0;

    bool at(std::string_view what) const { return p + what.size() <= s.size() && ascii_ieq(s.substr(p, what.size()), what); }
    bool skip_space() {
        while (p < s.size() && is_space(s[p])) ++p;
        return p < s.size();
    }

    // False at the end of the tag. `s` ends inside it: p is s.size()
    bool attribute(std::string& name, std::string& value) {
        name.clear(), value.clear();
        while (p < s.size() && (is_space(s[p]) || s[p] == '/')) ++p;
        if (p >= s.size() || s[p] == '>') return false;
        for (; p < s.size() && !(s[p] == '=' && !name.empty()) && !is_space(s[p]); ++p) {
            if (s[p] == '/' || s[p] == '>') return true;
            name.push_back(s[p]);
        }
        if (!skip_space()) return false;
        if (s[p] != '=') return true;
        ++p;
        if (!skip_space()) return false;
        if (const char quote = s[p]; quote == '"' || quote == '\'') {
            for (++p; p < s.size() && s[p] != quote; ++p) value.push_back(s[p]);
            if (p >= s.size()) return false;
            ++p;
            return true;
        }
        for (; p < s.size() && !is_space(s[p]) && s[p] != '>'; ++p) value.push_back(s[p]);
        return p < s.size();
    }

    Encoding run() {
        std::string name, value;
        for (; p < s.size(); ++p) {
            if (s[p] != '<') continue;
            if (at("<!--")) {
                p = s.find("-->", p + 2);
                if (p == std::string_view::npos) return Encoding::None;
                p += 2;
            } else if (at("<meta") && p + 5 < s.size() && (is_space(s[p + 5]) || s[p + 5] == '/')) {
                p += 5;
                std::string charset, equiv, content;
                bool has_charset = false, has_equiv = false, has_content = false;
                while (attribute(name, value)) {
                    if (ascii_ieq(name, "charset") && !std::exchange(has_charset, true)) charset = value;
                    else if (ascii_ieq(name, "http-equiv") && !std::exchange(has_equiv, true)) equiv = value;
                    else if (ascii_ieq(name, "content") && !std::exchange(has_content, true)) content = value;
                }
                if (p >= s.size()) return Encoding::None;
                if (!has_charset || encoding_of_label(charset) != Encoding::None)
                    if (const Encoding e = meta_encoding(charset, equiv, content); e != Encoding::None) return e;
            } else if (p + 1 < s.size() && (is_ascii_alpha(s[p + 1]) || (s[p + 1] == '/' && p + 2 < s.size() && is_ascii_alpha(s[p + 2])))) {
                while (p < s.size() && !is_space(s[p]) && s[p] != '>') ++p;
                while (attribute(name, value)) {}
            } else if (p + 1 < s.size() && (s[p + 1] == '!' || s[p + 1] == '/' || s[p + 1] == '?')) {
                p = std::min(s.find('>', p), s.size());
            }
        }
        return Encoding::None;
    }
};

} // namespace

Encoding type_encoding(std::string_view type) {
    for (size_t p = type.find(';'); p < type.size();) {
        const size_t name = ++p;
        while (p < type.size() && type[p] != ';' && type[p] != '=') ++p;
        if (p >= type.size() || type[p] == ';') continue;
        const bool found = ascii_ieq(trim_view(type.substr(name, p - name)), "charset");
        std::string value;
        if (++p < type.size() && type[p] == '"') {
            for (++p; p < type.size() && type[p] != '"'; ++p) {
                if (type[p] == '\\' && p + 1 < type.size()) ++p;
                value.push_back(type[p]);
            }
            while (p < type.size() && type[p] != ';') ++p;
        } else {
            const size_t start = p;
            while (p < type.size() && type[p] != ';') ++p;
            value = type.substr(start, p - start);
        }
        if (found) return encoding_of_label(value);
    }
    return Encoding::None;
}

Encoding meta_encoding(std::string_view charset, std::string_view http_equiv, std::string_view content) {
    if (const Encoding e = declared(charset); e != Encoding::None) return e;
    return ascii_ieq(http_equiv, "content-type") ? declared(charset_in(content)) : Encoding::None;
}

Encoding xml_encoding(std::string_view bytes) {
    if (bytes.substr(0, 6) == std::string_view("<\0?\0x\0", 6)) return Encoding::Utf16le;
    if (bytes.substr(0, 6) == std::string_view("\0<\0?\0x", 6)) return Encoding::Utf16be;
    if (bytes.substr(0, 5) != "<?xml") return Encoding::None;
    const std::string_view xml = bytes.substr(0, bytes.find('>'));
    size_t p = xml.find("encoding");
    if (p == std::string_view::npos) return Encoding::None;
    const auto skip = [&] { while (p < xml.size() && static_cast<uint8_t>(xml[p]) <= 0x20) ++p; return p < xml.size(); };
    p += 8;
    if (!skip() || xml[p++] != '=' || !skip() || (xml[p] != '"' && xml[p] != '\'')) return Encoding::None;
    const size_t end = xml.find(xml[p], p + 1);
    return end == std::string_view::npos ? Encoding::None : declared(xml.substr(p + 1, end - p - 1));
}

Encoding html_encoding(std::string_view bytes) {
    bytes = bytes.substr(0, kPrescan);
    if (const Encoding wide = xml_encoding(bytes); wide == Encoding::Utf16le || wide == Encoding::Utf16be) return wide;
    const Encoding e = Prescan{bytes}.run();
    return e != Encoding::None ? e : xml_encoding(bytes);
}

std::string script_text(std::string_view bytes, std::string_view content_type, std::string_view charset, Encoding around) {
    Encoding e = type_encoding(content_type);
    if (e == Encoding::None) e = encoding_of_label(charset);
    return decode_text(bytes, e == Encoding::None ? around : e);
}

Encoding css_encoding(std::string_view bytes, std::string_view content_type, Encoding around) {
    if (const Encoding e = type_encoding(content_type); e != Encoding::None) return e;
    constexpr std::string_view kRule = "@charset \"";
    bytes = bytes.substr(0, kPrescan);
    if (bytes.substr(0, kRule.size()) == kRule) {
        bytes.remove_prefix(kRule.size());
        const size_t end = bytes.find('"');
        if (end != std::string_view::npos && bytes.substr(end, 2) == "\";") {
            const Encoding e = encoding_of_label(bytes.substr(0, end));
            if (e != Encoding::None) return e == Encoding::Utf16be || e == Encoding::Utf16le ? Encoding::Utf8 : e;
        }
    }
    return around;
}

} // namespace brwsr
