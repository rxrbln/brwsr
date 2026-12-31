// Addresses that the browser loads, read by the shared parser in krnl/lib/url
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "core/url.h"
#include "core/text.h"
#include "core/str.h"
#include "url/url.h"

#include <algorithm>
#include <utility>

namespace brwsr {

namespace {

// What can be loaded without a host. All others need one, but for file:
bool is_hostless(std::string_view scheme) { return scheme == "about" || scheme == "data" || scheme == "javascript"; }

void encode_query(const void* encoding, std::string_view query, std::string& bytes) {
    StreamEncoder encoder(*static_cast<const Encoding*>(encoding));
    for (const char *p = query.data(), *end = p + query.size(); p < end;)
        if (const uint32_t missing = encoder.encode(utf8::take_wtf(p, end), bytes)) bytes += "%26%23" + std::to_string(missing) + "%3B";
    encoder.finish(bytes);
}

url::Url shared(const Url& u) {
    url::Url out;
    out.scheme = u.scheme, out.host = u.bracketed_host(), out.path = u.path, out.query = u.query, out.fragment = u.fragment;
    out.port = u.port ? u.port : -1;
    out.has_query = u.has_query, out.has_fragment = u.has_fragment;
    out.has_host = !is_hostless(u.scheme);
    out.opaque = !out.has_host && !u.path.starts_with("/");
    return out;
}

Url own(url::Url&& u, bool parsed) {
    Url out;
    out.scheme = std::move(u.scheme);
    const bool hostless = is_hostless(out.scheme);
    out.valid = parsed && u.port != 0 && (hostless ? !u.has_host : !u.host.empty() || out.scheme == "file");
    if (!out.valid) return out;
    out.host = u.host.starts_with("[") ? u.host.substr(1, u.host.size() - 2) : std::move(u.host);
    out.port = static_cast<uint16_t>(std::max(u.port, 0));
    out.path = std::move(u.path), out.query = std::move(u.query), out.fragment = std::move(u.fragment);
    out.has_query = u.has_query && !hostless, out.has_fragment = u.has_fragment;
    if (hostless && u.has_query) (out.path += '?') += std::exchange(out.query, {}); // the content of data: can have one
    return out;
}

Url parse_with(std::string_view input, const url::Url* base, Encoding query_encoding) {
    const Encoding encoding = output_encoding(query_encoding);
    url::Url u;
    const bool parsed = u.parse(input, base, utf8::host_to_ascii, encoding == Encoding::Utf8 ? url::EncodeQuery{} : url::EncodeQuery{encode_query, &encoding});
    return own(std::move(u), parsed);
}

} // namespace

uint16_t Url::effective_port() const {
    return port ? port : static_cast<uint16_t>(std::max(url::default_port(scheme), 0));
}

std::string Url::request_target() const {
    std::string t = path.empty() ? "/" : path;
    if (has_query) {
        t.push_back('?');
        t.append(query);
    }
    return t;
}

std::string Url::bracketed_host() const { return host.find(':') == std::string::npos ? host : "[" + host + "]"; }

std::string Url::origin() const {
    if (scheme != "http" && scheme != "https") return "null";
    std::string o = scheme + "://" + bracketed_host();
    if (port && port != url::default_port(scheme)) o += ":" + std::to_string(port);
    return o;
}

std::string Url::str(bool with_fragment) const {
    if (!valid) return {};
    if (is_hostless(scheme)) {
        std::string s = scheme + ":" + path;
        if (has_fragment && with_fragment) { s.push_back('#'); s.append(fragment); }
        return s;
    }
    std::string s = scheme + "://" + bracketed_host();
    if (port && port != url::default_port(scheme)) s += ":" + std::to_string(port);
    s += path.empty() ? "/" : path;
    if (has_query) { s.push_back('?'); s.append(query); }
    if (has_fragment && with_fragment) { s.push_back('#'); s.append(fragment); }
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
    if (!valid || is_hostless(scheme)) return str();
    Url shown = *this;
    shown.host = utf8::host_for_display(host);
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

std::string Url::percent_decode(std::string_view input) { return url::decode(input); }

Url Url::parse(std::string_view input, Encoding query_encoding) {
    input = trim_view(input);
    if (!input.starts_with("/")) return parse_with(input, nullptr, query_encoding);
    url::Url file; // the name of a local file
    file.scheme = "file", file.has_host = true;
    file.set_path(input);
    return own(std::move(file), true);
}

Url Url::resolve(const Url& base, std::string_view relative) {
    if (!base.valid) return parse(relative, base.query_encoding);
    const url::Url from = shared(base);
    return parse_with(relative, &from, base.query_encoding);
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

std::string shown_address(std::string_view url) {
    if (url.find('%') == std::string_view::npos && url.find("xn--") == std::string_view::npos) return std::string(url);
    const Url u = Url::parse(url);
    return u.valid ? u.for_display() : std::string(url);
}

} // namespace brwsr
