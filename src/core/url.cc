// WHATWG-compatible URL parser and relative resolver implementation
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "core/url.h"
#include "core/idna.h"
#include "core/str.h"

#include <utility>
#include <vector>

namespace brwsr {

namespace {

std::string normalize_path(std::string_view raw) {
    std::vector<std::string_view> segs;
    bool trailing_slash = !raw.empty() && raw.back() == '/';
    size_t i = 0, n = raw.size();
    while (i < n) {
        while (i < n && raw[i] == '/') ++i;
        size_t start = i;
        while (i < n && raw[i] != '/') ++i;
        if (i == start) break;
        std::string_view seg = raw.substr(start, i - start);
        if (seg == ".") continue;
        if (seg == "..") {
            if (!segs.empty()) segs.pop_back();
            continue;
        }
        segs.push_back(seg);
    }
    std::string out = "/";
    for (size_t k = 0; k < segs.size(); ++k) {
        if (k) out.push_back('/');
        out.append(segs[k]);
    }
    if (trailing_slash && out.size() > 1) out.push_back('/');
    return out;
}

uint16_t default_port(std::string_view scheme) {
    if (scheme == "http") return 80;
    if (scheme == "https") return 443;
    return 0;
}

} // namespace

uint16_t Url::effective_port() const {
    return port ? port : default_port(scheme);
}

std::string Url::request_target() const {
    std::string t = path.empty() ? "/" : path;
    if (!query.empty()) {
        t.push_back('?');
        t.append(query);
    }
    return t;
}

std::string Url::bracketed_host() const { return host.find(':') == std::string::npos ? host : "[" + host + "]"; }

std::string Url::origin() const {
    if (scheme != "http" && scheme != "https") return "null";
    std::string o = scheme + "://" + bracketed_host();
    if (port && port != default_port(scheme)) o += ":" + std::to_string(port);
    return o;
}

std::string Url::str() const {
    if (!valid) return {};
    if (scheme == "about" || scheme == "data" || scheme == "javascript") {
        std::string s = scheme + ":" + path;
        if (!query.empty()) { s.push_back('?'); s.append(query); }
        if (!fragment.empty()) { s.push_back('#'); s.append(fragment); }
        return s;
    }
    std::string s = scheme + "://" + bracketed_host();
    if (port && port != default_port(scheme)) s += ":" + std::to_string(port);
    s += path.empty() ? "/" : path;
    if (!query.empty()) { s.push_back('?'); s.append(query); }
    if (!fragment.empty()) { s.push_back('#'); s.append(fragment); }
    return s;
}

// Spaces, marks of direction, private and invisible characters, which would hide what an address is
static bool hides(uint32_t c) {
    static constexpr std::pair<uint32_t, uint32_t> kRanges[] = {
        {0x80, 0xA0}, {0xAD, 0xAD}, {0x34F, 0x34F}, {0x61C, 0x61C}, {0x115F, 0x1160}, {0x1680, 0x1680}, {0x17B4, 0x17B5}, {0x180B, 0x180F},
        {0x2000, 0x200F}, {0x2028, 0x202F}, {0x205F, 0x206F}, {0x2800, 0x2800}, {0x3000, 0x3000}, {0x3164, 0x3164}, {0xE000, 0xF8FF},
        {0xFE00, 0xFE0F}, {0xFEFF, 0xFEFF}, {0xFFA0, 0xFFA0}, {0xFFF0, 0xFFFF}, {0x1D173, 0x1D17A}, {0xE0000, 0x10FFFF},
    };
    for (const auto& [from, to] : kRanges)
        if (c >= from && c <= to) return true;
    return false;
}

std::string Url::for_display() const {
    if (!valid || scheme == "about" || scheme == "data" || scheme == "javascript") return str();
    Url shown = *this;
    shown.host = host_for_display(host);
    const std::string s = shown.str();
    std::string out;
    for (size_t i = 0; i < s.size();) {
        size_t to = i;
        std::string bytes;
        while (to + 2 < s.size() && s[to] == '%' && hex_val(s[to + 1]) >= 8 && hex_val(s[to + 2]) >= 0) {
            bytes.push_back(static_cast<char>(hex_val(s[to + 1]) << 4 | hex_val(s[to + 2])));
            to += 3;
        }
        if (bytes.empty()) {
            out.push_back(s[i++]);
            continue;
        }
        for (const char *p = bytes.data(), *end = p + bytes.size(); p < end;) {
            const char* from = p;
            const uint32_t c = utf8::take(p, end);
            const auto length = 3 * static_cast<size_t>(p - from);
            if (c == utf8::kInvalid || hides(c)) out += s.substr(i, length);
            else append_utf8(out, c);
            i += length;
        }
    }
    return out;
}

std::string Url::percent_decode(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '%' && i + 2 < input.size()) {
            int hi = hex_val(input[i + 1]), lo = hex_val(input[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(input[i]);
    }
    return out;
}

namespace {

// Percent-encodes what is no visible ASCII character or is one of `also`
std::string percent_encode(std::string_view bytes, std::string_view also) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(bytes.size());
    for (const char ch : bytes) {
        const auto c = static_cast<uint8_t>(ch);
        if (c > 0x20 && c < 0x7F && also.find(ch) == std::string_view::npos) out.push_back(ch);
        else out += {'%', kHex[c >> 4], kHex[c & 0x0F]};
    }
    return out;
}

std::string encode_url_path(std::string_view path) { return percent_encode(path, "\"<>^`{}"); }
std::string encode_fragment(std::string_view fragment) { return percent_encode(fragment, "\"<>`"); }

// Only HTTP takes the encoding of the document, all other schemes have UTF-8
std::string encode_query(std::string_view query, std::string_view scheme, Encoding encoding) {
    constexpr std::string_view kSet = "\"#<>'";
    if (output_encoding(encoding) == Encoding::Utf8 || (scheme != "http" && scheme != "https")) return percent_encode(query, kSet);
    StreamEncoder encoder(output_encoding(encoding));
    std::string out, bytes;
    for (const char *p = query.data(), *end = p + query.size(); p < end;) {
        const uint32_t c = utf8::take(p, end);
        if (const uint32_t missing = encoder.encode(c == utf8::kInvalid ? 0xFFFDu : c, bytes))
            out += percent_encode(std::exchange(bytes, {}), kSet) + "%26%23" + std::to_string(missing) + "%3B";
    }
    encoder.finish(bytes);
    return out + percent_encode(bytes, kSet);
}

} // namespace

Url Url::parse(std::string_view input, Encoding query_encoding) {
    Url u;
    std::string_view s = trim_view(input);
    if (s.empty()) return u;

    // Bare local file path convenience
    if (s[0] == '/') {
        u.scheme = "file";
        u.path = normalize_path(s);
        u.valid = true;
        return u;
    }

    size_t colon = s.find(':');
    if (colon == std::string_view::npos || colon == 0 || !is_ascii_alpha(s[0])) return u;
    for (size_t i = 1; i < colon; ++i) {
        char c = s[i];
        if (!is_ascii_alpha(c) && !is_ascii_digit(c) && c != '+' && c != '-' && c != '.') return u;
    }
    u.scheme = ascii_lower(s.substr(0, colon));
    std::string_view rest = s.substr(colon + 1);

    // Strip fragment first (except data: where # may be in raw content only after?)
    if (u.scheme != "data") {
        size_t hash = rest.find('#');
        if (hash != std::string_view::npos) {
            u.fragment = encode_fragment(rest.substr(hash + 1));
            rest = rest.substr(0, hash);
        }
    }

    if (u.scheme == "about" || u.scheme == "data" || u.scheme == "javascript") {
        u.path = std::string(rest);
        u.valid = true;
        return u;
    }

    // Reject ASCII control characters (\r, \n, \0, etc.) to prevent HTTP/WS header injection
    for (char c : rest) {
        unsigned char uc = static_cast<unsigned char>(c);
        if (uc < 0x20 || uc == 0x7F) return u;
    }

    if (rest.size() >= 2 && rest[0] == '/' && rest[1] == '/') {
        rest.remove_prefix(2);
        size_t slash = rest.find_first_of("/?");
        std::string_view auth = (slash == std::string_view::npos) ? rest : rest.substr(0, slash);
        rest = (slash == std::string_view::npos) ? std::string_view{} : rest.substr(slash);

        // Strip optional userinfo@
        size_t at = auth.rfind('@');
        if (at != std::string_view::npos) auth = auth.substr(at + 1);

        if (!auth.empty() && auth[0] == '[') {
            size_t close = auth.find(']');
            if (close == std::string_view::npos) return u;
            u.host = ascii_lower(auth.substr(1, close - 1));
            if (close + 1 < auth.size() && auth[close + 1] == ':') {
                int p = 0;
                if (!parse_int(auth.substr(close + 2), p) || p < 1 || p > 65535) return u;
                u.port = static_cast<uint16_t>(p);
            }
        } else {
            std::string_view name;
            size_t pcolon = auth.rfind(':');
            if (pcolon != std::string_view::npos) {
                name = auth.substr(0, pcolon);
                int p = 0;
                if (!parse_int(auth.substr(pcolon + 1), p) || p < 1 || p > 65535) return u;
                u.port = static_cast<uint16_t>(p);
            } else {
                name = auth;
            }
            const bool special = u.scheme == "http" || u.scheme == "https" || u.scheme == "ws" || u.scheme == "wss" || u.scheme == "ftp" || u.scheme == "file";
            u.host = special ? host_to_ascii(percent_decode(name)) : ascii_lower(name);
            if (u.host.empty() && !name.empty()) return u;
        }
    }

    size_t qmark = rest.find('?');
    if (qmark != std::string_view::npos) {
        u.query = encode_query(rest.substr(qmark + 1), u.scheme, query_encoding);
        rest = rest.substr(0, qmark);
    }

    if (u.scheme == "file") {
        u.path = rest.empty() ? "/" : normalize_path(rest);
        u.valid = true;
        return u;
    }

    if (u.host.empty()) return u;
    u.path = rest.empty() ? "/" : encode_url_path(normalize_path(rest));
    u.valid = true;
    return u;
}

Url Url::resolve(const Url& base, std::string_view relative) {
    std::string_view rel = trim_view(relative);
    if (rel.empty()) return base;

    Url parsed = parse(rel, base.query_encoding);
    if (parsed.valid && rel.find(':') != std::string_view::npos && rel[0] != '/') return parsed;
    if (!base.valid) return parsed;

    // Protocol-relative //host/path
    if (rel.size() >= 2 && rel[0] == '/' && rel[1] == '/') {
        return parse(base.scheme + ":" + std::string(rel), base.query_encoding);
    }

    Url out = base;
    out.fragment.clear();
    out.query_encoding = Encoding::Utf8;

    if (rel[0] == '#') {
        out.fragment = encode_fragment(rel.substr(1));
        return out;
    }

    size_t hash = rel.find('#');
    if (hash != std::string_view::npos) {
        out.fragment = encode_fragment(rel.substr(hash + 1));
        rel = rel.substr(0, hash);
    }

    if (rel.empty()) return out;

    if (rel[0] == '?') {
        out.query = encode_query(rel.substr(1), out.scheme, base.query_encoding);
        return out;
    }

    out.query.clear();
    size_t q = rel.find('?');
    if (q != std::string_view::npos) {
        out.query = encode_query(rel.substr(q + 1), out.scheme, base.query_encoding);
        rel = rel.substr(0, q);
    }

    std::string raw_path;
    if (!rel.empty() && rel[0] == '/') {
        raw_path = normalize_path(rel);
    } else {
        size_t last_slash = base.path.rfind('/');
        std::string dir = (last_slash == std::string::npos) ? "/" : base.path.substr(0, last_slash + 1);
        raw_path = normalize_path(dir + std::string(rel));
    }
    out.path = (out.scheme == "file") ? std::move(raw_path) : encode_url_path(raw_path);
    return out;
}

static void decode_base64(std::string_view in, std::vector<uint8_t>& out) {
    auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    uint32_t acc = 0;
    int bits = 0;
    for (char c : in) {
        if (c == '=' || is_ascii_space(c)) continue;
        int v = val(c);
        if (v < 0) continue;
        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((acc >> bits) & 0xFF));
        }
    }
}

bool decode_data_url(std::string_view path, std::string& type, std::vector<uint8_t>& body) {
    const size_t comma = path.find(',');
    if (comma == std::string_view::npos) return false;
    std::string_view meta = path.substr(0, comma);
    const std::string_view data = path.substr(comma + 1);
    const bool is_b64 = meta.size() >= 7 && ascii_ieq(meta.substr(meta.size() - 7), ";base64");
    if (is_b64) meta.remove_suffix(7);
    type = meta.empty() ? "text/plain;charset=US-ASCII" : (meta[0] == ';' ? "text/plain" : "") + std::string(meta);
    const std::string text = Url::percent_decode(data);
    if (is_b64) decode_base64(text, body);
    else body.assign(text.begin(), text.end());
    return true;
}

} // namespace brwsr
