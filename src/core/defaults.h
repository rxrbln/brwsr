// The one place for what brwsr says of itself and what it starts with
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <string>
#include <string_view>

// The browser itself: window title, about pages, folders of the profile and the cache
#define BRWSR_NAME "brwsr"
#define BRWSR_VERSION "0.1"

// The browser that sites take it for: a stable version for Linux, see versionhistory.googleapis.com
#define BRWSR_CHROME_MAJOR "159"
#define BRWSR_VENDOR "Google Inc."
#define BRWSR_BRAND "Google Chrome"

// The system that sites see
#ifdef _WIN32
#define BRWSR_DESKTOP_OS "Windows NT 10.0; Win64; x64"
#define BRWSR_NAVIGATOR_PLATFORM "Win32"
#define BRWSR_UADATA_PLATFORM "Windows"
#else
#define BRWSR_DESKTOP_OS "X11; Linux x86_64"
#define BRWSR_NAVIGATOR_PLATFORM "Linux x86_64"
#define BRWSR_UADATA_PLATFORM "Linux"
#endif
#define BRWSR_MOBILE_OS "Linux; Android 14"
#define BRWSR_MOBILE_NAVIGATOR_PLATFORM "Linux armv8l"
#define BRWSR_MOBILE_UADATA_PLATFORM "Android"
#define BRWSR_CPU_CORES "4"  // navigator.hardwareConcurrency
#define BRWSR_MEMORY_GB "8"  // navigator.deviceMemory

// The languages of the user, the best one first: navigator.languages, Accept-Language, Intl
#define BRWSR_LANGUAGE "en-US"
#define BRWSR_LANGUAGES BRWSR_LANGUAGE ",en"

// Sites choose their code by the Chrome token; the last one names the browser that really asks
#define BRWSR_USER_AGENT(os, mobile) \
    "Mozilla/5.0 (" os ") AppleWebKit/537.36 (KHTML, like Gecko) Chrome/" BRWSR_CHROME_MAJOR ".0.0.0 " mobile "Safari/537.36 " BRWSR_NAME "/" BRWSR_VERSION

namespace brwsr {

inline constexpr const char* kUserAgentDesktop = BRWSR_USER_AGENT(BRWSR_DESKTOP_OS, "");
inline constexpr const char* kUserAgentTablet = BRWSR_USER_AGENT(BRWSR_MOBILE_OS "; Tablet", "");
inline constexpr const char* kUserAgentMobile = BRWSR_USER_AGENT(BRWSR_MOBILE_OS "; Mobile", "Mobile ");

inline constexpr const char* kHomePage = "about:home"; // of a new window or tab
// What the address bar makes of words, and of a name without a dot
inline constexpr const char* kSearchPage = "https://duckduckgo.com/";
inline constexpr const char* kSearchField = "q";
inline constexpr const char* kDefaultTopDomain = ".com";
inline constexpr const char* kNewTabTitle = "New Tab";
inline constexpr int kWindowWidth = 1280, kWindowHeight = 800;

// The time of a script: a task, its microtasks and all that it calls have one limit together. No browser ends a script by
// itself, so the limit is only for a page that nobody closes. Once a task takes longer than the patience of the user,
// it ends when the window is closed or the page is left.
inline constexpr double kScriptTaskMs = 10.0 * 60.0 * 1000.0;
inline constexpr double kScriptPatienceMs = 3000.0;
// Of a Worker, as long as it runs on the thread of its page, which waits for it
inline constexpr double kWorkerTaskMs = 60.0 * 1000.0;

// Parts of host names that are never asked: advertising and counting. Consent services are not, pages wait for the answer
inline constexpr std::string_view kBlockedHosts[] = {
    "googletagmanager.com", "google-analytics.com", "doubleclick.net",
    "googlesyndication.com", "adservice.google", "scorecardresearch.com",
    "quantserve.com", "facebook.net", "connect.facebook.net", "chartbeat.com",
    "ioam.de", "ivwbox.de", "wt-eu02.net",
    "criteo.", "outbrain.", "taboola.", "amazon-adsystem.", "adsafeprotected.",
};

// "en-US,en;q=0.9": each language after the first weighs a tenth less, as in Chrome
inline std::string accept_language(std::string_view languages = BRWSR_LANGUAGES) {
    std::string out;
    for (char weight = '9' + 1; !languages.empty(); weight -= weight > '1') {
        const size_t comma = languages.find(',');
        if (!out.empty()) out += ',';
        out += languages.substr(0, comma);
        if (weight <= '9') out += std::string(";q=0.") + weight;
        languages.remove_prefix(comma == std::string_view::npos ? languages.size() : comma + 1);
    }
    return out;
}

} // namespace brwsr
