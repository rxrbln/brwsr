// The one User-Agent definition shared by HTTP, page and worker scripts
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

// What scripts and servers are told: navigator.vendor, the brand in navigator.userAgentData, the Chrome version
#define BRWSR_VENDOR "Google Inc."
#define BRWSR_BRAND "Google Chrome"
#define BRWSR_CHROME_MAJOR "131"

#ifdef _WIN32
#define BRWSR_DESKTOP_OS "Windows NT 10.0; Win64; x64"
#define BRWSR_NAVIGATOR_PLATFORM "Win32"
#define BRWSR_UADATA_PLATFORM "Windows"
#else
#define BRWSR_DESKTOP_OS "X11; Linux x86_64"
#define BRWSR_NAVIGATOR_PLATFORM "Linux x86_64"
#define BRWSR_UADATA_PLATFORM "Linux"
#endif

namespace brwsr {

// Sites choose their code by the Chrome token; brwsr/0.1 names the browser that really asks
inline constexpr const char* kUserAgentDesktop =
    "Mozilla/5.0 (" BRWSR_DESKTOP_OS ") AppleWebKit/537.36 (KHTML, like Gecko) Chrome/" BRWSR_CHROME_MAJOR ".0.0.0 Safari/537.36 brwsr/0.1";
inline constexpr const char* kUserAgentTablet =
    "Mozilla/5.0 (Linux; Android 14; Tablet) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/" BRWSR_CHROME_MAJOR ".0.0.0 Safari/537.36 brwsr/0.1";
inline constexpr const char* kUserAgentMobile =
    "Mozilla/5.0 (Linux; Android 14; Mobile) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/" BRWSR_CHROME_MAJOR ".0.0.0 Mobile Safari/537.36 brwsr/0.1";

} // namespace brwsr
