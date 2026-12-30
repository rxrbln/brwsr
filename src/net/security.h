// W3C Subresource Integrity (SRI), Content-Security-Policy (CSP), and CORS enforcement
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace brwsr {

struct HttpResponse;

// ---------------------------------------------------------------------------
// W3C Subresource Integrity (SRI)
// ---------------------------------------------------------------------------

// Verify data against an HTML integrity attribute (space-separated sha256-/sha384-/sha512-<base64> tokens).
// Follows W3C SRI strongest-algorithm priority and constant-time digest comparison.
// Without any usable token there is nothing to check, so the load is allowed (SRI 3.3.4).
bool verify_sri(std::string_view integrity_attr, const uint8_t* data, size_t len);

// Compute an SRI token ("sha256-<base64>", "sha384-<base64>", or "sha512-<base64>").
std::string compute_sri_hash(std::string_view alg, const uint8_t* data, size_t len);

// ---------------------------------------------------------------------------
// W3C Content-Security-Policy (CSP Level 3)
// ---------------------------------------------------------------------------

// Holds every policy delivered for a document; a load must satisfy all of them.
class CspPolicy {
public:
    // `header` may be a comma-separated list, as produced by combining repeated header fields.
    static CspPolicy parse(std::string_view header);
    void append(std::string_view header);

    // Evaluate whether a directive allows loading/executing resource_url from page_origin.
    // - For inline checks, pass resource_url as "" or "'unsafe-inline'" (with optional nonce_or_hash).
    // - For eval checks, pass resource_url as "'unsafe-eval'".
    // - For URL checks, pass full or relative URL (with optional nonce_or_hash for script/style nonces).
    // - Pass parser_inserted=false for scripts created by script; 'strict-dynamic' trusts only those.
    bool allows(std::string_view directive,
                std::string_view resource_url,
                std::string_view page_origin,
                std::string_view nonce_or_hash = {},
                bool parser_inserted = true) const;

    bool empty() const { return _policies.empty() && !_upgrade_insecure_requests; }
    bool has_directive(std::string_view directive) const;
    bool upgrade_insecure_requests() const { return _upgrade_insecure_requests; }

private:
    struct ParsedSource {
        enum class Kind : uint8_t {
            None = 0,
            Self,
            UnsafeInline,
            UnsafeEval,
            WildcardAll,
            Scheme,
            Nonce,
            Hash,
            Host,
        };
        Kind kind = Kind::None;
        std::string scheme;   // lowercased scheme (or lowercased hash algorithm for Hash)
        std::string host;     // lowercased host (or suffix after "*." when wildcard_sub is true)
        std::string path;     // case-sensitive path
        std::string value;    // case-sensitive nonce or base64 digest
        int32_t port = -1;    // -1 = default/unspecified, 0 = '*', 1..65535 = explicit port
        bool host_any = false;
        bool wildcard_sub = false;
        bool path_prefix = false;
    };

    struct ParsedDirective {
        std::vector<ParsedSource> sources;
        bool has_unsafe_inline = false;
        bool has_unsafe_eval = false;
        bool has_nonce_or_hash = false;
        bool has_strict_dynamic = false;
    };

    using DirectiveMap = std::unordered_map<std::string, ParsedDirective>;

    void append_one(std::string_view policy);
    static const ParsedDirective* resolve_directive(const DirectiveMap& policy, std::string_view directive);
    static bool policy_allows(const DirectiveMap& policy, std::string_view directive,
                              std::string_view resource_url, std::string_view page_origin,
                              std::string_view nonce_or_hash, bool parser_inserted);

    std::vector<DirectiveMap> _policies;
    bool _upgrade_insecure_requests = false;
};

// ---------------------------------------------------------------------------
// Fetch Standard CORS Evaluation Helpers
// ---------------------------------------------------------------------------

bool cors_is_simple_method(std::string_view method);
bool cors_is_simple_header(std::string_view name, std::string_view value);
bool cors_is_simple_request(std::string_view method,
                            const std::vector<std::pair<std::string, std::string>>& headers);

// Verify Access-Control-Allow-Origin (+ Access-Control-Allow-Credentials when credentials==true).
bool cors_check_response(const HttpResponse& res, std::string_view origin, bool credentials = false);

// Verify OPTIONS preflight response (2xx status + ACAO + ACAC + ACAM + ACAH).
bool cors_check_preflight(const HttpResponse& preflight_res,
                          std::string_view origin,
                          std::string_view req_method,
                          const std::vector<std::string>& req_headers,
                          bool credentials = false);

// Parse Access-Control-Max-Age header (clamped to Fetch Standard ceiling of 86400s; defaults to 5s if absent).
bool cors_parse_max_age(const HttpResponse& preflight_res, int64_t& out_seconds);

// Fetch Standard §4.9 CORS preflight cache keyed by (origin, url, method, request_headers, credentials).
class CorsPreflightCache {
public:
    bool lookup(std::string_view origin,
                std::string_view url,
                std::string_view method,
                const std::vector<std::string>& req_headers,
                bool credentials,
                int64_t now_epoch) const;

    void store(std::string_view origin,
               std::string_view url,
               std::string_view method,
               const std::vector<std::string>& req_headers,
               bool credentials,
               int64_t max_age_seconds,
               int64_t now_epoch);

    void clear();
    size_t size() const;

private:
    static std::string make_key(std::string_view origin,
                                std::string_view url,
                                std::string_view method,
                                const std::vector<std::string>& req_headers,
                                bool credentials);

    mutable std::unordered_map<std::string, int64_t> _entries;
};

} // namespace brwsr
