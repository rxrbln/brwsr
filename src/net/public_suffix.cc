// Public Suffix List lookup (registrable domain, cookie Domain checks, schemeful same-site)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "net/public_suffix.h"

#include "core/text.h"
#include "core/str.h"

#include <algorithm>
#ifdef _WIN32
#include "net/socket.h"
#else
#include <arpa/inet.h>
#endif
#include <cstdint>
#include <cstdio>
#include <vector>

#ifndef BRWSR_KRNL
#include <mutex>
#endif

// Verbatim https://publicsuffix.org/list/public_suffix_list.dat (MPL-2.0); update by replacing the file.
#ifdef __rivr__
static const char brwsr_psl_begin[] = {
#embed "public_suffix_list.dat"
};
static constexpr auto brwsr_psl_end = brwsr_psl_begin + sizeof(brwsr_psl_begin);
#elif defined(__APPLE__)
// Mach-O: read-only data lives in __TEXT,__const and C symbols carry a leading underscore
__asm__(
    ".pushsection __TEXT,__const\n"
    ".globl _brwsr_psl_begin\n"
    ".globl _brwsr_psl_end\n"
    "_brwsr_psl_begin:\n"
    ".incbin \"src/net/public_suffix_list.dat\"\n"
    "_brwsr_psl_end:\n"
    ".byte 0\n"
    ".popsection\n");

extern "C" const char brwsr_psl_begin[];
extern "C" const char brwsr_psl_end[];
#else
__asm__(
#ifdef _WIN32
    ".section .rdata,\"dr\"\n"
#else
    ".pushsection .rodata\n"
#endif
    ".globl brwsr_psl_begin\n"
    ".globl brwsr_psl_end\n"
    "brwsr_psl_begin:\n"
    ".incbin \"src/net/public_suffix_list.dat\"\n"
    "brwsr_psl_end:\n"
    ".byte 0\n"
#ifdef _WIN32
    ".text\n");
#else
    ".popsection\n");
#endif

extern "C" const char brwsr_psl_begin[];
extern "C" const char brwsr_psl_end[];
#endif

namespace brwsr {

namespace {

enum RuleBits : uint8_t { kNormal = 1, kWildcard = 2, kException = 4 };

std::string normalize_host(std::string_view host) {
    if (!host.empty() && host.back() == '.') host.remove_suffix(1);
    const std::string ascii = host_to_ascii(host);
    return ascii.empty() ? ascii_lower(host) : ascii;
}

struct SuffixRules {
    struct Rule {
        std::string name;
        uint8_t bits = 0;
    };
    std::vector<Rule> rules;
#ifndef BRWSR_KRNL
    std::once_flag once;
#else
    bool loaded = false;
#endif

    bool parse(std::string_view text) {
        if (text.find("===BEGIN ICANN DOMAINS===") == std::string_view::npos ||
            text.find("===END PRIVATE DOMAINS===") == std::string_view::npos) return false;
        rules.clear();
        for (size_t pos = 0; pos < text.size();) {
            size_t nl = text.find('\n', pos);
            if (nl == std::string_view::npos) nl = text.size();
            std::string_view line = trim_view(text.substr(pos, nl - pos));
            pos = nl + 1;
            if (line.empty() || line.substr(0, 2) == "//") continue;
            line = line.substr(0, line.find_first_of(" \t"));
            uint8_t bits = kNormal;
            if (line[0] == '!') {
                bits = kException;
                line.remove_prefix(1);
            } else if (line.substr(0, 2) == "*.") {
                bits = kWildcard;
                line.remove_prefix(2);
            }
            rules.push_back({normalize_host(line), bits});
        }
        std::sort(rules.begin(), rules.end(), [](const Rule& a, const Rule& b) { return a.name < b.name; });
        size_t w = 0;
        for (size_t i = 0; i < rules.size(); ++i) {
            if (w > 0 && rules[w - 1].name == rules[i].name) rules[w - 1].bits |= rules[i].bits;
            else if (w++ != i) rules[w - 1] = std::move(rules[i]);
        }
        rules.resize(w);
        rules.shrink_to_fit();
        return w > 0;
    }

    void load() {
#ifndef BRWSR_KRNL
        // A distribution-maintained copy is usually newer than the embedded one.
        for (const char* path : {"/usr/share/publicsuffix/public_suffix_list.dat",
                                 "/usr/share/publicsuffix/effective_tld_names.dat"}) {
            FILE* fp = std::fopen(path, "rb");
            if (!fp) continue;
            std::string text;
            char buf[16384];
            for (size_t n; (n = std::fread(buf, 1, sizeof(buf), fp)) > 0;) text.append(buf, n);
            std::fclose(fp);
            if (parse(text)) return;
        }
#endif
        parse(std::string_view(brwsr_psl_begin, static_cast<size_t>(brwsr_psl_end - brwsr_psl_begin)));
    }

    void ensure_loaded() {
#ifndef BRWSR_KRNL
        std::call_once(once, [this]() { load(); });
#else
        if (!loaded) { loaded = true; load(); }
#endif
    }

    uint8_t bits(std::string_view name) const {
        auto it = std::lower_bound(rules.begin(), rules.end(), name,
                                   [](const Rule& r, std::string_view n) { return std::string_view(r.name) < n; });
        return (it != rules.end() && it->name == name) ? it->bits : 0;
    }
};

SuffixRules g_suffix_rules;

// Offset of the public suffix within a normalized host (publicsuffix.org "Algorithm").
size_t public_suffix_offset(std::string_view host) {
    g_suffix_rules.ensure_loaded();
    // Walking from the longest candidate, the first match is the prevailing rule.
    for (size_t pos = 0;;) {
        const std::string_view cand = host.substr(pos);
        const size_t dot = cand.find('.');
        const uint8_t own = g_suffix_rules.bits(cand);
        if (own & kException) return dot == std::string_view::npos ? pos : pos + dot + 1;
        if (own & kNormal) return pos;
        if (dot == std::string_view::npos) return pos; // default rule "*"
        if (g_suffix_rules.bits(cand.substr(dot + 1)) & kWildcard) return pos;
        pos += dot + 1;
    }
}

bool is_well_formed(std::string_view h) {
    return !h.empty() && h.front() != '.' && h.back() != '.' && h.find("..") == std::string_view::npos;
}

} // namespace

bool host_is_ip_literal(std::string_view host) {
    if (host.find(':') != std::string_view::npos) return true;
    struct in_addr a4{};
    return ::inet_pton(AF_INET, std::string(host).c_str(), &a4) == 1;
}

bool is_public_suffix(std::string_view host) {
    if (host_is_ip_literal(host)) return false;
    const std::string h = normalize_host(host);
    return is_well_formed(h) && public_suffix_offset(h) == 0;
}

std::string registrable_domain(std::string_view host) {
    if (host_is_ip_literal(host)) return {};
    const std::string h = normalize_host(host);
    if (!is_well_formed(h)) return {};
    const size_t suffix = public_suffix_offset(h);
    if (suffix < 2) return {};
    const size_t dot = h.rfind('.', suffix - 2);
    return dot == std::string::npos ? h : h.substr(dot + 1);
}

} // namespace brwsr
