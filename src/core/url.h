// Addresses that the browser loads: http:, ws: and others with a host, file:, about:, data: and javascript:
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/encoding.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace brwsr {

struct Url {
    std::string scheme;
    std::string host;
    uint16_t    port = 0;
    std::string path;
    std::string query;
    std::string fragment;
    bool        valid = false;
    // Of the document whose base this is: the query of an address that is resolved against it has this encoding
    Encoding    query_encoding = Encoding::Utf8;

    uint16_t effective_port() const;
    std::string request_target() const;
    std::string str() const;
    // For people: an international host name and the characters of path, query and fragment as such
    std::string for_display() const;
    std::string origin() const;
    std::string bracketed_host() const; // brackets only for IPv6

    // Not valid, but with its scheme, if it is a URL of another kind such as mailto:. A path that begins with / is a local file
    static Url parse(std::string_view input, Encoding query_encoding = Encoding::Utf8);
    static Url resolve(const Url& base, std::string_view relative);
    static std::string percent_decode(std::string_view input);
};

// Type and content of a data: URL from what follows the scheme; false without a comma.
bool decode_data_url(std::string_view path, std::string& type, std::vector<uint8_t>& body);
// An address as people read it; anything else as it is
std::string shown_address(std::string_view url);

} // namespace brwsr
