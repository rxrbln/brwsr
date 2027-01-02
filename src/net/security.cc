// W3C Subresource Integrity (SRI), Content-Security-Policy (CSP), and CORS enforcement
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "net/security.h"

#include "core/str.h"
#include "core/url.h"
#include "crypto/wipe.h"
#include "net/http.h"
#include "net/public_suffix.h"
#include "net/webcrypto.h"

#include <algorithm>
#include <atomic>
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

void DocumentCsp::append(std::string_view header) {
    auto all = policies ? std::make_shared<CspPolicy>(*policies) : std::make_shared<CspPolicy>();
    all->append(header);
    policies = std::move(all);
}

void DocumentCsp::upgrade(Url& url) const {
    if (!policies || !policies->upgrade_insecure_requests() || !url.valid || url.scheme != "http") return;
    url.scheme = "https";
    if (url.port == 80) url.port = 0;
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
                } else if (ascii_ieq(inner, "wasm-unsafe-eval")) {
                    ps.kind = ParsedSource::Kind::None;
                    dir.has_wasm_unsafe_eval = true;
                } else if (ascii_ieq(inner, "unsafe-hashes")) {
                    ps.kind = ParsedSource::Kind::None;
                    ps.value = "unsafe-hashes";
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
    if (!directives.empty()) _policies.push(std::move(directives));
}

CspPolicy::PolicyList::Link::~Link() {
    for (auto next = std::move(older); next && next.use_count() == 1;) {
        std::atomic_thread_fence(std::memory_order_acquire); // other threads had it, too
        auto after = std::move(next->older);
        next = std::move(after);
    }
}

bool CspPolicy::has_directive(std::string_view directive) const {
    const std::string ldir = ascii_lower(directive);
    return std::any_of(_policies.begin(), _policies.end(),
                       [&](const DirectiveMap& p) { return p.find(ldir) != p.end(); });
}

bool CspPolicy::allows_frame_ancestors(const Url& frame_url,
                                       const std::vector<std::string>& ancestor_origins) const {
    if (ancestor_origins.empty() || _policies.empty()) return true;

    auto scheme_default_port = [](std::string_view sch) -> uint16_t {
        if (ascii_ieq(sch, "http") || ascii_ieq(sch, "ws")) return 80;
        if (ascii_ieq(sch, "https") || ascii_ieq(sch, "wss")) return 443;
        return 0;
    };

    const uint16_t frame_def_port = frame_url.valid ? scheme_default_port(frame_url.scheme) : 0;
    const uint16_t frame_port = frame_url.valid ? (frame_url.port ? frame_url.port : frame_def_port) : 0;

    for (const auto& policy : _policies) {
        auto it = policy.find("frame-ancestors");
        if (it == policy.end()) continue; // frame-ancestors never falls back to default-src
        const ParsedDirective& dir = it->second;
        if (dir.sources.empty()) return false;

        for (const std::string& raw_anc : ancestor_origins) {
            const std::string_view anc = trim_view(raw_anc);
            if (anc.empty() || ascii_ieq(anc, "null")) return false;
            // Require an explicit scheme (never resolve relative to frame_url).
            if (anc.find(':') == std::string_view::npos) return false;
            const Url anc_url = Url::parse(anc);
            if (!anc_url.valid) return false;

            const std::string lanc_host = ascii_lower(anc_url.host);
            const uint16_t anc_def_port = scheme_default_port(anc_url.scheme);
            const uint16_t anc_port = anc_url.port ? anc_url.port : anc_def_port;

            bool matched = false;
            for (const auto& src : dir.sources) {
                switch (src.kind) {
                case ParsedSource::Kind::None:
                case ParsedSource::Kind::UnsafeInline:
                case ParsedSource::Kind::UnsafeEval:
                case ParsedSource::Kind::Nonce:
                case ParsedSource::Kind::Hash:
                    break;
                case ParsedSource::Kind::Self:
                    if (frame_url.valid && !frame_url.host.empty() && ascii_ieq(anc_url.host, frame_url.host)) {
                        const bool exact_scheme = ascii_ieq(anc_url.scheme, frame_url.scheme);
                        const bool upgrade_scheme = ascii_ieq(frame_url.scheme, "http") && ascii_ieq(anc_url.scheme, "https");
                        if (exact_scheme && anc_port == frame_port) {
                            matched = true;
                        } else if (upgrade_scheme &&
                                   (anc_port == frame_port ||
                                    (anc_def_port != 0 && anc_port == anc_def_port && frame_port == frame_def_port))) {
                            matched = true;
                        }
                    }
                    break;
                case ParsedSource::Kind::WildcardAll:
                    if (anc_url.scheme == "http" || anc_url.scheme == "https") matched = true;
                    break;
                case ParsedSource::Kind::Scheme:
                    if (csp_scheme_matches(src.scheme, anc_url.scheme)) matched = true;
                    break;
                case ParsedSource::Kind::Host: {
                    if (lanc_host.empty()) break;
                    if (!src.scheme.empty()) {
                        if (!csp_scheme_matches(src.scheme, anc_url.scheme)) break;
                    } else if (frame_url.valid && !frame_url.scheme.empty()) {
                        if (!csp_scheme_matches(frame_url.scheme, anc_url.scheme)) break;
                    }
                    if (!src.host_any) {
                        if (src.wildcard_sub) {
                            if (lanc_host.size() <= src.host.size() + 1) break;
                            if (lanc_host[lanc_host.size() - src.host.size() - 1] != '.') break;
                            if (lanc_host.compare(lanc_host.size() - src.host.size(), src.host.size(), src.host) != 0) break;
                        } else {
                            if (lanc_host != src.host) break;
                        }
                    }
                    if (src.port > 0) {
                        if (anc_port != static_cast<uint16_t>(src.port)) break;
                    } else if (src.port < 0) {
                        if (anc_def_port != 0 && anc_port != anc_def_port) {
                            if (!frame_url.valid || anc_port != frame_port) break;
                        }
                    }
                    matched = true;
                    break;
                }
                }
                if (matched) break;
            }
            if (!matched) return false;
        }
    }
    return true;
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
                       bool parser_inserted,
                       bool redirected) const {
    return std::all_of(_policies.begin(), _policies.end(), [&](const DirectiveMap& p) {
        return policy_allows(p, directive, resource_url, page_origin, nonce_or_hash, parser_inserted, redirected);
    });
}

bool CspPolicy::allows_inline(std::string_view directive,
                              std::string_view page_origin,
                              std::string_view nonce,
                              std::string_view inline_content) const {
    if (_policies.empty()) return true;
    if (allows(directive, "", page_origin, nonce, true)) return true;

    // Check if any applicable policy has a hash source so we compute digests lazily only when needed.
    bool need_sha256 = false, need_sha384 = false, need_sha512 = false;
    for (const auto& p : _policies) {
        const ParsedDirective* dir = resolve_directive(p, directive);
        if (!dir || !dir->has_nonce_or_hash) continue;
        for (const auto& src : dir->sources) {
            if (src.kind != ParsedSource::Kind::Hash) continue;
            if (src.scheme == "sha256") need_sha256 = true;
            else if (src.scheme == "sha384") need_sha384 = true;
            else if (src.scheme == "sha512") need_sha512 = true;
        }
    }
    if (!need_sha256 && !need_sha384 && !need_sha512) return false;

    const auto* bytes = reinterpret_cast<const uint8_t*>(inline_content.data());
    const std::string h256 = need_sha256 ? compute_sri_hash("sha256", bytes, inline_content.size()) : std::string{};
    const std::string h384 = need_sha384 ? compute_sri_hash("sha384", bytes, inline_content.size()) : std::string{};
    const std::string h512 = need_sha512 ? compute_sri_hash("sha512", bytes, inline_content.size()) : std::string{};

    for (const auto& p : _policies) {
        bool ok = policy_allows(p, directive, "", page_origin, nonce, true);
        if (!ok && !h256.empty()) ok = policy_allows(p, directive, "", page_origin, h256, true);
        if (!ok && !h384.empty()) ok = policy_allows(p, directive, "", page_origin, h384, true);
        if (!ok && !h512.empty()) ok = policy_allows(p, directive, "", page_origin, h512, true);
        if (!ok) return false;
    }
    return true;
}

bool CspPolicy::policy_allows(const DirectiveMap& policy, std::string_view directive,
                              std::string_view resource_url, std::string_view page_origin,
                              std::string_view nonce_or_hash, bool parser_inserted, bool redirected) {
    const ParsedDirective* dir = resolve_directive(policy, directive);
    if (!dir) return true; // No applicable directive => allowed
    const bool is_attr_dir = ascii_ieq(directive, "script-src-attr") || ascii_ieq(directive, "style-src-attr");
    const bool strict_dynamic = dir->has_strict_dynamic && !is_attr_dir &&
                                (ascii_istarts_with(directive, "script-src") || ascii_ieq(directive, "worker-src"));
    if (dir->sources.empty()) return false;

    bool has_unsafe_hashes = false;
    if (is_attr_dir) {
        for (const auto& src : dir->sources) {
            if (src.kind == ParsedSource::Kind::None && src.value == "unsafe-hashes") {
                has_unsafe_hashes = true;
                break;
            }
        }
    }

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
                if (is_attr_dir) continue; // CSP3 §6.6.1.2: nonces do not apply to *-attr
                if (!src.value.empty() && src.value.size() == supplied_nonce.size() &&
                    crypto::equal(src.value.data(), supplied_nonce.data(), src.value.size())) {
                    return true;
                }
            } else if (src.kind == ParsedSource::Kind::Hash) {
                if (is_attr_dir && !has_unsafe_hashes) continue; // CSP3 §6.6.1.2: hashes require 'unsafe-hashes' for *-attr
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
    if (ascii_ieq(rurl, "'wasm-unsafe-eval'")) return dir->has_unsafe_eval || dir->has_wasm_unsafe_eval;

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

    // CSP3 §6.7.2.1: non-network local schemes (blob:, filesystem:, mediastream:) never match
    // 'self', '*', or host sources — ONLY an explicit matching scheme source (e.g. "blob:").
    // Handle before Url::resolve() so Url::resolve() cannot misinterpret them as relative paths.
    if (ascii_istarts_with(rurl, "blob:") || ascii_istarts_with(rurl, "filesystem:") ||
        ascii_istarts_with(rurl, "mediastream:")) {
        const std::string rscheme = ascii_lower(rurl.substr(0, rurl.find(':')));
        for (const auto& src : dir->sources) {
            if (src.kind == ParsedSource::Kind::Scheme && csp_scheme_matches(src.scheme, rscheme)) {
                return true;
            }
        }
        return false;
    }

    Url page_url = Url::parse(page_origin);
    Url res_url = page_url.valid ? Url::resolve(page_url, rurl) : Url::parse(rurl);
    if (!res_url.valid) return false;

    auto scheme_default_port = [](std::string_view sch) -> uint16_t {
        if (ascii_ieq(sch, "http") || ascii_ieq(sch, "ws")) return 80;
        if (ascii_ieq(sch, "https") || ascii_ieq(sch, "wss")) return 443;
        return 0;
    };

    const std::string lres_host = ascii_lower(res_url.host);
    const uint16_t res_def_port = scheme_default_port(res_url.scheme);
    const uint16_t page_def_port = page_url.valid ? scheme_default_port(page_url.scheme) : 0;
    const uint16_t res_port = res_url.port ? res_url.port : res_def_port;
    const uint16_t page_port = page_url.valid ? (page_url.port ? page_url.port : page_def_port) : 0;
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
            if (page_url.valid && !page_url.host.empty() && ascii_ieq(res_url.host, page_url.host)) {
                // CSP3 §6.7.2.3: 'self' matches exact scheme+port, plus secure/WebSocket upgrades
                // (http -> https/ws/wss, https -> wss, ws -> wss) on matching or default ports.
                const bool exact_scheme = ascii_ieq(res_url.scheme, page_url.scheme);
                const bool self_upgrade =
                    (ascii_ieq(page_url.scheme, "https") && ascii_ieq(res_url.scheme, "wss")) ||
                    (ascii_ieq(page_url.scheme, "http") &&
                     (ascii_ieq(res_url.scheme, "https") || ascii_ieq(res_url.scheme, "ws") || ascii_ieq(res_url.scheme, "wss"))) ||
                    (ascii_ieq(page_url.scheme, "ws") && ascii_ieq(res_url.scheme, "wss"));
                if (exact_scheme && res_port == page_port) {
                    return true;
                }
                if (self_upgrade &&
                    (res_port == page_port || (res_def_port != 0 && res_port == res_def_port && page_port == page_def_port))) {
                    return true;
                }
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
            if (!src.path.empty() && !redirected) {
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
// Fetch Standard Forbidden Headers & Private Network Access (PNA / SSRF)
// ---------------------------------------------------------------------------

namespace {

bool parse_ipv4_octets(std::string_view s, uint8_t out[4]) {
    if (s.empty() || s.size() > 15) return false;
    size_t pos = 0;
    for (int part = 0; part < 4; ++part) {
        if (pos >= s.size()) return false;
        size_t dot = (part < 3) ? s.find('.', pos) : s.size();
        if (part < 3 && dot == std::string_view::npos) return false;
        std::string_view seg = s.substr(pos, dot - pos);
        if (seg.empty() || seg.size() > 3) return false;
        if (seg.size() > 1 && seg[0] == '0') return false;
        uint32_t v = 0;
        for (char c : seg) {
            if (c < '0' || c > '9') return false;
            v = v * 10u + static_cast<uint32_t>(c - '0');
        }
        if (v > 255u) return false;
        out[part] = static_cast<uint8_t>(v);
        pos = (part < 3) ? (dot + 1) : s.size();
    }
    return pos == s.size();
}

IpAddressSpace classify_ipv4_octets(const uint8_t ip[4]) {
    const uint8_t a = ip[0], b = ip[1];
    if (a == 127u || (a == 0u && b == 0u && ip[2] == 0u && ip[3] == 0u)) return IpAddressSpace::Local;
    if (a == 0u) return IpAddressSpace::Local; // 0.0.0.0/8 "this network"
    if (a == 10u) return IpAddressSpace::Private; // 10.0.0.0/8
    if (a == 172u && (b >= 16u && b <= 31u)) return IpAddressSpace::Private; // 172.16.0.0/12
    if (a == 192u && b == 168u) return IpAddressSpace::Private; // 192.168.0.0/16
    if (a == 169u && b == 254u) return IpAddressSpace::Private; // 169.254.0.0/16 link-local / metadata
    if (a == 100u && (b >= 64u && b <= 127u)) return IpAddressSpace::Private; // 100.64.0.0/10 CGNAT
    return IpAddressSpace::Public;
}

bool parse_ipv6_bytes(std::string_view s, uint8_t out[16]) {
    // Strip optional zone ID (e.g. fe80::1%eth0)
    size_t pct = s.find('%');
    if (pct != std::string_view::npos) s = s.substr(0, pct);
    if (s.empty() || s.size() > 45) return false;
    std::memset(out, 0, 16);

    uint16_t head[8]{};
    uint16_t tail[8]{};
    size_t head_n = 0, tail_n = 0;
    bool seen_dc = false;

    size_t pos = 0;
    if (s.size() >= 2 && s[0] == ':' && s[1] == ':') {
        seen_dc = true;
        pos = 2;
        if (pos == s.size()) return true; // "::"
    }

    while (pos < s.size()) {
        // Check for embedded IPv4 suffix (e.g. ::ffff:127.0.0.1)
        std::string_view rem = s.substr(pos);
        if (rem.find(':') == std::string_view::npos && rem.find('.') != std::string_view::npos) {
            uint8_t v4[4]{};
            if (!parse_ipv4_octets(rem, v4)) return false;
            const uint16_t hi = static_cast<uint16_t>((static_cast<uint16_t>(v4[0]) << 8) | v4[1]);
            const uint16_t lo = static_cast<uint16_t>((static_cast<uint16_t>(v4[2]) << 8) | v4[3]);
            if (seen_dc) {
                if (tail_n + 2 > 8) return false;
                tail[tail_n++] = hi;
                tail[tail_n++] = lo;
            } else {
                if (head_n + 2 > 8) return false;
                head[head_n++] = hi;
                head[head_n++] = lo;
            }
            pos = s.size();
            break;
        }

        size_t colon = s.find(':', pos);
        std::string_view grp = (colon == std::string_view::npos) ? s.substr(pos) : s.substr(pos, colon - pos);
        if (grp.empty() || grp.size() > 4) return false;
        uint16_t val = 0;
        for (char c : grp) {
            int hv = -1;
            if (c >= '0' && c <= '9') hv = c - '0';
            else if (c >= 'a' && c <= 'f') hv = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') hv = c - 'A' + 10;
            if (hv < 0) return false;
            val = static_cast<uint16_t>((val << 4) | static_cast<uint16_t>(hv));
        }
        if (seen_dc) {
            if (tail_n >= 8) return false;
            tail[tail_n++] = val;
        } else {
            if (head_n >= 8) return false;
            head[head_n++] = val;
        }

        if (colon == std::string_view::npos) {
            pos = s.size();
            break;
        }
        if (colon + 1 < s.size() && s[colon + 1] == ':') {
            if (seen_dc) return false; // only one "::" allowed
            seen_dc = true;
            pos = colon + 2;
        } else {
            pos = colon + 1;
            if (pos == s.size()) return false; // trailing single ':'
        }
    }

    if (seen_dc) {
        if (head_n + tail_n >= 8) return false;
    } else {
        if (head_n != 8) return false;
    }

    uint16_t words[8]{};
    for (size_t i = 0; i < head_n; ++i) words[i] = head[i];
    for (size_t i = 0; i < tail_n; ++i) words[8 - tail_n + i] = tail[i];
    for (size_t i = 0; i < 8; ++i) {
        out[i * 2] = static_cast<uint8_t>(words[i] >> 8);
        out[i * 2 + 1] = static_cast<uint8_t>(words[i] & 0xFFu);
    }
    return true;
}

} // namespace

IpAddressSpace classify_host_address_space(std::string_view host) {
    std::string_view h = trim_view(host);
    if (h.size() >= 2 && h.front() == '[' && h.back() == ']') {
        h = h.substr(1, h.size() - 2);
    }
    while (!h.empty() && h.back() == '.') h.remove_suffix(1);
    if (h.empty()) return IpAddressSpace::Public;

    std::string lh = ascii_lower(h);
    if (lh == "localhost" || (lh.size() > 10 && lh.ends_with(".localhost"))) {
        return IpAddressSpace::Local;
    }
    // Check IPv4 dotted-decimal literal
    uint8_t v4[4]{};
    if (parse_ipv4_octets(lh, v4)) {
        return classify_ipv4_octets(v4);
    }
    // Check IPv6 literal (including IPv4-mapped ::ffff:a.b.c.d / ::ffff:7f00:1)
    uint8_t v6[16]{};
    if (lh.find(':') != std::string::npos && parse_ipv6_bytes(lh, v6)) {
        bool all_zero_15 = true;
        for (int i = 0; i < 15; ++i) if (v6[i] != 0) { all_zero_15 = false; break; }
        if (all_zero_15 && (v6[15] == 0u || v6[15] == 1u)) return IpAddressSpace::Local; // :: or ::1
        // IPv4-mapped IPv6 ::ffff:0:0/96
        bool is_v4_mapped = true;
        for (int i = 0; i < 10; ++i) if (v6[i] != 0) { is_v4_mapped = false; break; }
        if (is_v4_mapped && v6[10] == 0xFFu && v6[11] == 0xFFu) {
            return classify_ipv4_octets(v6 + 12);
        }
        // RFC 4193 Unique Local Address fc00::/7
        if ((v6[0] & 0xFEu) == 0xFCu) return IpAddressSpace::Private;
        // RFC 4291 Link-Local fe80::/10
        if (v6[0] == 0xFEu && (v6[1] & 0xC0u) == 0x80u) return IpAddressSpace::Private;
        return IpAddressSpace::Public;
    }
    // Reject obscure decimal/octal/hex integer IPv4 literals (e.g. http://2130706433/ or http://0x7f000001/)
    if (lh.find('.') == std::string::npos) {
        uint64_t num = 0;
        bool is_int_ip = false;
        if (lh.size() > 2 && lh[0] == '0' && lh[1] == 'x') {
            is_int_ip = true;
            for (size_t i = 2; i < lh.size(); ++i) {
                char c = lh[i];
                int hv = (c >= '0' && c <= '9') ? (c - '0') : ((c >= 'a' && c <= 'f') ? (c - 'a' + 10) : -1);
                if (hv < 0 || num > 0xFFFFFFFFULL) { is_int_ip = false; break; }
                num = (num << 4) | static_cast<uint64_t>(hv);
            }
        } else if (!lh.empty() && lh[0] >= '0' && lh[0] <= '9') {
            is_int_ip = true;
            for (char c : lh) {
                if (c < '0' || c > '9' || num > 0xFFFFFFFFULL) { is_int_ip = false; break; }
                num = num * 10u + static_cast<uint64_t>(c - '0');
            }
        }
        if (is_int_ip && num <= 0xFFFFFFFFULL) {
            uint8_t ip[4] = {
                static_cast<uint8_t>((num >> 24) & 0xFFu),
                static_cast<uint8_t>((num >> 16) & 0xFFu),
                static_cast<uint8_t>((num >> 8) & 0xFFu),
                static_cast<uint8_t>(num & 0xFFu),
            };
            return classify_ipv4_octets(ip);
        }
    }
    return IpAddressSpace::Public;
}

bool is_pna_allowed(const Url& initiator, const Url& target) {
    if (!target.valid) return false;
    const bool target_net = (target.scheme == "http" || target.scheme == "https" ||
                             target.scheme == "ws"   || target.scheme == "wss");
    if (!target_net) return true;
    const bool init_net = (initiator.scheme == "http" || initiator.scheme == "https" ||
                           initiator.scheme == "ws"   || initiator.scheme == "wss");
    if (!init_net) return true;

    const IpAddressSpace init_space = classify_host_address_space(initiator.host);
    const IpAddressSpace tgt_space  = classify_host_address_space(target.host);
    if (init_space == IpAddressSpace::Public && tgt_space != IpAddressSpace::Public) return false;
    if (init_space == IpAddressSpace::Private && tgt_space == IpAddressSpace::Local) return false;
    return true;
}

// ---------------------------------------------------------------------------
// Fetch Standard CORS Evaluation Helpers
// ---------------------------------------------------------------------------

bool cors_is_simple_method(std::string_view method) {
    return ascii_ieq(method, "GET") || ascii_ieq(method, "HEAD") || ascii_ieq(method, "POST");
}

bool cors_is_simple_header(std::string_view name, std::string_view value) {
    const std::string lname = ascii_lower(trim_view(name));
    value = trim_view(value);
    if (value.size() > 128) return false;
    auto unsafe = [](char c) { // CORS-unsafe request-header byte
        const unsigned char u = static_cast<unsigned char>(c);
        return (u < 0x20 && c != '\t') || u == 0x7F || std::string_view("\"():<>?@[\\]{}").find(c) != std::string_view::npos;
    };
    if (lname == "accept") return std::none_of(value.begin(), value.end(), unsafe);
    if (lname == "accept-language" || lname == "content-language") {
        return std::all_of(value.begin(), value.end(), [](char c) {
            return is_ascii_digit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                   std::string_view(" *,-.;=").find(c) != std::string_view::npos;
        });
    }
    if (lname == "content-type") {
        const std::string_view mime = trim_view(value.substr(0, value.find(';')));
        return std::none_of(value.begin(), value.end(), unsafe) &&
               (ascii_ieq(mime, "application/x-www-form-urlencoded") || ascii_ieq(mime, "multipart/form-data") ||
                ascii_ieq(mime, "text/plain"));
    }
    if (lname == "range") { // only "bytes=first-[last]"
        if (!ascii_istarts_with(value, "bytes=")) return false;
        const std::string_view spec = value.substr(6);
        const size_t dash = spec.find('-');
        const auto digits = [](std::string_view s) { return std::all_of(s.begin(), s.end(), is_ascii_digit); };
        return dash != std::string_view::npos && dash > 0 && digits(spec.substr(0, dash)) && digits(spec.substr(dash + 1));
    }
    return false;
}

std::vector<std::string> cors_unsafe_header_names(const std::vector<std::pair<std::string, std::string>>& headers) {
    std::vector<std::string> names, simple;
    size_t simple_bytes = 0;
    for (const auto& kv : headers) {
        const bool ok = cors_is_simple_header(kv.first, kv.second);
        if (ok) simple_bytes += kv.second.size();
        (ok ? simple : names).push_back(ascii_lower(trim_view(kv.first)));
    }
    if (simple_bytes > 1024) names.insert(names.end(), simple.begin(), simple.end());
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    return names;
}

bool is_forbidden_method(std::string_view method) {
    return ascii_ieq(method, "CONNECT") || ascii_ieq(method, "TRACE") || ascii_ieq(method, "TRACK");
}

bool is_fetch_forbidden_header(std::string_view name, std::string_view value) {
    static constexpr std::string_view kForbidden[] = {
        "accept-charset", "accept-encoding", "access-control-request-headers", "access-control-request-method",
        "access-control-request-private-network", "connection", "content-length", "cookie", "cookie2", "date", "dnt",
        "expect", "host", "keep-alive", "origin", "referer", "set-cookie", "te", "trailer", "transfer-encoding",
        "upgrade", "via"};
    const std::string lname = ascii_lower(trim_view(name));
    if (lname.empty()) return true;
    if (std::find(std::begin(kForbidden), std::end(kForbidden), lname) != std::end(kForbidden)) return true;
    if (ascii_istarts_with(lname, "proxy-") || ascii_istarts_with(lname, "sec-")) return true;
    if (lname == "x-http-method" || lname == "x-http-method-override" || lname == "x-method-override") {
        while (!value.empty()) {
            const size_t comma = value.find(',');
            if (is_forbidden_method(trim_view(value.substr(0, comma)))) return true;
            value = comma == std::string_view::npos ? std::string_view{} : value.substr(comma + 1);
        }
    }
    return false;
}

void cors_filter_headers(std::unordered_map<std::string, std::string>& headers, bool credentials) {
    static constexpr std::string_view kSafe[] = {"cache-control", "content-language", "content-length", "content-type",
                                                 "expires", "last-modified", "pragma"};
    auto it = headers.find("access-control-expose-headers");
    const std::string exposed = it != headers.end() ? it->second : std::string();
    for (it = headers.begin(); it != headers.end();) {
        const bool keep = std::find(std::begin(kSafe), std::end(kSafe), it->first) != std::end(kSafe) ||
                          header_list_contains(exposed, it->first, true, !credentials);
        if (keep) ++it;
        else it = headers.erase(it);
    }
}

bool cors_is_simple_request(std::string_view method,
                            const std::vector<std::pair<std::string, std::string>>& headers) {
    return cors_is_simple_method(method) && cors_unsafe_header_names(headers).empty();
}

bool cors_check_response(const HttpResponse& res, std::string_view origin, bool credentials) {
    return res.error.empty() && res.status > 0 && cors_check_headers(res.headers, origin, credentials);
}

bool cors_check_headers(const std::unordered_map<std::string, std::string>& headers, std::string_view origin,
                        bool credentials) {
    auto it = headers.find("access-control-allow-origin");
    if (it == headers.end()) return false;
    std::string_view acao = trim_view(it->second);
    if (acao.empty()) return false;

    if (credentials) {
        // Fetch §4.9: wildcard '*' is forbidden when credentials mode is 'include'
        if (acao == "*") return false;
        if (acao != trim_view(origin)) return false;
        auto cit = headers.find("access-control-allow-credentials");
        if (cit == headers.end() || trim_view(cit->second) != "true") return false;
        return true;
    }
    return acao == "*" || acao == trim_view(origin);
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
            // Fetch §4.9 step 7: '*' in Access-Control-Allow-Headers never covers Authorization.
            const bool allow_wild = !credentials && !ascii_ieq(trim_view(h), "authorization");
            if (!header_list_contains(hit->second, h, true, allow_wild)) return false;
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

// ---------------------------------------------------------------------------
// Internal helpers for HTTP security headers
// ---------------------------------------------------------------------------

namespace {

const std::string* find_header_ci(const std::unordered_map<std::string, std::string>& headers,
                                  std::string_view lower_name) {
    auto it = headers.find(std::string(lower_name));
    if (it != headers.end()) return &it->second;
    for (const auto& kv : headers) {
        if (ascii_ieq(kv.first, lower_name)) return &kv.second;
    }
    return nullptr;
}

bool is_rfc7230_tchar(char c) {
    const unsigned char u = static_cast<unsigned char>(c);
    if (u <= 0x20 || u >= 0x7F) return false;
    switch (c) {
    case '(': case ')': case '<': case '>': case '@': case ',': case ';':
    case ':': case '\\': case '"': case '/': case '[': case ']': case '?':
    case '=': case '{': case '}':
        return false;
    default:
        return true;
    }
}

bool is_rfc7230_token(std::string_view s) {
    if (s.empty()) return false;
    for (char c : s) {
        if (!is_rfc7230_tchar(c)) return false;
    }
    return true;
}

bool parse_i64_strict(std::string_view s, int64_t& out) {
    if (s.empty()) return false;
    int64_t acc = 0;
    for (char c : s) {
        if (!is_ascii_digit(c)) return false;
        const int64_t d = static_cast<int64_t>(c - '0');
        if (acc > (INT64_MAX - d) / 10) return false;
        acc = acc * 10 + d;
    }
    out = acc;
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// RFC 6797 HTTP Strict Transport Security (HSTS)
// ---------------------------------------------------------------------------

bool parse_hsts_header(std::string_view header, HstsDirective& out) {
    out = {};
    bool seen_max_age = false;
    bool seen_inc_sub = false;
    constexpr int64_t kMaxHstsAgeSec = 3153600000LL; // 100 years; prevents epoch overflow

    size_t pos = 0;
    while (pos < header.size()) {
        // Split by ';' outside quoted-strings
        size_t semi = pos;
        bool in_quote = false;
        bool escape = false;
        while (semi < header.size()) {
            const char c = header[semi];
            if (escape) {
                escape = false;
            } else if (in_quote) {
                if (c == '\\') escape = true;
                else if (c == '"') in_quote = false;
            } else {
                if (c == '"') in_quote = true;
                else if (c == ';') break;
            }
            ++semi;
        }
        if (in_quote) {
            out = {};
            return false;
        }
        std::string_view seg = trim_view(header.substr(pos, semi - pos));
        pos = (semi < header.size()) ? (semi + 1) : header.size();
        if (seg.empty()) continue;

        const size_t eq = seg.find('=');
        const std::string_view name = trim_view(eq == std::string_view::npos ? seg : seg.substr(0, eq));
        if (!is_rfc7230_token(name)) {
            out = {};
            return false;
        }

        const bool has_val = (eq != std::string_view::npos);
        std::string unquoted;
        if (has_val) {
            std::string_view raw_val = trim_view(seg.substr(eq + 1));
            if (raw_val.empty()) {
                out = {};
                return false;
            }
            if (raw_val.front() == '"') {
                if (raw_val.size() < 2 || raw_val.back() != '"') {
                    out = {};
                    return false;
                }
                for (size_t i = 1; i + 1 < raw_val.size(); ++i) {
                    char c = raw_val[i];
                    if (c == '\\') {
                        if (i + 2 >= raw_val.size()) { out = {}; return false; }
                        unquoted.push_back(raw_val[++i]);
                    } else if (c == '"') {
                        out = {};
                        return false;
                    } else {
                        unquoted.push_back(c);
                    }
                }
            } else {
                if (!is_rfc7230_token(raw_val)) {
                    out = {};
                    return false;
                }
                unquoted.assign(raw_val.data(), raw_val.size());
            }
        }

        if (ascii_ieq(name, "max-age")) {
            if (seen_max_age || !has_val || unquoted.empty()) {
                out = {};
                return false;
            }
            int64_t acc = 0;
            for (char c : unquoted) {
                if (!is_ascii_digit(c)) {
                    out = {};
                    return false;
                }
                const int64_t d = static_cast<int64_t>(c - '0');
                if (acc > (kMaxHstsAgeSec - d) / 10) acc = kMaxHstsAgeSec;
                else acc = acc * 10 + d;
            }
            out.max_age = acc;
            seen_max_age = true;
        } else if (ascii_ieq(name, "includesubdomains")) {
            if (seen_inc_sub || has_val) {
                out = {};
                return false;
            }
            out.include_subdomains = true;
            seen_inc_sub = true;
        }
    }

    if (!seen_max_age) {
        out = {};
        return false;
    }
    out.valid = true;
    return true;
}

std::string HstsStore::normalize_host(std::string_view host) {
    std::string_view h = trim_view(host);
    if (h.size() >= 2 && h.front() == '[' && h.back() == ']') {
        h = h.substr(1, h.size() - 2);
    }
    while (!h.empty() && h.back() == '.') h.remove_suffix(1);
    return ascii_lower(h);
}

bool HstsStore::process_header(const Url& url, std::string_view header, int64_t now_epoch) {
    if (!url.valid || !ascii_ieq(url.scheme, "https")) return false;
    const std::string host = normalize_host(url.host);
    if (host.empty() || host_is_ip_literal(host)) return false;

    HstsDirective d;
    if (!parse_hsts_header(header, d)) return false;
    if (d.max_age == 0) {
        _entries.erase(host);
        return true;
    }
    if (_entries.size() >= 4096 && _entries.find(host) == _entries.end()) {
        for (auto it = _entries.begin(); it != _entries.end();) {
            if (it->second.expires_epoch <= now_epoch) it = _entries.erase(it);
            else ++it;
        }
        if (_entries.size() >= 4096) _entries.erase(_entries.begin());
    }
    const int64_t exp = (now_epoch > INT64_MAX - d.max_age) ? INT64_MAX : (now_epoch + d.max_age);
    _entries[host] = HstsEntry{exp, d.include_subdomains};
    return true;
}

bool HstsStore::should_upgrade(std::string_view host, int64_t now_epoch) const {
    const std::string h = normalize_host(host);
    if (h.empty() || host_is_ip_literal(h)) return false;

    if (auto it = _entries.find(h); it != _entries.end()) {
        if (it->second.expires_epoch > now_epoch) return true;
        _entries.erase(it);
    }
    size_t dot = h.find('.');
    while (dot != std::string::npos) {
        const std::string parent = h.substr(dot + 1);
        if (auto it = _entries.find(parent); it != _entries.end()) {
            if (it->second.expires_epoch > now_epoch) {
                if (it->second.include_subdomains) return true;
            } else {
                _entries.erase(it);
            }
        }
        dot = h.find('.', dot + 1);
    }
    return false;
}

bool HstsStore::upgrade_url(Url& url, int64_t now_epoch) const {
    if (!url.valid || !ascii_ieq(url.scheme, "http")) return false;
    if (!should_upgrade(url.host, now_epoch)) return false;
    url.scheme = "https";
    if (url.port == 80) url.port = 0;
    return true;
}

void HstsStore::remove(std::string_view host) {
    const std::string h = normalize_host(host);
    if (!h.empty()) _entries.erase(h);
}

void HstsStore::clear() {
    _entries.clear();
}

size_t HstsStore::size() const {
    return _entries.size();
}

std::string HstsStore::serialize(int64_t now_epoch) const {
    std::vector<std::string> hosts;
    hosts.reserve(_entries.size());
    for (const auto& kv : _entries) {
        if (now_epoch > 0 && kv.second.expires_epoch <= now_epoch) continue;
        hosts.push_back(kv.first);
    }
    std::sort(hosts.begin(), hosts.end());
    std::string out;
    out.reserve(hosts.size() * 40);
    for (const auto& h : hosts) {
        const auto& e = _entries.at(h);
        out += h;
        out.push_back('\t');
        out += std::to_string(e.expires_epoch);
        out.push_back('\t');
        out.push_back(e.include_subdomains ? '1' : '0');
        out.push_back('\n');
    }
    return out;
}

size_t HstsStore::deserialize(std::string_view data, int64_t now_epoch) {
    size_t loaded = 0;
    size_t pos = 0;
    while (pos < data.size()) {
        size_t nl = data.find('\n', pos);
        if (nl == std::string_view::npos) nl = data.size();
        std::string_view line = data.substr(pos, nl - pos);
        pos = nl + 1;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty() || line[0] == '#') continue;

        const size_t t1 = line.find('\t');
        if (t1 == std::string_view::npos) continue;
        const size_t t2 = line.find('\t', t1 + 1);
        if (t2 == std::string_view::npos) continue;
        if (line.find('\t', t2 + 1) != std::string_view::npos) continue;

        const std::string host = normalize_host(line.substr(0, t1));
        if (host.empty() || host_is_ip_literal(host)) continue;
        int64_t exp = 0;
        if (!parse_i64_strict(line.substr(t1 + 1, t2 - t1 - 1), exp) || exp <= 0) continue;
        if (now_epoch > 0 && exp <= now_epoch) continue;
        const std::string_view sub_s = line.substr(t2 + 1);
        if (sub_s != "0" && sub_s != "1") continue;

        if (_entries.size() >= 4096 && _entries.find(host) == _entries.end()) break;
        _entries[host] = HstsEntry{exp, sub_s == "1"};
        ++loaded;
    }
    return loaded;
}

// ---------------------------------------------------------------------------
// X-Frame-Options & CSP frame-ancestors
// ---------------------------------------------------------------------------

XFrameOptions parse_x_frame_options(std::string_view header) {
    bool has_deny = false;
    bool has_sameorigin = false;
    size_t pos = 0;
    while (pos <= header.size()) {
        size_t comma = header.find(',', pos);
        if (comma == std::string_view::npos) comma = header.size();
        std::string_view tok = trim_view(header.substr(pos, comma - pos));
        if (ascii_ieq(tok, "deny")) has_deny = true;
        else if (ascii_ieq(tok, "sameorigin")) has_sameorigin = true;
        if (comma == header.size()) break;
        pos = comma + 1;
    }
    if (has_deny) return XFrameOptions::Deny;
    if (has_sameorigin) return XFrameOptions::SameOrigin;
    return XFrameOptions::None;
}

bool is_framing_allowed(const std::unordered_map<std::string, std::string>& response_headers,
                        const Url& frame_url,
                        const std::vector<std::string>& ancestor_origins) {
    if (ancestor_origins.empty()) return true;

    // CSP3 §7.7.1: frame-ancestors obsoletes X-Frame-Options when present.
    if (const std::string* csp_hdr = find_header_ci(response_headers, "content-security-policy")) {
        const CspPolicy csp = CspPolicy::parse(*csp_hdr);
        if (csp.has_directive("frame-ancestors")) {
            return csp.allows_frame_ancestors(frame_url, ancestor_origins);
        }
    }

    if (const std::string* xfo_hdr = find_header_ci(response_headers, "x-frame-options")) {
        const XFrameOptions xfo = parse_x_frame_options(*xfo_hdr);
        if (xfo == XFrameOptions::Deny) return false;
        if (xfo == XFrameOptions::SameOrigin) {
            if (!frame_url.valid) return false;
            const std::string expected = frame_url.origin();
            if (expected == "null") return false;
            for (const std::string& raw_anc : ancestor_origins) {
                const std::string_view anc = trim_view(raw_anc);
                if (anc.empty() || ascii_ieq(anc, "null") || anc.find(':') == std::string_view::npos) return false;
                const Url anc_url = Url::parse(anc);
                if (!anc_url.valid || anc_url.origin() != expected) return false;
            }
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// X-Content-Type-Options: nosniff & Fetch MIME Validation
// ---------------------------------------------------------------------------

bool has_nosniff(const std::unordered_map<std::string, std::string>& headers) {
    const std::string* val = find_header_ci(headers, "x-content-type-options");
    if (!val) return false;
    return header_list_contains(*val, "nosniff", true, false);
}

std::string extract_mime_essence(std::string_view content_type) {
    const size_t semi = content_type.find(';');
    std::string_view essence = trim_view(semi == std::string_view::npos ? content_type : content_type.substr(0, semi));
    const size_t slash = essence.find('/');
    if (slash == std::string_view::npos || slash == 0 || slash + 1 >= essence.size()) return {};
    if (essence.find('/', slash + 1) != std::string_view::npos) return {};
    const std::string_view type = essence.substr(0, slash);
    const std::string_view subtype = essence.substr(slash + 1);
    if (!is_rfc7230_token(type) || !is_rfc7230_token(subtype)) return {};
    return ascii_lower(essence);
}

bool is_valid_script_mime(std::string_view content_type) {
    // WHATWG MIME Sniffing Standard §4.6: exact JavaScript MIME type essence list.
    static constexpr std::string_view kJsMimes[] = {
        "application/ecmascript",
        "application/javascript",
        "application/x-ecmascript",
        "application/x-javascript",
        "text/ecmascript",
        "text/javascript",
        "text/javascript1.0",
        "text/javascript1.1",
        "text/javascript1.2",
        "text/javascript1.3",
        "text/javascript1.4",
        "text/javascript1.5",
        "text/jscript",
        "text/livescript",
        "text/x-ecmascript",
        "text/x-javascript",
    };
    const std::string essence = extract_mime_essence(content_type);
    if (essence.empty()) return false;
    return std::find(std::begin(kJsMimes), std::end(kJsMimes), essence) != std::end(kJsMimes);
}

bool is_valid_style_mime(std::string_view content_type) {
    return extract_mime_essence(content_type) == "text/css";
}

bool is_valid_image_mime(std::string_view content_type) {
    const std::string essence = extract_mime_essence(content_type);
    return essence.size() > 6 && essence.compare(0, 6, "image/") == 0;
}

bool is_nosniff_blocked(const std::unordered_map<std::string, std::string>& response_headers,
                        RequestDestination destination) {
    if (destination != RequestDestination::Script &&
        destination != RequestDestination::Worker &&
        destination != RequestDestination::Style) {
        return false;
    }
    if (!has_nosniff(response_headers)) return false;
    const std::string* ct = find_header_ci(response_headers, "content-type");
    const std::string_view ct_val = ct ? std::string_view(*ct) : std::string_view{};
    if (destination == RequestDestination::Script || destination == RequestDestination::Worker) {
        return !is_valid_script_mime(ct_val);
    }
    return !is_valid_style_mime(ct_val);
}

// ---------------------------------------------------------------------------
// W3C Referrer Policy
// ---------------------------------------------------------------------------

bool parse_referrer_policy(std::string_view header, ReferrerPolicy& out) {
    out = ReferrerPolicy::StrictOriginWhenCrossOrigin;
    bool found = false;
    size_t pos = 0;
    while (pos <= header.size()) {
        size_t comma = header.find(',', pos);
        if (comma == std::string_view::npos) comma = header.size();
        const std::string_view tok = trim_view(header.substr(pos, comma - pos));
        if (ascii_ieq(tok, "no-referrer")) {
            out = ReferrerPolicy::NoReferrer; found = true;
        } else if (ascii_ieq(tok, "no-referrer-when-downgrade")) {
            out = ReferrerPolicy::NoReferrerWhenDowngrade; found = true;
        } else if (ascii_ieq(tok, "origin")) {
            out = ReferrerPolicy::Origin; found = true;
        } else if (ascii_ieq(tok, "origin-when-cross-origin")) {
            out = ReferrerPolicy::OriginWhenCrossOrigin; found = true;
        } else if (ascii_ieq(tok, "same-origin")) {
            out = ReferrerPolicy::SameOrigin; found = true;
        } else if (ascii_ieq(tok, "strict-origin")) {
            out = ReferrerPolicy::StrictOrigin; found = true;
        } else if (ascii_ieq(tok, "strict-origin-when-cross-origin")) {
            out = ReferrerPolicy::StrictOriginWhenCrossOrigin; found = true;
        } else if (ascii_ieq(tok, "unsafe-url")) {
            out = ReferrerPolicy::UnsafeUrl; found = true;
        }
        if (comma == header.size()) break;
        pos = comma + 1;
    }
    return found;
}

ReferrerPolicy parse_referrer_policy(std::string_view header) {
    ReferrerPolicy pol = ReferrerPolicy::StrictOriginWhenCrossOrigin;
    parse_referrer_policy(header, pol);
    return pol;
}

// `target` is null for an address without a server: another origin, but no less secure
static std::string trim_referrer(std::string_view referrer_url, const Url* target, ReferrerPolicy policy) {
    if (policy == ReferrerPolicy::NoReferrer) return {};
    Url ref = Url::parse(referrer_url);
    if (!ref.valid || (ref.scheme != "http" && ref.scheme != "https")) return {};

    // W3C Referrer Policy §8.4: strip fragment (userinfo is already stripped by Url::parse).
    ref.set_fragment({});
    const std::string origin_only = ref.origin() + "/";
    std::string full = ref.str();
    if (full.size() > 4096) full = origin_only;

    const bool same_origin = target && ref.origin() == target->origin();
    const bool is_downgrade = target && ref.scheme == "https" && target->scheme == "http";

    switch (policy) {
    case ReferrerPolicy::NoReferrer:
        return {};
    case ReferrerPolicy::NoReferrerWhenDowngrade:
        return is_downgrade ? std::string{} : full;
    case ReferrerPolicy::Origin:
        return origin_only;
    case ReferrerPolicy::OriginWhenCrossOrigin:
        return same_origin ? full : origin_only;
    case ReferrerPolicy::SameOrigin:
        return same_origin ? full : std::string{};
    case ReferrerPolicy::StrictOrigin:
        return is_downgrade ? std::string{} : origin_only;
    case ReferrerPolicy::StrictOriginWhenCrossOrigin:
        if (same_origin) return full;
        return is_downgrade ? std::string{} : origin_only;
    case ReferrerPolicy::UnsafeUrl:
        return full;
    }
    return {};
}

std::string local_document_referrer(std::string_view referrer_url, ReferrerPolicy policy) {
    return trim_referrer(referrer_url, nullptr, policy);
}

std::string compute_referer(std::string_view referrer_url, const Url& target_url, ReferrerPolicy policy) {
    if (!target_url.valid || (target_url.scheme != "http" && target_url.scheme != "https")) return {};
    return trim_referrer(referrer_url, &target_url, policy);
}

// ---------------------------------------------------------------------------
// WHATWG Fetch Bad-Port Blocking & Active Mixed Content Blocking
// ---------------------------------------------------------------------------

bool is_bad_port(uint16_t port, std::string_view scheme) {
    if (port == 0) return false;
    // WHATWG Fetch Standard §2.9: ftp on port 21 is permitted.
    if (port == 21 && ascii_ieq(scheme, "ftp")) return false;
    static constexpr uint16_t kBadPorts[] = {
        1, 7, 9, 11, 13, 15, 17, 19, 20, 21, 22, 23, 25, 37, 42, 43, 53, 69,
        77, 79, 87, 95, 101, 102, 103, 104, 109, 110, 111, 113, 115, 117, 119,
        123, 135, 137, 139, 143, 161, 179, 389, 427, 465, 512, 513, 514, 515,
        526, 530, 531, 532, 540, 548, 554, 556, 563, 587, 601, 636, 989, 990,
        993, 995, 1719, 1720, 1723, 2049, 3659, 4045, 4190, 5060, 5061, 6000,
        6566, 6665, 6666, 6667, 6668, 6669, 6697, 10080,
    };
    return std::binary_search(std::begin(kBadPorts), std::end(kBadPorts), port);
}

bool is_loopback_host(std::string_view host) {
    std::string_view h = trim_view(host);
    if (h.size() >= 2 && h.front() == '[' && h.back() == ']') {
        h = h.substr(1, h.size() - 2);
    }
    while (!h.empty() && h.back() == '.') h.remove_suffix(1);
    if (h.empty()) return false;

    const std::string lh = ascii_lower(h);
    if (lh == "localhost" || (lh.size() > 10 && lh.ends_with(".localhost"))) return true;

    uint8_t v4[4]{};
    if (parse_ipv4_octets(lh, v4)) {
        return v4[0] == 127u;
    }
    uint8_t v6[16]{};
    if (lh.find(':') != std::string::npos && parse_ipv6_bytes(lh, v6)) {
        bool all_zero_15 = true;
        for (int i = 0; i < 15; ++i) {
            if (v6[i] != 0) { all_zero_15 = false; break; }
        }
        if (all_zero_15 && v6[15] == 1u) return true; // ::1
        bool is_v4_mapped = true;
        for (int i = 0; i < 10; ++i) {
            if (v6[i] != 0) { is_v4_mapped = false; break; }
        }
        if (is_v4_mapped && v6[10] == 0xFFu && v6[11] == 0xFFu) {
            return v6[12] == 127u;
        }
    }
    return false;
}

bool is_trustworthy_url(const Url& u) {
    if (u.scheme == "http" || u.scheme == "ws") return is_loopback_host(u.host);
    return u.scheme == "https" || u.scheme == "wss" || u.scheme == "file" || u.scheme == "about" || u.scheme == "data";
}

bool is_mixed_content_blocked(const Url& initiator_url,
                              const Url& target_url,
                              RequestDestination destination) {
    if (!initiator_url.valid || !ascii_ieq(initiator_url.scheme, "https")) return false;
    if (!target_url.valid) return false;
    if (!ascii_ieq(target_url.scheme, "http") && !ascii_ieq(target_url.scheme, "ws")) return false;
    // W3C Secure Contexts: loopback addresses are potentially trustworthy.
    if (is_loopback_host(target_url.host)) return false;

    switch (destination) {
    case RequestDestination::Script:
    case RequestDestination::Style:
    case RequestDestination::Iframe:
    case RequestDestination::Worker:
    case RequestDestination::Font:
    case RequestDestination::Empty:
        return true;
    case RequestDestination::Document:
    case RequestDestination::Image:
    case RequestDestination::Audio:
    case RequestDestination::Video:
        return false;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Cross-Origin-Resource-Policy (CORP) & COOP / COEP Cross-Origin Isolation
// ---------------------------------------------------------------------------

CorpPolicy parse_corp_header(std::string_view header) {
    const std::string_view v = trim_view(header);
    if (v == "same-origin") return CorpPolicy::SameOrigin;
    if (v == "same-site") return CorpPolicy::SameSite;
    if (v == "cross-origin") return CorpPolicy::CrossOrigin;
    return CorpPolicy::None;
}

bool is_corp_allowed(const std::unordered_map<std::string, std::string>& response_headers,
                     std::string_view initiator_origin,
                     const Url& resource_url,
                     RequestMode mode) {
    if (initiator_origin.empty()) return true;
    // Fetch Standard §4.11 step 1: CORP applies to no-cors subresource requests.
    if (mode != RequestMode::NoCors) return true;

    const std::string* hdr = find_header_ci(response_headers, "cross-origin-resource-policy");
    if (!hdr) return true;
    const CorpPolicy corp = parse_corp_header(*hdr);
    if (corp == CorpPolicy::None || corp == CorpPolicy::CrossOrigin) return true;

    const std::string_view orig = trim_view(initiator_origin);
    if (orig == "null" || orig.find(':') == std::string_view::npos) return false;
    const Url init_url = Url::parse(orig);
    if (!init_url.valid || !resource_url.valid) return false;

    if (init_url.origin() == resource_url.origin()) return true;
    if (corp == CorpPolicy::SameOrigin) return false;

    // Fetch Standard §4.11 step 8: same-site check (https initiator may not load http same-site resource).
    if (ascii_ieq(init_url.scheme, "https") && !ascii_ieq(resource_url.scheme, "https")) return false;
    if (ascii_ieq(init_url.host, resource_url.host)) return true;
    const std::string site = registrable_domain(init_url.host);
    return !site.empty() && site == registrable_domain(resource_url.host);
}

CoopPolicy parse_coop_header(std::string_view header) {
    const size_t semi = header.find(';');
    const std::string_view tok = trim_view(semi == std::string_view::npos ? header : header.substr(0, semi));
    if (tok == "same-origin") return CoopPolicy::SameOrigin;
    if (tok == "same-origin-allow-popups") return CoopPolicy::SameOriginAllowPopups;
    return CoopPolicy::UnsafeNone;
}

CoepPolicy parse_coep_header(std::string_view header) {
    const size_t semi = header.find(';');
    const std::string_view tok = trim_view(semi == std::string_view::npos ? header : header.substr(0, semi));
    if (tok == "require-corp") return CoepPolicy::RequireCorp;
    if (tok == "credentialless") return CoepPolicy::Credentialless;
    return CoepPolicy::UnsafeNone;
}

bool is_cross_origin_isolated(CoopPolicy coop, CoepPolicy coep) {
    return coop == CoopPolicy::SameOrigin &&
           (coep == CoepPolicy::RequireCorp || coep == CoepPolicy::Credentialless);
}

bool is_cross_origin_isolated(const std::unordered_map<std::string, std::string>& response_headers) {
    const std::string* coop_hdr = find_header_ci(response_headers, "cross-origin-opener-policy");
    const std::string* coep_hdr = find_header_ci(response_headers, "cross-origin-embedder-policy");
    if (!coop_hdr || !coep_hdr) return false;
    return is_cross_origin_isolated(parse_coop_header(*coop_hdr), parse_coep_header(*coep_hdr));
}

} // namespace brwsr
