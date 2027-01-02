// What people type into the address bar: an address, or words for the search engine
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/typed_address.h"

#include "core/defaults.h"
#include "core/str.h"
#include "core/url.h"
#include "html/form_values.h"
#include "net/public_suffix.h"

#include <algorithm>

namespace brwsr {
namespace {

bool all_digits(std::string_view s) {
    return !s.empty() && std::all_of(s.begin(), s.end(), is_ascii_digit);
}

// Labels of letters, digits, '-' and '_', or of other scripts; a dot may end the last one
bool is_host_name(std::string_view host) {
    if (!host.empty() && host.back() == '.') host.remove_suffix(1);
    char last = '.';
    for (const char c : host) {
        const bool in_label = is_ascii_alpha(c) || is_ascii_digit(c) || c == '-' || c == '_' || static_cast<unsigned char>(c) >= 0x80;
        if (!in_label && (c != '.' || last == '.')) return false;
        last = c;
    }
    return last != '.';
}

// Names that only this computer or its network knows
bool is_local_name(std::string_view host) {
    if (!host.empty() && host.back() == '.') host.remove_suffix(1);
    const std::string top = ascii_lower(host.substr(host.rfind('.') + 1));
    return top == "localhost" || (top.size() < host.size() && (top == "local" || top == "internal"));
}

bool has_scheme(std::string_view text) {
    if (text.find("://") != std::string_view::npos) return true;
    for (const char* scheme : {"about:", "data:", "javascript:"})
        if (ascii_istarts_with(text, scheme)) return true;
    return false;
}

} // namespace

std::string search_address(std::string_view words) {
    std::string type;
    return std::string(kSearchPage) + "?" +
           encode_form({{kSearchField, std::string(trim_view(words)), false, {}, {}}}, FormEncoding::Url, Encoding::Utf8, type);
}

TypedAddress typed_address(std::string_view text) {
    text = trim_view(text);
    if (text.empty()) return {};
    if (has_scheme(text) || text.front() == '/') return {std::string(text), {}};
    const std::string search = search_address(text);
    if (std::any_of(text.begin(), text.end(), is_ascii_space)) return {search, {}};

    const size_t host_end = std::min(text.find_first_of("/?#"), text.size());
    const std::string_view rest = text.substr(host_end);
    std::string_view host = text.substr(0, host_end);
    const size_t at = host.rfind('@');
    const bool has_user = at != std::string_view::npos;
    if (has_user) host.remove_prefix(at + 1);
    bool has_port = false;
    if (const size_t colon = host.rfind(':'); colon != std::string_view::npos && all_digits(host.substr(colon + 1))) {
        has_port = host.front() != '[' || host[colon - 1] == ']';
        if (has_port) host = host.substr(0, colon);
    }

    const bool is_ip = (host.find(':') == std::string_view::npos || host.front() == '[') && host_is_ip_literal(host), is_local = is_local_name(host);
    if (is_ip || is_local) return {"http://" + std::string(text), {}};
    // "c++", "3.14", "what?": not the name of a server
    if (!is_host_name(host) || rest == "?" || (host.find('.') != std::string_view::npos && all_digits(host.substr(host.rfind('.') + 1))))
        return {search, {}};
    // A word with a port is a server of the own network
    if (has_user || has_port) return {"https://" + std::string(text), {}};
    TypedAddress out{"https://" + std::string(host), {}};
    if (host.find('.') == std::string_view::npos) out.url += kDefaultTopDomain;
    out.url += rest;
    // What stands in a query is for that server only
    if (rest.find('?') == std::string_view::npos) out.search = search;
    return out;
}

} // namespace brwsr
