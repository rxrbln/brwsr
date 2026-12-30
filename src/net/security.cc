// W3C Subresource Integrity (SRI), Content-Security-Policy (CSP), and CORS enforcement
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "net/security.h"

#include "core/str.h"
#include "core/url.h"
#include "crypto/wipe.h"
#include "net/http.h"
#include "net/webcrypto.h"

#include <algorithm>
#include <cstring>

namespace brwsr {

namespace {

bool decode_base64_strict(std::string_view in, std::vector<uint8_t>& out) {
    out.clear();
    if (in.empty()) return false;
    auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+' || c == '-') return 62;
        if (c == '/' || c == '_') return 63;
        return -1;
    };
    uint32_t acc = 0;
    int bits = 0;
    bool seen_pad = false;
    for (char c : in) {
        if (c == '=') {
            seen_pad = true;
            continue;
        }
        if (seen_pad) return false;
        int v = val(c);
        if (v < 0) return false;
        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((acc >> bits) & 0xFFu));
        }
    }
    return !out.empty();
}

std::string encode_base64(const uint8_t* data, size_t len) {
    static constexpr char kTbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    size_t i = 0;
    while (i + 3 <= len) {
        uint32_t v = (static_cast<uint32_t>(data[i]) << 16) |
                     (static_cast<uint32_t>(data[i + 1]) << 8) |
                     static_cast<uint32_t>(data[i + 2]);
        out.push_back(kTbl[(v >> 18) & 0x3Fu]);
        out.push_back(kTbl[(v >> 12) & 0x3Fu]);
        out.push_back(kTbl[(v >> 6) & 0x3Fu]);
        out.push_back(kTbl[v & 0x3Fu]);
        i += 3;
    }
    if (i < len) {
        uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        if (i + 1 < len) v |= static_cast<uint32_t>(data[i + 1]) << 8;
        out.push_back(kTbl[(v >> 18) & 0x3Fu]);
        out.push_back(kTbl[(v >> 12) & 0x3Fu]);
        out.push_back((i + 1 < len) ? kTbl[(v >> 6) & 0x3Fu] : '=');
        out.push_back('=');
    }
    return out;
}

int sri_alg_priority(std::string_view alg, size_t& expected_len) {
    if (ascii_ieq(alg, "sha256")) { expected_len = 32; return 1; }
    if (ascii_ieq(alg, "sha384")) { expected_len = 48; return 2; }
    if (ascii_ieq(alg, "sha512")) { expected_len = 64; return 3; }
    return 0;
}

bool is_fetch_directive(std::string_view dir) {
    return dir == "script-src" || dir == "script-src-elem" || dir == "script-src-attr" ||
           dir == "style-src"  || dir == "style-src-elem"  || dir == "style-src-attr"  ||
           dir == "img-src"    || dir == "connect-src"     || dir == "font-src"        ||
           dir == "frame-src"  || dir == "child-src"       || dir == "media-src"       ||
           dir == "object-src" || dir == "worker-src"      || dir == "manifest-src"    ||
           dir == "prefetch-src";
}

bool csp_scheme_matches(std::string_view expr_scheme, std::string_view res_scheme) {
    if (ascii_ieq(expr_scheme, res_scheme)) return true;
    // CSP3 §6.7.2.2: http: matches https: and ws: matches wss:
    if (ascii_ieq(expr_scheme, "http") && ascii_ieq(res_scheme, "https")) return true;
    if (ascii_ieq(expr_scheme, "ws") && ascii_ieq(res_scheme, "wss")) return true;
    return false;
}

bool header_list_contains(std::string_view csv, std::string_view needle, bool case_insensitive, bool allow_wildcard) {
    size_t pos = 0;
    while (pos < csv.size()) {
        size_t comma = csv.find(',', pos);
        if (comma == std::string_view::npos) comma = csv.size();
        std::string_view tok = trim_view(csv.substr(pos, comma - pos));
        pos = comma + 1;
        if (tok.empty()) continue;
        if (allow_wildcard && tok == "*") return true;
        if (case_insensitive ? ascii_ieq(tok, needle) : (tok == needle)) return true;
    }
    return false;
}

} // namespace

// ---------------------------------------------------------------------------
// W3C Subresource Integrity (SRI)
// ---------------------------------------------------------------------------

std::string compute_sri_hash(std::string_view alg, const uint8_t* data, size_t len) {
    size_t expected_len = 0;
    if (sri_alg_priority(alg, expected_len) == 0) return {};
    std::string lalg = ascii_lower(alg);
    std::vector<uint8_t> digest;
    if (!webcrypto_digest(lalg, data, len, digest) || digest.size() != expected_len) return {};
    return lalg + "-" + encode_base64(digest.data(), digest.size());
}

bool verify_sri(std::string_view integrity_attr, const uint8_t* data, size_t len) {
    auto tokens = split_ws(integrity_attr);
    if (tokens.empty()) return true;

    struct ParsedToken {
        std::string alg;
        int priority = 0;
        std::vector<uint8_t> expected;
    };
    std::vector<ParsedToken> parsed;
    int max_priority = 0;

    for (std::string_view tok : tokens) {
        size_t qmark = tok.find('?');
        if (qmark != std::string_view::npos) tok = tok.substr(0, qmark);
        size_t dash = tok.find('-');
        if (dash == std::string_view::npos || dash == 0 || dash + 1 >= tok.size()) continue;

        std::string_view alg = tok.substr(0, dash);
        std::string_view b64 = tok.substr(dash + 1);
        size_t expected_len = 0;
        int prio = sri_alg_priority(alg, expected_len);
        if (prio == 0) continue;

        std::vector<uint8_t> raw;
        if (!decode_base64_strict(b64, raw)) continue;
        // Record token even if decoded length is wrong so a malformed token for the strongest
        // algorithm still participates cleanly; mismatch will fail verification.
        ParsedToken pt;
        pt.alg = ascii_lower(alg);
        pt.priority = prio;
        pt.expected = std::move(raw);
        if (prio > max_priority) max_priority = prio;
        parsed.push_back(std::move(pt));
    }

    if (parsed.empty()) return true;

    const char* strongest_alg = (max_priority == 3) ? "sha512" : (max_priority == 2 ? "sha384" : "sha256");
    std::vector<uint8_t> actual;
    if (!webcrypto_digest(strongest_alg, data, len, actual)) return false;

    for (const auto& pt : parsed) {
        if (pt.priority != max_priority) continue;
        if (pt.expected.size() == actual.size() &&
            crypto::equal(pt.expected.data(), actual.data(), actual.size())) {
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// W3C Content-Security-Policy (CSP Level 3)
// ---------------------------------------------------------------------------

CspPolicy CspPolicy::parse(std::string_view header) {
    CspPolicy pol;
    pol.append(header);
    return pol;
}

void CspPolicy::append(std::string_view header) {
    while (!header.empty()) {
        const size_t comma = header.find(',');
        append_one(header.substr(0, comma));
        header = comma == std::string_view::npos ? std::string_view{} : header.substr(comma + 1);
    }
}

void CspPolicy::append_one(std::string_view header) {
    DirectiveMap directives;
    size_t pos = 0;
    while (pos < header.size()) {
        size_t semi = header.find(';', pos);
        if (semi == std::string_view::npos) semi = header.size();
        std::string_view dir_part = trim_view(header.substr(pos, semi - pos));
        pos = semi + 1;
        if (dir_part.empty()) continue;

        auto toks = split_ws(dir_part);
        if (toks.empty()) continue;
        std::string name = ascii_lower(toks[0]);
        if (name == "upgrade-insecure-requests") {
            _upgrade_insecure_requests = true;
            continue;
        }
        // CSP3 §2.2.1: ignore duplicate directive names within a single policy
        if (directives.find(name) != directives.end()) continue;

        ParsedDirective dir;
        dir.sources.reserve(toks.size() > 1 ? toks.size() - 1 : 0);
        for (size_t i = 1; i < toks.size(); ++i) {
            std::string_view tok = toks[i];
            if (tok.empty()) continue;

            ParsedSource ps;
            if (tok.size() >= 2 && tok.front() == '\'' && tok.back() == '\'') {
                std::string_view inner = tok.substr(1, tok.size() - 2);
                if (ascii_ieq(inner, "none")) {
                    ps.kind = ParsedSource::Kind::None;
                } else if (ascii_ieq(inner, "self")) {
                    ps.kind = ParsedSource::Kind::Self;
                } else if (ascii_ieq(inner, "unsafe-inline")) {
                    ps.kind = ParsedSource::Kind::UnsafeInline;
                    dir.has_unsafe_inline = true;
                } else if (ascii_ieq(inner, "unsafe-eval")) {
                    ps.kind = ParsedSource::Kind::UnsafeEval;
                    dir.has_unsafe_eval = true;
                } else if (ascii_ieq(inner, "strict-dynamic")) {
                    dir.has_strict_dynamic = true;
                } else if (ascii_istarts_with(inner, "nonce-")) {
                    ps.kind = ParsedSource::Kind::Nonce;
                    std::string_view nval = inner.substr(6);
                    ps.value.assign(nval.data(), nval.size());
                    dir.has_nonce_or_hash = true;
                } else if (ascii_istarts_with(inner, "sha256-") ||
                           ascii_istarts_with(inner, "sha384-") ||
                           ascii_istarts_with(inner, "sha512-")) {
                    size_t dash = inner.find('-');
                    ps.kind = ParsedSource::Kind::Hash;
                    ps.scheme = ascii_lower(inner.substr(0, dash));
                    std::string_view hval = inner.substr(dash + 1);
                    ps.value.assign(hval.data(), hval.size());
                    dir.has_nonce_or_hash = true;
                } else {
                    ps.kind = ParsedSource::Kind::None;
                }
                dir.sources.push_back(std::move(ps));
                continue;
            }

            if (tok == "*") {
                ps.kind = ParsedSource::Kind::WildcardAll;
                dir.sources.push_back(std::move(ps));
                continue;
            }

            // Scheme source: e.g. "data:", "https:", "blob:"
            if (tok.size() >= 2 && tok.back() == ':' && tok.find('/') == std::string_view::npos) {
                ps.kind = ParsedSource::Kind::Scheme;
                ps.scheme = ascii_lower(tok.substr(0, tok.size() - 1));
                dir.sources.push_back(std::move(ps));
                continue;
            }

            // Pre-parse host source: [scheme://][*.]host[:port|*][/path]
            std::string_view rest = tok;
            size_t scheme_sep = rest.find("://");
            if (scheme_sep != std::string_view::npos) {
                ps.scheme = ascii_lower(rest.substr(0, scheme_sep));
                rest = rest.substr(scheme_sep + 3);
            }

            size_t slash = rest.find('/');
            if (slash != std::string_view::npos) {
                std::string_view psv = rest.substr(slash);
                ps.path.assign(psv.data(), psv.size());
                ps.path_prefix = !ps.path.empty() && ps.path.back() == '/';
                rest = rest.substr(0, slash);
            }

            std::string_view host = rest;
            std::string_view port_str;
            if (!host.empty() && host.front() == '[') {
                size_t close = host.find(']');
                if (close == std::string_view::npos) {
                    ps.kind = ParsedSource::Kind::None;
                    dir.sources.push_back(std::move(ps));
                    continue;
                }
                if (close + 1 < host.size() && host[close + 1] == ':') {
                    port_str = host.substr(close + 2);
                }
                host = host.substr(1, close - 1);
            } else {
                size_t colon = host.rfind(':');
                if (colon != std::string_view::npos) {
                    port_str = host.substr(colon + 1);
                    host = host.substr(0, colon);
                }
            }

            if (host.empty()) {
                ps.kind = ParsedSource::Kind::None;
                dir.sources.push_back(std::move(ps));
                continue;
            }

            if (!port_str.empty()) {
                if (port_str == "*") {
                    ps.port = 0;
                } else {
                    int p = 0;
                    if (!parse_int(port_str, p) || p < 1 || p > 65535) {
                        ps.kind = ParsedSource::Kind::None;
                        dir.sources.push_back(std::move(ps));
                        continue;
                    }
                    ps.port = p;
                }
            }

            ps.kind = ParsedSource::Kind::Host;
            if (host == "*") {
                ps.host_any = true;
            } else if (host.size() > 2 && host[0] == '*' && host[1] == '.') {
                ps.wildcard_sub = true;
                ps.host = ascii_lower(host.substr(2));
            } else {
                ps.host = ascii_lower(host);
            }
            dir.sources.push_back(std::move(ps));
        }
        directives.emplace(std::move(name), std::move(dir));
    }
    if (!directives.empty()) _policies.push_back(std::move(directives));
}

bool CspPolicy::has_directive(std::string_view directive) const {
    const std::string ldir = ascii_lower(directive);
    return std::any_of(_policies.begin(), _policies.end(),
                       [&](const DirectiveMap& p) { return p.find(ldir) != p.end(); });
}

const CspPolicy::ParsedDirective* CspPolicy::resolve_directive(const DirectiveMap& directives,
                                                               std::string_view directive) {
    std::string ldir = ascii_lower(directive);
    auto it = directives.find(ldir);
    if (it != directives.end()) return &it->second;

    if (ldir == "script-src-elem" || ldir == "script-src-attr") {
        auto s = directives.find("script-src");
        if (s != directives.end()) return &s->second;
    } else if (ldir == "style-src-elem" || ldir == "style-src-attr") {
        auto s = directives.find("style-src");
        if (s != directives.end()) return &s->second;
    } else if (ldir == "frame-src" || ldir == "worker-src") {
        auto c = directives.find("child-src");
        if (c != directives.end()) return &c->second;
        auto s = directives.find("script-src");
        if (ldir == "worker-src" && s != directives.end()) return &s->second;
    }

    if (is_fetch_directive(ldir)) {
        auto def = directives.find("default-src");
        if (def != directives.end()) return &def->second;
    }
    return nullptr;
}

bool CspPolicy::allows(std::string_view directive,
                       std::string_view resource_url,
                       std::string_view page_origin,
                       std::string_view nonce_or_hash,
                       bool parser_inserted) const {
    return std::all_of(_policies.begin(), _policies.end(), [&](const DirectiveMap& p) {
        return policy_allows(p, directive, resource_url, page_origin, nonce_or_hash, parser_inserted);
    });
}

bool CspPolicy::policy_allows(const DirectiveMap& policy, std::string_view directive,
                              std::string_view resource_url, std::string_view page_origin,
                              std::string_view nonce_or_hash, bool parser_inserted) {
    const ParsedDirective* dir = resolve_directive(policy, directive);
    if (!dir) return true; // No applicable directive => allowed
    const bool strict_dynamic = dir->has_strict_dynamic &&
                                (ascii_istarts_with(directive, "script-src") || ascii_ieq(directive, "worker-src"));
    if (dir->sources.empty()) return false;

    auto matches_nonce_or_hash = [&]() -> bool {
        if (!dir->has_nonce_or_hash || nonce_or_hash.empty()) return false;
        std::string_view clean = trim_view(nonce_or_hash);
        if (clean.size() >= 2 && clean.front() == '\'' && clean.back() == '\'') {
            clean = clean.substr(1, clean.size() - 2);
        }
        if (clean.empty()) return false;
        const std::string_view supplied_nonce = ascii_istarts_with(clean, "nonce-") ? clean.substr(6) : clean;
        const size_t dash_c = clean.find('-');
        for (const auto& src : dir->sources) {
            if (src.kind == ParsedSource::Kind::Nonce) {
                if (!src.value.empty() && src.value.size() == supplied_nonce.size() &&
                    crypto::equal(src.value.data(), supplied_nonce.data(), src.value.size())) {
                    return true;
                }
            } else if (src.kind == ParsedSource::Kind::Hash) {
                if (dash_c != std::string_view::npos && dash_c == src.scheme.size() &&
                    ascii_ieq(src.scheme, clean.substr(0, dash_c))) {
                    std::string_view b2 = clean.substr(dash_c + 1);
                    if (!src.value.empty() && src.value.size() == b2.size() &&
                        crypto::equal(src.value.data(), b2.data(), src.value.size())) {
                        return true;
                    }
                }
            }
        }
        return false;
    };

    std::string_view rurl = trim_view(resource_url);

    // 1. Eval check
    if (ascii_ieq(rurl, "'unsafe-eval'") || ascii_ieq(rurl, "eval")) {
        return dir->has_unsafe_eval;
    }

    // 2. Inline script/style check
    if (rurl.empty() || ascii_ieq(rurl, "'unsafe-inline'") || ascii_ieq(rurl, "inline")) {
        if (matches_nonce_or_hash()) return true;
        // CSP3 §6.6.1.2: 'unsafe-inline' is ignored if any nonce or hash source is present
        return dir->has_unsafe_inline && !dir->has_nonce_or_hash && !strict_dynamic;
    }

    // 3. Matching nonce/hash also allows external script/style elements (CSP3)
    if (!nonce_or_hash.empty() && matches_nonce_or_hash()) {
        return true;
    }

    // CSP3 §6.7.1.1: 'strict-dynamic' replaces every host, scheme and 'self' source
    if (strict_dynamic) return !parser_inserted;

    Url page_url = Url::parse(page_origin);
    Url res_url = page_url.valid ? Url::resolve(page_url, rurl) : Url::parse(rurl);
    if (!res_url.valid) return false;

    const std::string lres_host = ascii_lower(res_url.host);
    const uint16_t res_port = res_url.effective_port();
    const uint16_t page_port = page_url.valid ? page_url.effective_port() : 0;
    uint16_t res_def_port = 0;
    if (res_url.scheme == "http" || res_url.scheme == "ws") res_def_port = 80;
    else if (res_url.scheme == "https" || res_url.scheme == "wss") res_def_port = 443;
    const std::string_view rpath = res_url.path.empty() ? std::string_view("/") : std::string_view(res_url.path);

    for (const auto& src : dir->sources) {
        switch (src.kind) {
        case ParsedSource::Kind::None:
        case ParsedSource::Kind::UnsafeInline:
        case ParsedSource::Kind::UnsafeEval:
        case ParsedSource::Kind::Nonce:
        case ParsedSource::Kind::Hash:
            break;
        case ParsedSource::Kind::Self:
            if (page_url.valid &&
                ascii_ieq(res_url.scheme, page_url.scheme) &&
                ascii_ieq(res_url.host, page_url.host) &&
                res_port == page_port) {
                return true;
            }
            break;
        case ParsedSource::Kind::WildcardAll:
            // CSP3 §6.7.2.1: '*' matches network schemes only (not data:, blob:, filesystem:)
            if (res_url.scheme == "http" || res_url.scheme == "https" ||
                res_url.scheme == "ws"   || res_url.scheme == "wss") {
                return true;
            }
            break;
        case ParsedSource::Kind::Scheme:
            if (csp_scheme_matches(src.scheme, res_url.scheme)) return true;
            break;
        case ParsedSource::Kind::Host: {
            if (lres_host.empty()) break;
            // 1. Scheme check
            if (!src.scheme.empty()) {
                if (!csp_scheme_matches(src.scheme, res_url.scheme)) break;
            } else if (page_url.valid && !page_url.scheme.empty()) {
                if (!csp_scheme_matches(page_url.scheme, res_url.scheme)) break;
            }
            // 2. Host check (pre-lowercased)
            if (!src.host_any) {
                if (src.wildcard_sub) {
                    if (lres_host.size() <= src.host.size() + 1) break;
                    if (lres_host[lres_host.size() - src.host.size() - 1] != '.') break;
                    if (lres_host.compare(lres_host.size() - src.host.size(), src.host.size(), src.host) != 0) break;
                } else {
                    if (lres_host != src.host) break;
                }
            }
            // 3. Port check
            if (src.port > 0) {
                if (res_port != static_cast<uint16_t>(src.port)) break;
            } else if (src.port < 0) {
                if (res_def_port != 0 && res_port != res_def_port) {
                    if (!page_url.valid || res_port != page_port) break;
                }
            }
            // 4. Path check
            if (!src.path.empty()) {
                if (src.path_prefix) {
                    if (rpath.size() < src.path.size() || rpath.substr(0, src.path.size()) != src.path) break;
                } else {
                    if (rpath != src.path) break;
                }
            }
            return true;
        }
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// Fetch Standard CORS Evaluation Helpers
// ---------------------------------------------------------------------------

bool cors_is_simple_method(std::string_view method) {
    return ascii_ieq(method, "GET") || ascii_ieq(method, "HEAD") || ascii_ieq(method, "POST");
}

bool cors_is_simple_header(std::string_view name, std::string_view value) {
    std::string lname = ascii_lower(trim_view(name));
    if (lname == "accept" || lname == "accept-language" || lname == "content-language") {
        if (value.size() > 128) return false;
        for (char c : value) {
            unsigned char u = static_cast<unsigned char>(c);
            if ((u < 0x20 && c != '\t') || u == 0x7F) return false;
        }
        return true;
    }
    if (lname == "content-type") {
        size_t semi = value.find(';');
        std::string_view mime = trim_view(semi == std::string_view::npos ? value : value.substr(0, semi));
        return ascii_ieq(mime, "application/x-www-form-urlencoded") ||
               ascii_ieq(mime, "multipart/form-data") ||
               ascii_ieq(mime, "text/plain");
    }
    return false;
}

bool cors_is_simple_request(std::string_view method,
                            const std::vector<std::pair<std::string, std::string>>& headers) {
    if (!cors_is_simple_method(method)) return false;
    for (const auto& kv : headers) {
        if (!cors_is_simple_header(kv.first, kv.second)) return false;
    }
    return true;
}

bool cors_check_response(const HttpResponse& res, std::string_view origin, bool credentials) {
    if (!res.error.empty() || res.status <= 0) return false;
    auto it = res.headers.find("access-control-allow-origin");
    if (it == res.headers.end()) return false;
    std::string_view acao = trim_view(it->second);
    if (acao.empty()) return false;

    if (credentials) {
        // Fetch §4.9: wildcard '*' is forbidden when credentials mode is 'include'
        if (acao == "*") return false;
        if (!ascii_ieq(acao, trim_view(origin))) return false;
        auto cit = res.headers.find("access-control-allow-credentials");
        if (cit == res.headers.end() || trim_view(cit->second) != "true") return false;
        return true;
    }
    return acao == "*" || ascii_ieq(acao, trim_view(origin));
}

bool cors_check_preflight(const HttpResponse& preflight_res,
                          std::string_view origin,
                          std::string_view req_method,
                          const std::vector<std::string>& req_headers,
                          bool credentials) {
    if (!preflight_res.ok()) return false;
    if (!cors_check_response(preflight_res, origin, credentials)) return false;

    if (!cors_is_simple_method(req_method)) {
        auto mit = preflight_res.headers.find("access-control-allow-methods");
        if (mit == preflight_res.headers.end()) return false;
        if (!header_list_contains(mit->second, req_method, true, !credentials)) return false;
    }

    if (!req_headers.empty()) {
        auto hit = preflight_res.headers.find("access-control-allow-headers");
        if (hit == preflight_res.headers.end()) return false;
        for (const auto& h : req_headers) {
            if (!header_list_contains(hit->second, h, true, !credentials)) return false;
        }
    }
    return true;
}

bool cors_parse_max_age(const HttpResponse& preflight_res, int64_t& out_seconds) {
    // Fetch Standard §4.9: default preflight cache max-age is 5 seconds when header is absent.
    auto it = preflight_res.headers.find("access-control-max-age");
    if (it == preflight_res.headers.end()) {
        out_seconds = 5;
        return true;
    }
    std::string_view s = trim_view(it->second);
    if (s.empty()) {
        out_seconds = 0;
        return false;
    }
    int64_t acc = 0;
    for (char c : s) {
        if (!is_ascii_digit(c)) {
            out_seconds = 0;
            return false;
        }
        int64_t d = static_cast<int64_t>(c - '0');
        if (acc > 86400) {
            acc = 86400;
        } else {
            acc = acc * 10 + d;
        }
    }
    if (acc > 86400) acc = 86400;
    out_seconds = acc;
    return true;
}

std::string CorsPreflightCache::make_key(std::string_view origin,
                                         std::string_view url,
                                         std::string_view method,
                                         const std::vector<std::string>& req_headers,
                                         bool credentials) {
    std::string k;
    k.reserve(origin.size() + url.size() + method.size() + 32);
    k += ascii_lower(trim_view(origin));
    k.push_back('\x1f');
    k += url;
    k.push_back('\x1f');
    for (char c : method) {
        k.push_back((c >= 'a' && c <= 'z') ? static_cast<char>(c - ('a' - 'A')) : c);
    }
    k.push_back('\x1f');
    k.push_back(credentials ? '1' : '0');
    if (!req_headers.empty()) {
        std::vector<std::string> sorted;
        sorted.reserve(req_headers.size());
        for (const auto& h : req_headers) sorted.push_back(ascii_lower(trim_view(h)));
        std::sort(sorted.begin(), sorted.end());
        sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
        for (const auto& h : sorted) {
            k.push_back('\x1f');
            k += h;
        }
    }
    return k;
}

bool CorsPreflightCache::lookup(std::string_view origin,
                                std::string_view url,
                                std::string_view method,
                                const std::vector<std::string>& req_headers,
                                bool credentials,
                                int64_t now_epoch) const {
    std::string k = make_key(origin, url, method, req_headers, credentials);
    auto it = _entries.find(k);
    if (it == _entries.end()) return false;
    if (now_epoch >= it->second) {
        _entries.erase(it);
        return false;
    }
    return true;
}

void CorsPreflightCache::store(std::string_view origin,
                               std::string_view url,
                               std::string_view method,
                               const std::vector<std::string>& req_headers,
                               bool credentials,
                               int64_t max_age_seconds,
                               int64_t now_epoch) {
    if (max_age_seconds <= 0) return;
    if (max_age_seconds > 86400) max_age_seconds = 86400;
    if (_entries.size() >= 512) {
        for (auto it = _entries.begin(); it != _entries.end(); ) {
            if (now_epoch >= it->second) it = _entries.erase(it);
            else ++it;
        }
        if (_entries.size() >= 512) _entries.clear();
    }
    std::string k = make_key(origin, url, method, req_headers, credentials);
    _entries[std::move(k)] = now_epoch + max_age_seconds;
}

void CorsPreflightCache::clear() {
    _entries.clear();
}

size_t CorsPreflightCache::size() const {
    return _entries.size();
}

} // namespace brwsr
