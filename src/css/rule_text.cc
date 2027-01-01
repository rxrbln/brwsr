// Text of selectors and conditions as scripts see it (CSSOM 6.6, 4.2)
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "css/rule_text.h"

#include "core/str.h"
#include "css/css.h"
#include "css/rules.h"

#include <algorithm>

namespace brwsr {

namespace {

// Behind white space and comments; `seen` if there was any white space
size_t skip_space(std::string_view s, size_t i, bool* seen = nullptr) {
    while (i < s.size()) {
        if (is_ascii_space(s[i])) {
            if (seen) *seen = true;
            ++i;
        } else if (s.substr(i, 2) == "/*") i = css_token_end(s, i);
        else break;
    }
    return i;
}

// Position of the bracket that closes the one at i, or the end
size_t closing(std::string_view s, size_t i) {
    for (int depth = 0; i < s.size(); i = css_token_end(s, i)) {
        if (s[i] == '(' || s[i] == '[' || s[i] == '{') ++depth;
        else if ((s[i] == ')' || s[i] == ']' || s[i] == '}') && --depth == 0) return i;
    }
    return s.size();
}

template <class F> std::string join_list(std::string_view s, F&& text) {
    std::string out;
    for (size_t start = 0;;) {
        size_t i = start;
        while (i < s.size() && s[i] != ',') i = s[i] == '(' || s[i] == '[' ? std::min(closing(s, i) + 1, s.size()) : css_token_end(s, i);
        out += text(s.substr(start, i - start));
        if (i >= s.size()) return out;
        out += ", ";
        start = i + 1;
    }
}

bool name_char(char c) {
    return is_ascii_alpha(c) || (c >= '0' && c <= '9') || c == '-' || c == '_' || static_cast<unsigned char>(c) >= 0x80;
}

// The name at i with its escapes as they are
std::string_view read_name(std::string_view s, size_t& i) {
    const size_t start = i;
    while (i < s.size() && (name_char(s[i]) || s[i] == '\\')) {
        if (s[i++] != '\\' || i >= s.size()) continue;
        size_t hex = 0;
        while (hex < 6 && i < s.size() && is_ascii_hex(s[i])) ++i, ++hex;
        if (!hex || (i < s.size() && is_ascii_space(s[i]))) ++i;
    }
    i = std::min(i, s.size());
    return s.substr(start, i - start);
}

std::string selector_list(std::string_view s, bool nested, bool relative);

// An+B, with `of` and its selectors (CSS Syntax 9.1)
std::string nth_text(std::string_view arg) {
    const std::string low = ascii_lower(arg);
    std::string_view of;
    std::string n;
    for (size_t i = skip_space(low, 0); i < low.size(); i = css_token_end(low, i)) {
        if (std::string_view(low).substr(i, 2) == "of" && i && is_ascii_space(low[i - 1])) {
            of = arg.substr(i + 2);
            break;
        }
        if (!is_ascii_space(low[i])) n += low[i];
    }
    if (n == "odd") n = "2n+1";
    if (n == "even") n = "2n";
    if (n.starts_with("+")) n.erase(0, 1);
    if (n.starts_with("1n") || n.starts_with("-1n")) n.erase(n.find('1'), 1);
    if (n.ends_with("n+0") || n.ends_with("n-0")) n.resize(n.size() - 2);
    return of.empty() ? n : n + " of " + selector_list(of, false, false);
}

std::string attribute_text(std::string_view s) {
    size_t i = skip_space(s, 0);
    std::string out = "[";
    if (i < s.size() && s[i] == '*') out += s[i++];
    out += read_name(s, i);
    if (i + 1 < s.size() && s[i] == '|' && s[i + 1] != '=') {
        out += s[i++];
        out += read_name(s, i);
    }
    i = skip_space(s, i);
    if (i < s.size()) {
        if (s[i] != '=') out += s[i++];
        if (i < s.size()) out += s[i++];
        i = skip_space(s, i);
        const size_t start = i;
        std::string_view value;
        if (i < s.size() && (s[i] == '"' || s[i] == '\'')) {
            i = css_token_end(s, i);
            value = s.substr(start + 1, i - start - 2);
        } else {
            value = read_name(s, i);
        }
        out += css_string_text(unescape_css_string(value));
        i = skip_space(s, i);
        if (i < s.size()) (out += ' ') += ascii_lower_char(s[i]);
    }
    return out + "]";
}

std::string pseudo_text(std::string_view s, size_t& i) {
    const size_t colon = i;
    while (i < s.size() && s[i] == ':') ++i;
    const std::string name = ascii_lower(read_name(s, i));
    const auto is = [&](std::initializer_list<std::string_view> names) { return std::find(names.begin(), names.end(), name) != names.end(); };
    std::string out(is({"before", "after", "first-line", "first-letter"}) ? 2 : i - colon - name.size(), ':');
    out += name;
    if (i >= s.size() || s[i] != '(') return out;
    const size_t end = closing(s, i);
    const std::string_view arg = s.substr(i + 1, end - i - 1);
    i = std::min(end + 1, s.size());
    if (is({"is", "not", "where", "has", "-webkit-any", "-moz-any", "host", "host-context", "slotted", "cue"})) out += '(' + selector_list(arg, false, name == "has");
    else if (name.starts_with("nth-")) out += '(' + nth_text(arg);
    else out += '(' + condition_text(arg, true);
    return out + ')';
}

bool ends_compound(std::string_view s, size_t i) {
    return i >= s.size() || is_ascii_space(s[i]) || s[i] == '>' || s[i] == '+' || s[i] == '~' || s.substr(i, 2) == "/*";
}

std::string complex_text(std::string_view s, bool nested, bool relative) {
    std::string out;
    bool parent = false; // names the rule around it
    for (size_t i = skip_space(s, 0); i < s.size();) {
        bool space = false;
        i = skip_space(s, i, &space);
        if (i >= s.size()) break;
        if (s[i] == '>' || s[i] == '+' || s[i] == '~') {
            if (out.empty() && nested && !relative) { out = "&"; parent = true; }
            if (!out.empty()) out += ' ';
            (out += s[i]) += ' ';
            i = skip_space(s, i + 1);
        } else if (space && !out.empty()) {
            out += ' ';
        }
        while (!ends_compound(s, i)) {
            const char c = s[i];
            if (c == '*' && s.substr(i + 1, 1) == "|") i += 2; // any namespace
            else if (c == '*') { if (ends_compound(s, ++i)) out += c; }
            else if (c == '[') {
                const size_t end = closing(s, i);
                out += attribute_text(s.substr(i + 1, end - i - 1));
                i = std::min(end + 1, s.size());
            } else if (c == ':') out += pseudo_text(s, i);
            else if (c == '#' || c == '.') { out += s[i++]; out += read_name(s, i); }
            else if (name_char(c) || c == '\\') out += ascii_lower(read_name(s, i));
            else { parent |= c == '&'; out += s[i++]; }
        }
    }
    return nested && !parent && out.find('&') == std::string::npos ? "& " + out : out;
}

std::string selector_list(std::string_view s, bool nested, bool relative) {
    return join_list(s, [&](std::string_view one) { return complex_text(one, nested, relative); });
}

std::string media_query_text(std::string_view q) {
    std::string out = condition_text(ascii_lower(q));
    if (out.empty()) return "not all";
    // [not | only]? type [and (...)]*, or conditions alone
    size_t i = 0;
    int words = 0;
    std::string_view last;
    while (i < out.size() && out[i] != '(') {
        const std::string_view word = read_name(out, i);
        if (word.empty() || (i < out.size() && out[i] == '(')) return "not all";
        last = word;
        if (last != "not" && last != "only" && last != "and") ++words;
        i = skip_space(out, i);
    }
    if (words > 1 || (i >= out.size() ? last == "and" || !words : words && last != "and")) return "not all";
    if (out.starts_with("all and ")) out.erase(0, 8);
    return out;
}

} // namespace

std::string css_string_text(std::string_view s) {
    std::string out = "\"";
    for (const char c : s) {
        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) {
            static constexpr char kHex[] = "0123456789abcdef";
            out += '\\';
            if (c >> 4) out += kHex[c >> 4];
            (out += kHex[c & 15]) += ' ';
            continue;
        }
        if (c == '"' || c == '\\') out += '\\';
        out += c;
    }
    return out + '"';
}

std::string selector_text(std::string_view selectors, bool nested) {
    return selector_list(selectors, nested, false);
}

std::string media_text(std::string_view queries) {
    return trim_view(queries).empty() ? std::string() : join_list(queries, media_query_text);
}

std::string condition_text(std::string_view s, bool plain) {
    std::string out;
    for (size_t i = skip_space(s, 0); i < s.size();) {
        bool space = false;
        if (const size_t next = skip_space(s, i, &space); next != i) {
            if (space && next < s.size() && !out.empty() && !out.ends_with(" ") && (plain || (s[next] != ')' && !out.ends_with("(")))) out += ' ';
            i = next;
            continue;
        }
        const size_t end = css_token_end(s, i);
        const char c = s[i];
        if (!plain && (c == ':' || c == '<' || c == '>' || c == '=' || c == '/')) {
            if (out.ends_with(" ")) out.pop_back();
            if (c != ':') out += ' ';
            out += c;
            if (c != ':' && s.substr(i + 1, 1) == "=") { out += '='; ++i; }
            out += ' ';
            ++i;
            continue;
        }
        if (!plain && c == '.') { // 1.50 is 1.5
            size_t digits = i + 1;
            while (digits < s.size() && s[digits] >= '0' && s[digits] <= '9') ++digits;
            std::string_view number = s.substr(i, digits - i);
            while (number.size() > 1 && (number.back() == '0')) number.remove_suffix(1);
            if (number.size() > 1 || digits == i + 1) out += number;
            i = digits;
            continue;
        }
        out += s.substr(i, end - i);
        i = end;
    }
    while (out.ends_with(" ")) out.pop_back();
    return out;
}

} // namespace brwsr
