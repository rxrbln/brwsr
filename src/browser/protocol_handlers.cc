// Pages that open the addresses of a scheme, as mailto: (HTML 8.10.1.4)
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/protocol_handlers.h"

#include "core/str.h"

#include <algorithm>
#include <cstdio>
#include <utility>

namespace brwsr {
namespace {

void encode_into(std::string& out, std::string_view text, std::string_view also) {
    constexpr char hex[] = "0123456789ABCDEF";
    for (const char c : text) {
        const auto b = static_cast<unsigned char>(c);
        if (b > 0x1F && b < 0x7F && also.find(c) == also.npos) out += c;
        else out += {'%', hex[b >> 4], hex[b & 15]};
    }
}

// URL standard: how an address without a special scheme is written, here without user name and password
std::string serialized(std::string_view address) {
    std::string text;
    for (const char c : address)
        if (c != '\t' && c != '\n' && c != '\r') text += c;
    const auto blank = [](char c) { return static_cast<unsigned char>(c) <= 0x20; };
    while (!text.empty() && blank(text.back())) text.pop_back();
    text.erase(text.begin(), std::find_if_not(text.begin(), text.end(), blank));
    const size_t colon = text.find(':');
    if (colon == text.npos || !colon) return {};
    std::string_view rest = std::string_view(text).substr(colon + 1);
    std::string out = ascii_lower(std::string_view(text).substr(0, colon)) + ":";
    const size_t hash = rest.find('#'), question = rest.substr(0, hash).find('?');
    std::string_view path = rest.substr(0, std::min(hash, question));
    const bool opaque = path.empty() || path[0] != '/';
    if (path.substr(0, 2) == "//") {
        const std::string_view authority = path.substr(2, path.find('/', 2) - 2);
        const size_t at = authority.rfind('@');
        out += "//";
        encode_into(out, at == authority.npos ? authority : authority.substr(at + 1), {});
        path.remove_prefix(2 + authority.size());
    }
    encode_into(out, path, opaque ? "" : " \"#<>?^`{}");
    if (question != rest.npos) encode_into(out += '?', rest.substr(question + 1, hash == rest.npos ? hash : hash - question - 1), " \"#<>");
    if (hash != rest.npos) encode_into(out += '#', rest.substr(hash + 1), " \"<>`");
    return out;
}

} // namespace

const ProtocolHandlers::Entry* ProtocolHandlers::find(std::string_view scheme, std::string_view url) const {
    const auto it = std::find_if(_entries.begin(), _entries.end(), [&](const Entry& e) { return e.scheme == scheme && e.url == url; });
    return it == _entries.end() ? nullptr : &*it;
}

void ProtocolHandlers::add(Entry entry) {
    _entries.erase(std::remove_if(_entries.begin(), _entries.end(), [&](const Entry& e) { return e.scheme == entry.scheme && e.url == entry.url; }), _entries.end());
    _entries.push_back(std::move(entry));
}

bool ProtocolHandlers::remove(std::string_view scheme, std::string_view url) {
    const Entry* e = find(scheme, url);
    if (!e || !e->allowed) return false;
    _entries.erase(_entries.begin() + (e - _entries.data()));
    return true;
}

std::string ProtocolHandlers::page_for(std::string_view address) const {
    const std::string input = serialized(address), scheme = input.substr(0, input.find(':'));
    const auto it = std::find_if(_entries.rbegin(), _entries.rend(), [&](const Entry& e) { return e.allowed && e.scheme == scheme; });
    if (input.empty() || it == _entries.rend()) return {};
    std::string component, page = it->url;
    encode_into(component, input, " \"#<>?^`{}/:;=@[\\]|$%&+,");
    const size_t place = page.find("%s");
    return place == page.npos ? std::string() : page.replace(place, 2, component);
}

// Lines of scheme, yes or no, url
void ProtocolHandlers::load(const std::string& path) {
    _entries.clear();
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return;
    std::string text;
    char buf[4096];
    for (size_t n; (n = std::fread(buf, 1, sizeof(buf), f)) > 0;) text.append(buf, n);
    std::fclose(f);
    for (size_t at = 0, end; at < text.size(); at = end + 1) {
        end = std::min(text.find('\n', at), text.size());
        const std::string_view line = std::string_view(text).substr(at, end - at);
        const size_t one = line.find('\t'), two = one == line.npos ? one : line.find('\t', one + 1);
        if (two == line.npos) continue;
        add({std::string(line.substr(0, one)), std::string(line.substr(two + 1)), line.substr(one + 1, two - one - 1) == "yes"});
    }
}

void ProtocolHandlers::save(const std::string& path) const {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return;
    for (const Entry& e : _entries) std::fprintf(f, "%s\t%s\t%s\n", e.scheme.c_str(), e.allowed ? "yes" : "no", e.url.c_str());
    std::fclose(f);
}

} // namespace brwsr
