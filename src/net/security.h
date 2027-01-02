// W3C Subresource Integrity (SRI), Content-Security-Policy (CSP), and CORS enforcement
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace brwsr {

struct HttpResponse;
struct Url;

// Fetch Standard request concepts (shared with http.h).
enum class RequestMode : uint8_t { Navigate, SameOrigin, NoCors, Cors };
enum class RequestDestination : uint8_t { Document, Iframe, Empty, Script, Style, Image, Font, Audio, Video, Worker };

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

    // Evaluate CSP3 frame-ancestors against every ancestor origin (empty ancestor_origins = top-level, allowed).
    bool allows_frame_ancestors(const Url& frame_url, const std::vector<std::string>& ancestor_origins) const;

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
        bool has_wasm_unsafe_eval = false;
        bool has_nonce_or_hash = false;
        bool has_strict_dynamic = false;
    };

    using DirectiveMap = std::unordered_map<std::string, ParsedDirective>;

    void append_one(std::string_view policy);
    static const ParsedDirective* resolve_directive(const DirectiveMap& policy, std::string_view directive);
    static bool policy_allows(const DirectiveMap& policy, std::string_view directive,
                              std::string_view resource_url, std::string_view page_origin,
                              std::string_view nonce_or_hash, bool parser_inserted, bool redirected = false);

    // The latest first. A copy of the list shares what it has, as each document and each <meta> makes one
    class PolicyList {
        struct Link {
            DirectiveMap policy;
            mutable std::shared_ptr<const Link> older;
            Link(DirectiveMap&& p, std::shared_ptr<const Link>&& o) : policy(std::move(p)), older(std::move(o)) {}
            Link(const Link&) = delete;
            Link& operator=(const Link&) = delete;
            ~Link(); // without recursion
        };
        std::shared_ptr<const Link> _last;
    public:
        class const_iterator {
            const Link* _at;
        public:
            using iterator_category = std::forward_iterator_tag;
            using value_type = DirectiveMap;
            using difference_type = std::ptrdiff_t;
            using pointer = const DirectiveMap*;
            using reference = const DirectiveMap&;
            explicit const_iterator(const Link* at = nullptr) : _at(at) {}
            reference operator*() const { return _at->policy; }
            pointer operator->() const { return &_at->policy; }
            const_iterator& operator++() { _at = _at->older.get(); return *this; }
            const_iterator operator++(int) { const_iterator was = *this; ++*this; return was; }
            bool operator==(const const_iterator& o) const { return _at == o._at; }
        };
        const_iterator begin() const { return const_iterator(_last.get()); }
        const_iterator end() const { return const_iterator(); }
        bool empty() const { return !_last; }
        void push(DirectiveMap&& policy) { _last = std::make_shared<const Link>(std::move(policy), std::move(_last)); }
    };

    PolicyList _policies;
    bool _upgrade_insecure_requests = false;
};

// CSP 3 "CSP list" of one document: its policies, null = none, and the origin that 'self' stands for in them.
// A copy is what a document without an address of its own takes over from its maker.
struct DocumentCsp {
    std::shared_ptr<const CspPolicy> policies; // shared with the requests, so never changed
    std::string self;

    void append(std::string_view header);
    bool active() const { return policies && policies->active(); }
    void upgrade(Url& url) const; // upgrade-insecure-requests
    bool allows(std::string_view directive, std::string_view url, std::string_view nonce = {}, bool parser_inserted = true) const {
        return !policies || policies->allows(directive, url, self, nonce, parser_inserted);
    }
    bool allows_inline(std::string_view directive, std::string_view nonce, std::string_view text) const {
        return !policies || policies->allows_inline(directive, self, nonce, text);
    }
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
// RFC 6797 HTTP Strict Transport Security (HSTS)
// ---------------------------------------------------------------------------

struct HstsDirective {
    int64_t max_age = -1; // >= 0 when valid
    bool include_subdomains = false;
    bool valid = false;
};

struct HstsEntry {
    int64_t expires_epoch = 0;
    bool include_subdomains = false;
};

// Parse Strict-Transport-Security response header (RFC 6797 §6.1).
bool parse_hsts_header(std::string_view header, HstsDirective& out);

class HstsStore {
public:
    // Record/update/remove HSTS policy from an HTTPS response (ignores non-HTTPS & IP literals).
    bool process_header(const Url& url, std::string_view header, int64_t now_epoch);

    // True if `host` is covered by a non-expired HSTS policy (exact or parent includeSubDomains).
    bool should_upgrade(std::string_view host, int64_t now_epoch) const;

    // Upgrade `http://` URL in place to `https://` (port 80 -> default 443) if covered by HSTS.
    bool upgrade_url(Url& url, int64_t now_epoch) const;

    void remove(std::string_view host);
    void clear();
    size_t size() const;

    // Deterministic line-oriented text serialization (host\texpires_epoch\tinclude_subdomains\n).
    std::string serialize(int64_t now_epoch = 0) const;
    size_t deserialize(std::string_view data, int64_t now_epoch = 0);

private:
    static std::string normalize_host(std::string_view host);
    mutable std::unordered_map<std::string, HstsEntry> _entries;
};

// ---------------------------------------------------------------------------
// X-Frame-Options & CSP frame-ancestors
// ---------------------------------------------------------------------------

enum class XFrameOptions : uint8_t {
    None = 0,
    Deny = 1,
    SameOrigin = 2,
};

XFrameOptions parse_x_frame_options(std::string_view header);

// Returns true if framing `frame_url` inside `ancestor_origins` is allowed by CSP frame-ancestors
// (which obsoletes X-Frame-Options when present) or X-Frame-Options (DENY / SAMEORIGIN).
bool is_framing_allowed(const std::unordered_map<std::string, std::string>& response_headers,
                        const Url& frame_url,
                        const std::vector<std::string>& ancestor_origins);

// ---------------------------------------------------------------------------
// X-Content-Type-Options: nosniff & Fetch MIME Validation
// ---------------------------------------------------------------------------

bool has_nosniff(const std::unordered_map<std::string, std::string>& headers);
std::string extract_mime_essence(std::string_view content_type);
bool is_valid_script_mime(std::string_view content_type);
bool is_valid_style_mime(std::string_view content_type);
bool is_valid_image_mime(std::string_view content_type);
bool is_nosniff_blocked(const std::unordered_map<std::string, std::string>& response_headers,
                        RequestDestination destination);

// ---------------------------------------------------------------------------
// W3C Referrer Policy
// ---------------------------------------------------------------------------

enum class ReferrerPolicy : uint8_t {
    NoReferrer = 0,
    NoReferrerWhenDowngrade,
    Origin,
    OriginWhenCrossOrigin,
    SameOrigin,
    StrictOrigin,
    StrictOriginWhenCrossOrigin, // W3C default
    UnsafeUrl,
};

// Parse Referrer-Policy header (comma-separated fallback tokens; last valid token wins).
// Returns true if a valid token was found; otherwise sets `out` to StrictOriginWhenCrossOrigin.
bool parse_referrer_policy(std::string_view header, ReferrerPolicy& out);
ReferrerPolicy parse_referrer_policy(std::string_view header);

// Compute the sanitized Referer header value (empty string = omit Referer header).
// document.referrer of a document that no server sent (data:, blob:, about:srcdoc)
std::string local_document_referrer(std::string_view referrer_url, ReferrerPolicy policy);
std::string compute_referer(std::string_view referrer_url,
                            const Url& target_url,
                            ReferrerPolicy policy = ReferrerPolicy::StrictOriginWhenCrossOrigin);

// ---------------------------------------------------------------------------
// WHATWG Fetch Bad-Port Blocking & Active Mixed Content Blocking
// ---------------------------------------------------------------------------

// True if `port` is on the WHATWG Fetch Standard bad-port list for `scheme`.
bool is_bad_port(uint16_t port, std::string_view scheme = {});

// True for loopback hosts exempt from Mixed Content (127.0.0.0/8, ::1, localhost, *.localhost).
bool is_loopback_host(std::string_view host);

// Secure Contexts 3.2 "Is url potentially trustworthy?"
bool is_trustworthy_url(const Url& u);

// True if loading `target_url` from `initiator_url` for `destination` is blocked as active mixed content.
bool is_mixed_content_blocked(const Url& initiator_url,
                              const Url& target_url,
                              RequestDestination destination);

// ---------------------------------------------------------------------------
// Cross-Origin-Resource-Policy (CORP) & COOP / COEP Cross-Origin Isolation
// ---------------------------------------------------------------------------

enum class CorpPolicy : uint8_t {
    None = 0,
    SameOrigin = 1,
    SameSite = 2,
    CrossOrigin = 3,
};

CorpPolicy parse_corp_header(std::string_view header);
bool is_corp_allowed(const std::unordered_map<std::string, std::string>& response_headers,
                     std::string_view initiator_origin,
                     const Url& resource_url,
                     RequestMode mode);

enum class CoopPolicy : uint8_t {
    UnsafeNone = 0,
    SameOriginAllowPopups = 1,
    SameOrigin = 2,
};

enum class CoepPolicy : uint8_t {
    UnsafeNone = 0,
    RequireCorp = 1,
    Credentialless = 2,
};

CoopPolicy parse_coop_header(std::string_view header);
CoepPolicy parse_coep_header(std::string_view header);
bool is_cross_origin_isolated(CoopPolicy coop, CoepPolicy coep);
bool is_cross_origin_isolated(const std::unordered_map<std::string, std::string>& response_headers);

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
