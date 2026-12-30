// Public Suffix List lookup (registrable domain, cookie Domain checks, schemeful same-site)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <string>
#include <string_view>

namespace brwsr {

// True for IPv4 literals and (optionally bracketed) IPv6 literals.
bool host_is_ip_literal(std::string_view host);

// True if `host` itself is a public suffix ("com", "co.uk", "github.io", any unlisted single label).
bool is_public_suffix(std::string_view host);

// eTLD+1 of `host` in lower-case A-label form; empty for IP literals and public suffixes.
std::string registrable_domain(std::string_view host);

} // namespace brwsr
