// Names for files that are saved, from headers and addresses that anyone may have written
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "core/file_name.h"
#include "core/encoding.h"
#include "core/segment.h"
#include "core/str.h"
#include "core/url.h"

namespace brwsr {

namespace {

constexpr size_t kMostBytes = 255; // of a name on the common file systems

bool unwanted(uint32_t c) {
    if (c < 0x20 || (c >= 0x7F && c < 0xA0)) return true;
    if (c < 0x80) return std::string_view("/\\:*?\"<>|").find(static_cast<char>(c)) != std::string_view::npos;
    return c == 0x061C || c == 0x200E || c == 0x200F || c == 0x2028 || c == 0x2029 || (c >= 0x202A && c <= 0x202E) || (c >= 0x2066 && c <= 0x2069);
}

// Bytes without a declared encoding: most servers send UTF-8, old ones windows-1252
std::string text_of(std::string_view bytes) {
    return decode_text(bytes, is_valid_utf8(bytes) ? Encoding::Utf8 : Encoding::Windows1252);
}

} // namespace

std::string safe_file_name(std::string_view raw) {
    std::string storage, out;
    std::string_view s = trim_view(decode_view(raw, Encoding::Utf8, storage));
    s.remove_prefix(s.find_last_of("/\\") + 1); // npos + 1 is 0
    for (const char *p = s.data(), *end = p + s.size(); p < end;) {
        const uint32_t c = utf8::take(p, end);
        append_utf8(out, unwanted(c) ? '_' : c);
    }
    out.erase(0, std::min(out.find_first_not_of(". "), out.size()));
    while (!out.empty() && (out.back() == '.' || out.back() == ' ')) out.pop_back();
    if (out.empty()) return "download.bin";
    if (out.size() > kMostBytes) { // keeps the extension
        const size_t dot = out.rfind('.');
        const std::string extension = dot != std::string::npos && out.size() - dot <= 32 ? out.substr(dot) : std::string();
        out = std::string(cut_text(std::string_view(out).substr(0, out.size() - extension.size()), kMostBytes - extension.size())) + extension;
    }
    return out;
}

std::string path_file_name(std::string_view path) { return safe_file_name(text_of(Url::percent_decode(path))); }

std::string disposition_file_name(std::string_view header) {
    std::string plain;
    for (size_t p = 0; p < header.size();) {
        size_t start = p;
        while (p < header.size() && header[p] != ';' && header[p] != '=') ++p;
        const std::string_view name = trim_view(header.substr(start, p - start));
        std::string value;
        if (p < header.size() && header[p] == '=') {
            for (++p; p < header.size() && is_ascii_space(header[p]); ++p) {}
            if (p < header.size() && header[p] == '"') {
                for (++p; p < header.size() && header[p] != '"'; ++p) {
                    if (header[p] == '\\' && p + 1 < header.size()) ++p;
                    value.push_back(header[p]);
                }
                while (p < header.size() && header[p] != ';') ++p;
            } else {
                start = p;
                while (p < header.size() && header[p] != ';') ++p;
                value = trim(header.substr(start, p - start));
                if (value.size() > 1 && value[0] == '\'' && value.back() == '\'') value = value.substr(1, value.size() - 2);
            }
        }
        ++p;
        if (ascii_ieq(name, "filename*")) { // RFC 8187: encoding'language'name
            const size_t first = value.find('\''), second = first == std::string::npos ? first : value.find('\'', first + 1);
            if (second == std::string::npos) continue;
            const Encoding e = encoding_of_label(std::string_view(value).substr(0, first));
            const std::string bytes = Url::percent_decode(std::string_view(value).substr(second + 1));
            if (e != Encoding::None && !bytes.empty()) return safe_file_name(decode_text(bytes, e));
        } else if (ascii_ieq(name, "filename") && plain.empty()) plain = value;
    }
    return plain.empty() ? plain : safe_file_name(text_of(plain));
}

} // namespace brwsr
