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
struct Url;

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
                bool parser_inserted = true,
                bool redirected = false) const; // the paths of the sources do not count after a redirect

    // Evaluate whether an inline <script>/<style> is allowed via 'unsafe-inline',
    // a matching nonce attribute, or a matching 'sha256-'/'sha384-'/'sha512-' content hash.
    bool allows_inline(std::string_view directive,
                       std::string_view page_origin,
                       std::string_view nonce,
                       std::string_view inline_content) const;

    bool empty() const { return _policies.empty() && !_upgrade_insecure_requests; }
    bool active() const { return !_policies.empty(); }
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
                              std::string_view nonce_or_hash, bool parser_inserted, bool redirected = false);

    std::vector<DirectiveMap> _policies;
    bool _upgrade_insecure_requests = false;
};

// ---------------------------------------------------------------------------
// Fetch Standard CORS, Forbidden Headers & Private Network Access (PNA / SSRF)
// ---------------------------------------------------------------------------

enum class IpAddressSpace : uint8_t {
    Local = 0,   // loopback (127.0.0.0/8, ::1, 0.0.0.0, ::, localhost, *.localhost)
    Private = 1, // RFC1918, link-local (169.254.0.0/16, fe80::/10), ULA (fc00::/7), CGNAT
    Public = 2,  // routable public IP or non-local hostname
};

// Classify a host (IPv4, IPv6, IPv4-mapped IPv6, or hostname) into Local / Private / Public space.
IpAddressSpace classify_host_address_space(std::string_view host);

// Private Network Access (PNA) / SSRF guard: blocks public-origin pages from fetching/connecting
// to loopback or private/link-local addresses while preserving loopback-to-loopback dev workflows.
bool is_pna_allowed(const Url& initiator, const Url& target);

bool cors_is_simple_method(std::string_view method);
bool cors_is_simple_header(std::string_view name, std::string_view value);
bool cors_is_simple_request(std::string_view method,
                            const std::vector<std::pair<std::string, std::string>>& headers);

// Sorted lower-case names of the headers that need a preflight.
std::vector<std::string> cors_unsafe_header_names(const std::vector<std::pair<std::string, std::string>>& headers);

// What scripts may not send at all (Fetch Standard: forbidden method, forbidden request-header).
bool is_forbidden_method(std::string_view method);
bool is_fetch_forbidden_header(std::string_view name, std::string_view value = {});

// Drops the response headers that a cross-origin script may not read.
void cors_filter_headers(std::unordered_map<std::string, std::string>& headers, bool credentials);

bool cors_check_headers(const std::unordered_map<std::string, std::string>& headers, std::string_view origin,
                        bool credentials);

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

// ---------------------------------------------------------------------------
// Native TLS X.509 Certificate Verification & Fail-Closed CSPRNG (implemented in tls.cc)
// ---------------------------------------------------------------------------

// Fill `n` bytes from OS/krnl CSPRNG; returns false (fails closed) if entropy is unavailable.
bool tls_fill_csprng(uint8_t* out, size_t n);

// Register additional trusted root CA certificates (DER or PEM) for krnl builds & unit tests.
bool tls_add_trusted_root_ca_der(const uint8_t* der, size_t len);
size_t tls_add_trusted_root_ca_pem(std::string_view pem);
void tls_clear_extra_root_cas();

// Verify a DER-encoded X.509 certificate chain (leaf first) against hostname/SAN (RFC 6125),
// validity timestamps, BasicConstraints/KeyUsage, and RSA/ECDSA-P256 signatures up to a trusted root CA.
// If `now_epoch == 0`, uses current wall-clock time. If `custom_roots != nullptr`, verifies against those roots only.
bool verify_x509_chain(const std::vector<std::vector<uint8_t>>& cert_chain_der,
                       std::string_view hostname,
                       int64_t now_epoch,
                       std::string& error,
                       const std::vector<std::vector<uint8_t>>* custom_roots = nullptr);

} // namespace brwsr
