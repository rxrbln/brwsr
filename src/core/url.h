// WHATWG-compatible URL parser and relative resolver
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/encoding.h"

#include <cstdint>
#include <string>
#include <string_view>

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
    std::string origin() const;

    static Url parse(std::string_view input, Encoding query_encoding = Encoding::Utf8);
    static Url resolve(const Url& base, std::string_view relative);
    static std::string percent_decode(std::string_view input);
};

} // namespace brwsr
