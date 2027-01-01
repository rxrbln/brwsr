// What stands before the root element of XML: entities of an internal DTD
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "html/xml_entities.h"

#include "core/str.h"
#include "html/parser.h"

#include <algorithm>
#include <vector>

namespace brwsr {

namespace {

// Position behind the comment, instruction or CDATA at i, or i
size_t skip_section(std::string_view s, size_t i) {
    for (const auto& [open, close] : {std::pair<std::string_view, std::string_view>{"<!--", "-->"}, {"<?", "?>"}, {"<![CDATA[", "]]>"}}) {
        if (s.substr(i, open.size()) != open) continue;
        const size_t end = s.find(close, i + open.size());
        return end == std::string_view::npos ? s.size() : end + close.size();
    }
    return i;
}

size_t skip_space(std::string_view s, size_t i) {
    while (i < s.size() && is_ascii_space(s[i])) ++i;
    return i;
}

size_t name_end(std::string_view s, size_t i) {
    while (i < s.size() && !is_ascii_space(s[i]) && std::string_view("<>&;/='\"[]%").find(s[i]) == std::string_view::npos) ++i;
    return i;
}

// XML 4.4.5: characters by number are replaced in the declaration already, other references where the entity is used
std::string entity_text(std::string_view s) {
    std::string out;
    while (!s.empty()) {
        const size_t at = std::min(s.find("&#"), s.size());
        out += s.substr(0, at);
        s.remove_prefix(at);
        const size_t end = s.find(';');
        if (s.empty()) break;
        const size_t n = end == std::string_view::npos ? s.size() : end + 1;
        out += decode_html_entities(s.substr(0, n));
        s.remove_prefix(n);
    }
    return out;
}

struct Expander {
    const XmlEntities& entities;
    std::string& out;
    size_t limit;
    std::vector<std::string_view> within{}; // an entity has no reference to itself

    bool reference(std::string_view s, size_t& i, char quote) {
        const size_t end = name_end(s, i + 1);
        const auto it = end < s.size() && s[end] == ';' ? entities.find(std::string(s.substr(i + 1, end - i - 1))) : entities.end();
        if (it == entities.end()) {
            out += s[i++];
            return true;
        }
        i = end + 1;
        if (within.size() >= 40 || std::find(within.begin(), within.end(), it->first) != within.end()) return false; // 40 deep as in libxml2
        within.push_back(it->first);
        const bool ok = text(it->second, quote);
        within.pop_back();
        return ok;
    }

    // quote: what ends the attribute around s
    bool text(std::string_view s, char around) {
        bool tag = false;
        char quote = around;
        for (size_t i = 0; i < s.size();) {
            if (out.size() > limit) return false;
            const char c = s[i];
            if (c == '&' && (!tag || quote)) {
                if (!reference(s, i, quote)) return false;
                continue;
            }
            if (around) {
                out += c == '"' ? "&quot;" : c == '\'' ? "&#39;" : c == '<' ? "&lt;" : std::string_view(&c, 1);
            } else if (const size_t end = c == '<' && !tag ? skip_section(s, i) : i; end > i) {
                out += s.substr(i, end - i);
                i = end;
                continue;
            } else {
                out += c;
                if (quote) quote = c == quote ? 0 : quote;
                else if (tag && (c == '"' || c == '\'')) quote = c;
                else if (c == '<' || c == '>') tag = c == '<';
            }
            ++i;
        }
        return true;
    }
};

} // namespace

size_t xml_doctype_end(std::string_view s, size_t i, XmlEntities& entities) {
    for (int depth = 0; i < s.size();) {
        const char c = s[i];
        if (const size_t end = depth ? skip_section(s, i) : i; end > i) {
            i = end;
        } else if (c == '"' || c == '\'') {
            i = std::min(s.find(c, i + 1), s.size() - 1) + 1;
        } else if (depth && s.substr(i, 8) == "<!ENTITY") {
            const size_t name = skip_space(s, i + 8), end = name_end(s, name), value = skip_space(s, end);
            i = value;
            if (end == name || value >= s.size() || (s[value] != '"' && s[value] != '\'')) continue; // for the DTD only, or of another file
            const size_t close = s.find(s[value], value + 1);
            if (close == std::string_view::npos) return s.size();
            entities.emplace(s.substr(name, end - name), entity_text(s.substr(value + 1, close - value - 1)));
            i = close + 1;
        } else {
            ++i;
            depth += (c == '[') - (c == ']');
            if (c == '>' && depth <= 0) break;
        }
    }
    return i;
}

bool expand_xml_entities(std::string_view xml, const XmlEntities& entities, std::string& out) {
    // As libxml2: five times the file, and a million bytes at least
    Expander e{entities, out, std::max<size_t>(1000000, xml.size() * 5)};
    return e.text(xml, 0);
}

std::string_view xml_root_name(std::string_view s) {
    if (s.starts_with("\xEF\xBB\xBF")) s.remove_prefix(3);
    for (size_t i = skip_space(s, 0); i < s.size() && s[i] == '<'; i = skip_space(s, i)) {
        if (const size_t end = skip_section(s, i); end > i) {
            i = end;
        } else if (ascii_ieq(s.substr(i, 9), "<!doctype")) {
            XmlEntities none;
            i = xml_doctype_end(s, i + 9, none);
        } else {
            return s.substr(i + 1, name_end(s, i + 1) - i - 1);
        }
    }
    return {};
}

} // namespace brwsr
