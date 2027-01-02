// Cookies as the jar gives them to scripts
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <cstdint>
#include <string>

namespace brwsr {

enum class CookieSameSite : uint8_t {
    Lax = 0,
    Strict = 1,
    None = 2,
};

// A cookie as scripts may see it
struct ScriptCookie {
    std::string name, value;
    std::string domain; // empty: only the host itself
    std::string path;
    int64_t expires = 0; // seconds, 0: with the session
    CookieSameSite same_site = CookieSameSite::Lax;
    bool secure = false;
};

} // namespace brwsr
