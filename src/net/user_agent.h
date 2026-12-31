// The one User-Agent definition shared by HTTP, page and worker scripts
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

namespace brwsr {

// Sites choose their code by the Chrome token; brwsr/0.1 names the browser that really asks
inline constexpr const char* kUserAgentDesktop =
    "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36 brwsr/0.1";
inline constexpr const char* kUserAgentTablet =
    "Mozilla/5.0 (Linux; Android 14; Tablet) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36 brwsr/0.1";
inline constexpr const char* kUserAgentMobile =
    "Mozilla/5.0 (Linux; Android 14; Mobile) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Mobile Safari/537.36 brwsr/0.1";

} // namespace brwsr
