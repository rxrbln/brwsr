// HTML5 tokenizer and tree builder implementation
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "html/parser.h"
#include "core/str.h"

#include <algorithm>
#include <cstring>
#include <vector>
#if defined(__x86_64__) && defined(__GNUC__) && !defined(BRWSR_KRNL) && !defined(_WIN32)
#include <immintrin.h>
#define BRWSR_WIDE_TEXT_SCAN
#endif

namespace brwsr {

#ifdef BRWSR_TEST_TOKENIZER
// The standalone tokenizer tests observe tokens before tree construction.
void record_doctype(const std::string& name, const std::string* pub,
                    const std::string* sys, bool force_quirks);
void record_token(std::string_view kind, std::string_view data,
                  const Node* element = nullptr, bool self_closing = false);
#endif

namespace {

bool is_void_tag(std::string_view tag) {
    if (tag.empty()) return false;
    switch (tag[0]) {
    case 'a': return tag == "area";
    case 'b': return tag == "br" || tag == "base";
    case 'c': return tag == "col";
    case 'e': return tag == "embed";
    case 'h': return tag == "hr";
    case 'i': return tag == "img" || tag == "input";
    case 'l': return tag == "link";
    case 'm': return tag == "meta";
    case 'p': return tag == "param";
    case 's': return tag == "source";
    case 't': return tag == "track";
    case 'w': return tag == "wbr";
    default:  return false;
    }
}

bool is_rawtext_tag(std::string_view tag) {
    if (tag.empty()) return false;
    switch (tag[0]) {
    case 'i': return tag == "iframe";
    case 'n': return tag == "noembed" || tag == "noframes";
    case 's': return tag == "script" || tag == "style";
    case 't': return tag == "title" || tag == "textarea";
    case 'x': return tag == "xmp";
    default:  return false;
    }
}

bool is_head_content_tag(std::string_view tag) {
    return tag == "base" || tag == "basefont" || tag == "bgsound" || tag == "link" || tag == "meta" || tag == "noframes" ||
           tag == "script" || tag == "style" || tag == "template" || tag == "title";
}

bool is_blank(std::string_view text) {
    return std::all_of(text.begin(), text.end(), is_ascii_space);
}

bool is_heading_tag(std::string_view tag) {
    return tag.size() == 2 && tag[0] == 'h' && tag[1] >= '1' && tag[1] <= '6';
}

bool is_table_section_tag(std::string_view tag) {
    return tag == "tbody" || tag == "thead" || tag == "tfoot";
}

bool is_table_scope_barrier(std::string_view tag) {
    return tag == "template" || tag == "svg" || tag == "math";
}

bool auto_closes_p(std::string_view tag) {
    if (tag.empty()) return false;
    switch (tag[0]) {
    case 'a': return tag == "article" || tag == "aside" || tag == "address";
    case 'b': return tag == "blockquote";
    case 'd': return tag == "div" || tag == "dl" || tag == "details";
    case 'f': return tag == "footer" || tag == "form" || tag == "figure" || tag == "figcaption" || tag == "fieldset";
    case 'h': return is_heading_tag(tag) || tag == "header" || tag == "hr";
    case 'm': return tag == "main" || tag == "menu";
    case 'n': return tag == "nav";
    case 'o': return tag == "ol";
    case 'p': return tag == "p" || tag == "pre";
    case 's': return tag == "section";
    case 't': return tag == "table";
    case 'u': return tag == "ul";
    default:  return false;
    }
}

#include "html/entities.inc"

// Each bucket contains length-prefixed name/value pairs (see generate_entities.py).
std::string_view lookup_named_entity(std::string_view name) {
    unsigned hash = 0;
    for (unsigned char c : name) hash = hash * 31 + c;
    size_t bucket = hash & 2047;
    const char* p = kEntityData + kEntityOffsets[bucket];
    const char* end = kEntityData + kEntityOffsets[bucket + 1];
    while (p < end) {
        size_t key = static_cast<unsigned char>(p[0]);
        size_t value = static_cast<unsigned char>(p[1]);
        p += 2;
        if (name.size() == key && std::memcmp(name.data(), p, key) == 0)
            return {p + key, value};
        p += key + value;
    }
    return {};
}

// HTML §13.2.5.73: consume the longest match, including a possible semicolon.
size_t consume_named_entity(std::string_view input, bool attribute, std::string& out) {
    if (input.empty() || !is_ascii_alpha(input[0])) return 0;
    size_t len = 1;
    while (len < input.size() && len < kMaxEntityLength &&
           (is_ascii_alpha(input[len]) || is_ascii_digit(input[len]))) ++len;
    if (len < input.size() && input[len] == ';') {
        if (auto value = lookup_named_entity(input.substr(0, len + 1)); !value.empty()) {
            out.append(value);
            return len + 1;
        }
    }
    // Only the legacy names can match a prefix without a semicolon.
    for (len = std::min(len, kMaxLegacyLength); len > 0; --len) {
        if (attribute && len < input.size() &&
            (input[len] == '=' || is_ascii_alpha(input[len]) || is_ascii_digit(input[len]))) break;
        if (auto value = lookup_named_entity(input.substr(0, len)); !value.empty()) {
            out.append(value);
            return len;
        }
    }
    return 0;
}

std::string decode_entities(std::string_view input, bool attribute);

#ifdef BRWSR_WIDE_TEXT_SCAN
// Scan long character runs once for all three delimiters. Stop before any
// entity or newline processing; the portable tokenizer handles those cases.
__attribute__((target("avx512bw")))
size_t plain_text_length(std::string_view s) {
    // The three delimiters have distinct low nibbles. Shuffle picks the
    // only candidate for each byte; high-bit input selects zero and never
    // compares equal. Unused slots must not match NUL.
    const auto candidates = _mm512_broadcast_i32x4(_mm_setr_epi8(
        -1, -1, -1, -1, -1, -1, '&', -1, -1, -1, -1, -1, '<', '\r', -1, -1));
    size_t i = 0;
    while (s.size() - i >= 64) {
        auto bytes = _mm512_loadu_si512(s.data() + i);
        auto matches = _mm512_cmpeq_epi8_mask(bytes, _mm512_shuffle_epi8(candidates, bytes));
        if (matches) return i + __builtin_ctzll(matches);
        i += 64;
    }
    while (i < s.size() && s[i] != '<' && s[i] != '&' && s[i] != '\r') ++i;
    return i;
}
#endif

void merge_attributes(Node* into, const Node& from) {
    for (const auto& kv : from.attrs)
        if (!into->has_attr_lower(kv.first)) into->set_attr(kv.first, kv.second);
}

struct HtmlParser {
    Document& doc;
    std::string_view src;
    size_t pos = 0;
    std::vector<Node*> stack{};
    bool fragment = false;   // for innerHTML and its like: scripts never run
    bool in_initial = false; // accepts the first doctype before any element or non-blank text
#ifdef BRWSR_TEST_TOKENIZER
    bool tokens_only = false;
#endif
    std::unique_ptr<Node> late_html{}, late_body{}; // tags inside other content: only their attributes count
    std::vector<size_t> attr_index{};

    // Normalize only tokens containing CR. Do this before decoding references
    // so that &#13; stays a carriage return. CR already delimits unquoted tokens.
    static std::string_view normalize_lines(std::string_view text, std::string& storage) {
        size_t cr = text.find('\r');
        if (cr == std::string_view::npos) return text;
        storage.reserve(text.size());
        do {
            storage.append(text.substr(0, cr));
            storage += '\n';
            text.remove_prefix(cr + 1);
            if (!text.empty() && text.front() == '\n') text.remove_prefix(1);
            cr = text.find('\r');
        } while (cr != std::string_view::npos);
        storage.append(text);
        return storage;
    }

    void parse_into(Node* container) {
        stack.clear();
        stack.push_back(container);

        while (pos < src.size()) {
            if (src[pos] == '<') {
                if (pos + 4 <= src.size() && src.substr(pos, 4) == "<!--") {
                    parse_comment();
                } else if (pos + 2 <= src.size() && src[pos + 1] == '!') {
                    if (ascii_ieq(src.substr(pos + 2, 7), "doctype")) parse_doctype();
                    else bogus_comment(2);
                } else if (pos + 2 <= src.size() && src[pos + 1] == '?') {
                    bogus_comment(1);
                } else if (pos + 2 <= src.size() && src[pos + 1] == '/') {
                    parse_end_tag();
                } else if (pos + 1 < src.size() && is_ascii_alpha(src[pos + 1])) {
                    parse_start_tag();
                } else {
                    append_text("<");
                    ++pos;
                }
            } else {
                size_t start = pos;
                auto remaining = src.substr(pos);
#ifdef BRWSR_WIDE_TEXT_SCAN
                size_t lt = remaining.substr(0, 256).find('<');
                if (lt == std::string_view::npos && remaining.size() > 256) {
                    if (__builtin_cpu_supports("avx512bw")) {
                        size_t n = plain_text_length(remaining);
                        if (n == remaining.size() || remaining[n] == '<') {
                            append_text(remaining.substr(0, n));
                            pos += n;
                            continue;
                        }
                    }
                    lt = remaining.find('<', 256);
                }
#else
                size_t lt = remaining.find('<');
#endif
                pos = lt == std::string_view::npos ? src.size() : start + lt;
                auto text = src.substr(start, pos - start);
                if (text.size() == 1 && text.front() != '&') {
                    append_text(text.front() == '\r' ? std::string_view("\n") : text);
                } else {
                    std::string lines;
                    text = normalize_lines(text, lines);
                    if (text.find('&') == std::string_view::npos) append_text(text);
                    else append_text(decode_html_entities(text));
                }
            }
        }
    }

    Node* current_target() const {
        Node* cur = stack.back();
        if (cur->is_element() && cur->tag == "template" && cur->template_content)
            return cur->template_content.get();
        return cur;
    }

    void append_text(std::string_view txt) {
        if (txt.empty() || stack.empty()) return;
#ifdef BRWSR_TEST_TOKENIZER
        if (tokens_only) return record_token("Character", txt);
#endif
        if (in_initial && !is_blank(txt)) in_initial = false;
        if (stack.size() > 1 && stack.back()->tag == "head" && !is_blank(txt)) {
            size_t spaces = 0;
            while (spaces < txt.size() && is_ascii_space(txt[spaces])) ++spaces;
            if (spaces) insert_text(txt.substr(0, spaces));
            stack.pop_back();
            txt.remove_prefix(spaces);
            if (txt.empty()) return;
        }
        insert_text(txt);
    }

    void insert_text(std::string_view txt) {
        Node* cur = current_target();
        if (!cur->children.empty() && cur->children.back()->is_text()) {
            cur->children.back()->text.append(txt);
        } else {
            cur->append_child(doc.create_text(txt));
        }
    }

    static std::string_view replace_nulls(std::string_view text, std::string& storage) {
        size_t next = text.find('\0');
        if (next == std::string_view::npos) return text;
        do {
            storage.append(text.substr(0, next));
            storage += "\xEF\xBF\xBD";
            text.remove_prefix(next + 1);
            next = text.find('\0');
        } while (next != std::string_view::npos);
        storage.append(text);
        return storage;
    }

    void append_comment(std::string_view text) {
        std::string storage, lines;
        text = replace_nulls(normalize_lines(text, lines), storage);
#ifdef BRWSR_TEST_TOKENIZER
        if (tokens_only) return record_token("Comment", text);
#endif
        if (!stack.empty()) current_target()->append_child(doc.create_comment(text));
    }

    void parse_comment() {
        pos += 4;
        size_t start = pos;
        // Comment start and start-dash states can close abruptly.
        if (src.substr(pos, 1) == ">" || src.substr(pos, 2) == "->") {
            pos += src[pos] == '>' ? 1 : 2;
            return append_comment({});
        }
        // Without parse-error reporting the intervening states preserve the
        // input verbatim, except for NULs and pending closing delimiters.
        while (pos < src.size()) {
            size_t end = src.find('>', pos);
            if (end == std::string_view::npos) break;
            pos = end + 1;
            auto text = src.substr(start, end - start);
            if (text.ends_with("--")) return append_comment(text.substr(0, text.size() - 2));
            if (text.ends_with("--!")) return append_comment(text.substr(0, text.size() - 3));
        }
        auto text = src.substr(start);
        pos = src.size();
        if (text.ends_with("--!")) text.remove_suffix(3);
        else if (text.ends_with("--")) text.remove_suffix(2);
        else if (text.ends_with("-")) text.remove_suffix(1);
        append_comment(text);
    }

    // HTML §13.2.5.53–68. A '>' terminates even a malformed quoted identifier.
    // Missing and empty identifiers differ on tokens, but map to the same DOM string.
    bool read_identifier(std::string& value, bool& present) {
        skip_ws();
        if (pos == src.size() || (src[pos] != '"' && src[pos] != '\'')) return false;
        present = true;
        char quote = src[pos++];
        while (pos < src.size() && src[pos] != '>') {
            char c = src[pos++];
            if (c == quote) return true;
            if (c == '\0') value += "\xEF\xBF\xBD";
            else if (c == '\r') {
                value += '\n';
                if (pos < src.size() && src[pos] == '\n') ++pos;
            } else value += c;
        }
        return false;
    }

    void parse_doctype() {
        pos += 9; // <!DOCTYPE
        skip_ws();
        std::string name, pub, sys;
        while (pos < src.size() && !is_ascii_space(src[pos]) && src[pos] != '>') {
            char c = src[pos++];
            if (c == '\0') name += "\xEF\xBF\xBD";
            else name += ascii_lower_char(c);
        }
        bool has_pub = false, has_sys = false;
        auto identifiers = [&]() {
            skip_ws();
            if (pos == src.size() || name.empty()) return false;
            if (src[pos] == '>') return true;
            auto keyword = src.substr(pos, 6);
            if (ascii_ieq(keyword, "public")) {
                pos += 6;
                if (!read_identifier(pub, has_pub)) return false;
                skip_ws();
                if (pos < src.size() && src[pos] == '>') return true;
            } else if (ascii_ieq(keyword, "system")) {
                pos += 6;
            } else return false;
            if (!read_identifier(sys, has_sys)) return false;
            skip_ws();
            // Junk after a closed system ID enters bogus DOCTYPE without
            // setting force-quirks. Immediate EOF still sets it.
            return pos < src.size();
        };
        const bool force_quirks = !identifiers();
        skip_decl();
#ifdef BRWSR_TEST_TOKENIZER
        if (tokens_only) return record_doctype(name, has_pub ? &pub : nullptr,
                                               has_sys ? &sys : nullptr, force_quirks);
#endif
        // Only the initial insertion mode accepts a doctype. Comments and
        // leading whitespace leave us there, but the first doctype ends it.
        if (in_initial) {
            doc.root->append_child(doc.create_doctype(name, pub, sys));
            doc.quirks = force_quirks || is_quirks_doctype(name, pub, has_sys, sys);
            in_initial = false;
        }
    }

    // HTML 13.2.6.4.1
    static bool is_quirks_doctype(std::string_view name, std::string_view pub, bool has_sys, std::string_view sys) {
        if (!ascii_ieq(name, "html")) return true;
        if (ascii_ieq(sys, "http://www.ibm.com/data/dtd/v11/ibmxhtml1-transitional.dtd")) return true;
        for (const char* id : {"-//W3O//DTD W3 HTML Strict 3.0//EN//", "-/W3C/DTD HTML 4.0 Transitional/EN", "HTML"})
            if (ascii_ieq(pub, id)) return true;
        for (const char* id : {"-//W3C//DTD HTML 4.01 Frameset//", "-//W3C//DTD HTML 4.01 Transitional//"})
            if (!has_sys && ascii_istarts_with(pub, id)) return true;
        for (const char* id : {"+//Silmaril//dtd html Pro v0r11 19970101//", "-//AS//DTD HTML 3.0 asWedit + extensions//",
             "-//AdvaSoft Ltd//DTD HTML 3.0 asWedit + extensions//", "-//IETF//DTD HTML", "-//Metrius//DTD Metrius Presentational//",
             "-//Microsoft//DTD Internet Explorer ", "-//Netscape Comm. Corp.//DTD ", "-//O'Reilly and Associates//DTD HTML ",
             "-//SQ//DTD HTML 2.0 HoTMetaL + extensions//", "-//SoftQuad", "-//Spyglass//DTD HTML 2.0 Extended//",
             "-//Sun Microsystems Corp.//DTD HotJava ", "-//W3C//DTD HTML 3", "-//W3C//DTD HTML 4.0 Frameset//",
             "-//W3C//DTD HTML 4.0 Transitional//", "-//W3C//DTD HTML Experimental ", "-//W3C//DTD W3 HTML ", "-//W3O//DTD W3 HTML 3.0//",
             "-//WebTechs//DTD Mozilla HTML "})
            if (ascii_istarts_with(pub, id)) return true;
        return false;
    }

    void skip_decl() {
        size_t end = src.find('>', pos);
        pos = (end == std::string_view::npos) ? src.size() : (end + 1);
    }

    void bogus_comment(size_t prefix) {
        pos += prefix;
        size_t start = pos;
        size_t end = src.find('>', pos);
        size_t cend = (end == std::string_view::npos) ? src.size() : end;
        append_comment(src.substr(start, cend - start));
        pos = (end == std::string_view::npos) ? src.size() : (end + 1);
    }

    void skip_ws() {
        while (pos < src.size() && is_ascii_space(src[pos])) ++pos;
    }

    // Use indices, not pointers: growing attrs can move its strings. Reuse
    // the scratch table across large tags and keep small tags allocation-free.
    bool duplicate_attribute(const Node& elem, std::string_view key, bool& index_ready) {
        const auto& attrs = elem.attrs;
        if (attrs.size() < 12) {
            for (const auto& attr : attrs)
                if (attr.first == key) return true;
            return false;
        }
        auto slot = [&](std::string_view name) -> size_t& {
            size_t mask = attr_index.size() - 1;
            size_t i = std::hash<std::string_view>{}(name) & mask;
            while (attr_index[i] && attrs[attr_index[i] - 1].first != name)
                i = (i + 1) & mask;
            return attr_index[i];
        };
        if (!index_ready || attrs.size() * 2 >= attr_index.size()) {
            size_t size = 32;
            while (size <= attrs.size() * 2) size *= 2;
            attr_index.assign(size, 0);
            for (size_t i = 0; i < attrs.size(); ++i) slot(attrs[i].first) = i + 1;
            index_ready = true;
        }
        size_t& index = slot(key);
        if (index) return true;
        index = attrs.size() + 1;
        return false;
    }

    // Both start and end tags consume attributes. End tags discard their
    // values but still respect quotes, including embedded '>' characters.
    bool read_attributes(Node* elem, bool& self_closing) {
        if (pos < src.size() && src[pos] == '>') { ++pos; return true; }
        bool index_ready = false;
        while (pos < src.size()) {
            skip_ws();
            if (pos == src.size()) return false;
            if (src[pos] == '>') { ++pos; return true; }
            if (src[pos] == '/') {
                ++pos;
                if (pos < src.size() && src[pos] == '>') {
                    self_closing = true;
                    ++pos;
                    return true;
                }
                continue;
            }

            // In the before-attribute-name state even '=' starts a name.
            size_t start = pos++;
            while (pos < src.size() && !is_ascii_space(src[pos]) && src[pos] != '=' &&
                   src[pos] != '>' && src[pos] != '/') ++pos;
            auto key = src.substr(start, pos - start);
            skip_ws();
            std::string_view value;
            if (pos < src.size() && src[pos] == '=') {
                ++pos;
                skip_ws();
                if (pos == src.size()) return false;
                if (src[pos] == '"' || src[pos] == '\'') {
                    char quote = src[pos++];
                    size_t end = src.find(quote, pos);
                    if (end == std::string_view::npos) { pos = src.size(); return false; }
                    value = src.substr(pos, end - pos);
                    pos = end + 1;
                } else {
                    start = pos;
                    while (pos < src.size() && !is_ascii_space(src[pos]) && src[pos] != '>') ++pos;
                    value = src.substr(start, pos - start);
                }
            }
            if (!elem) continue;
            std::string key_storage;
            for (char c : key) {
                if (!c || (c >= 'A' && c <= 'Z')) {
                    key_storage = ascii_lower(replace_nulls(key, key_storage));
                    key = key_storage;
                    break;
                }
            }
            if (!elem->attrs.empty() && duplicate_attribute(*elem, key, index_ready)) continue;
            bool plain = true;
            for (char c : value) {
                if (c == '&' || c == '\r' || !c) { plain = false; break; }
            }
            if (plain) elem->attrs.emplace_back(key, value);
            else {
                std::string value_storage, lines;
                value = replace_nulls(normalize_lines(value, lines), value_storage);
                elem->attrs.emplace_back(key, decode_entities(value, true));
            }
        }
        return false; // EOF before '>' discards the incomplete token.
    }

    void parse_start_tag() {
        ++pos; // '<'
        size_t start = pos;
        while (pos < src.size() && !is_ascii_space(src[pos]) && src[pos] != '>' && src[pos] != '/') ++pos;
        std::string storage;
        auto elem = doc.create_element(replace_nulls(src.substr(start, pos - start), storage));
        std::string_view tag = elem->tag;
        bool self_closing = false;
        if (pos < src.size() && src[pos] == '>') ++pos;
        else if (!read_attributes(elem.get(), self_closing)) return;

#ifdef BRWSR_TEST_TOKENIZER
        if (tokens_only) return record_token("StartTag", tag, elem.get(), self_closing);
#endif
        in_initial = false;

        // HTML5 §13.2.6.4.7: <head> start tags inside body/other elements are ignored.
        if (!fragment && tag == "head" && stack.size() > 1 && stack.back()->tag != "html") return;

        // HTML5 §13.2.6.4.3 / §13.2.6.4.7: duplicate <html> or <body> start tags merge
        // missing attributes onto the already-open element rather than nesting a second one.
        if (tag == "html" || tag == "body") {
            for (Node* open : stack) {
                if (open->is_element() && open->tag == tag) {
                    merge_attributes(open, *elem);
                    return;
                }
            }
            if (stack.size() > 1 && stack.back()->tag != "html" && stack.back()->tag != "head") {
                if (std::any_of(stack.begin(), stack.end(), [](const Node* n) { return n->tag == "template"; })) return;
                auto& late = tag == "html" ? late_html : late_body;
                if (late) merge_attributes(late.get(), *elem);
                else late = std::move(elem);
                return;
            }
        }

        // HTML5 §13.2.6.4.9-15: table tree construction (implicit closing + implicit <tbody>/<tr>/<colgroup>)
        auto find_in_table_scope = [&](auto pred) -> size_t {
            for (size_t i = stack.size(); i-- > 0;) {
                if (!stack[i]->is_element()) break;
                std::string_view t = stack[i]->tag;
                if (pred(t)) return i;
                if (t == "table" || is_table_scope_barrier(t)) break;
            }
            return std::string_view::npos;
        };
        auto push_implicit = [&](std::string_view itag) {
            Node* imp = current_target()->append_child(doc.create_element(itag));
            stack.push_back(imp);
        };

        if (tag == "caption" || tag == "colgroup" || is_table_section_tag(tag)) {
            size_t ti = find_in_table_scope([](std::string_view t) { return t == "table"; });
            if (ti != std::string_view::npos && stack.size() > ti + 1) stack.resize(ti + 1);
        } else if (tag == "col") {
            size_t ci = find_in_table_scope([](std::string_view t) { return t == "colgroup" || t == "table"; });
            if (ci != std::string_view::npos) {
                if (stack.size() > ci + 1) stack.resize(ci + 1);
                if (stack.back()->is_element() && stack.back()->tag == "table") push_implicit("colgroup");
            }
        } else if (tag == "tr") {
            size_t si = find_in_table_scope([](std::string_view t) {
                return is_table_section_tag(t) || t == "table";
            });
            if (si != std::string_view::npos) {
                if (stack.size() > si + 1) stack.resize(si + 1);
                if (stack.back()->is_element() && stack.back()->tag == "table") push_implicit("tbody");
            } else if (stack.size() > 1 && (stack.back()->tag == "td" || stack.back()->tag == "th" || stack.back()->tag == "tr")) {
                stack.pop_back();
                if (stack.size() > 1 && stack.back()->tag == "tr") stack.pop_back();
            }
        } else if (tag == "td" || tag == "th") {
            size_t ri = find_in_table_scope([](std::string_view t) {
                return t == "tr" || is_table_section_tag(t) || t == "table";
            });
            if (ri != std::string_view::npos) {
                if (stack.size() > ri + 1) stack.resize(ri + 1);
                if (stack.back()->is_element() && stack.back()->tag == "table") push_implicit("tbody");
                if (stack.back()->is_element() && is_table_section_tag(stack.back()->tag)) push_implicit("tr");
            } else if (stack.size() > 1 && (stack.back()->tag == "td" || stack.back()->tag == "th")) {
                stack.pop_back();
            }
        } else if (stack.size() > 1) {
            // Implicit closing rules per HTML5 tree construction
            std::string_view cur_tag = stack.back()->tag;
            if (cur_tag == "p" && auto_closes_p(tag)) stack.pop_back();
            else if (cur_tag == "li" && tag == "li") stack.pop_back();
            else if ((cur_tag == "dt" || cur_tag == "dd") && (tag == "dt" || tag == "dd")) stack.pop_back();
            else if (cur_tag == "option" && (tag == "option" || tag == "optgroup")) stack.pop_back();
            else if (is_heading_tag(cur_tag) && is_heading_tag(tag)) stack.pop_back();
            else if (cur_tag == "head" && !is_head_content_tag(tag) && tag != "noscript") stack.pop_back(); // </head> is optional
        }

        elem->script_started = fragment;
        elem->parser_inserted = !fragment;
        Node* inserted = current_target()->append_child(std::move(elem));
        tag = inserted->tag;

        if (!self_closing && !is_void_tag(tag)) {
            if (is_rawtext_tag(tag)) {
                read_rawtext(inserted, tag);
            } else {
                // HTML5 §13.2.6.4.4: <template> contents live in an inert DocumentFragment
                // (`template_content`), never as direct children of the <template> element.
                if (tag == "template" && !inserted->template_content) {
                    inserted->template_content = doc.create_element("#document-fragment");
                }
                if (stack.size() < 512) stack.push_back(inserted);
            }
        }
    }

    // Without the name of an end tag the text has no end
    void read_rawtext(Node* elem, std::string_view tag) {
        size_t start = pos;
        char close_pat[16];
        size_t cplen = 0;
        if (!tag.empty() && tag.size() + 2 <= sizeof(close_pat)) {
            close_pat[0] = '<';
            close_pat[1] = '/';
            std::memcpy(close_pat + 2, tag.data(), tag.size());
            cplen = tag.size() + 2;
        }
        const std::string_view close_sv(close_pat, cplen);
        // HTML script data has two escape levels. A matching end tag inside
        // double-escaped data only leaves that level and stays in the text.
        enum class ScriptState { Data, Escaped, DoubleEscaped };
        auto state = ScriptState::Data;
        const bool script = tag == "script";
        auto delimiter = [&](size_t at) {
            return at < src.size() && (src[at] == '>' || src[at] == '/' || is_ascii_space(src[at]));
        };
        while (pos < src.size()) {
            size_t lt = src.find('<', pos);
            if (lt == std::string_view::npos) {
                pos = src.size();
                break;
            }
            if (script) {
                if (state != ScriptState::Data && src.substr(pos, lt - pos).find("-->") != std::string_view::npos)
                    state = ScriptState::Data;
                if (state == ScriptState::Data && src.substr(lt, 4) == "<!--")
                    state = ScriptState::Escaped;
                else if (state == ScriptState::Escaped && delimiter(lt + 7) &&
                         ascii_ieq(src.substr(lt, 7), "<script"))
                    state = ScriptState::DoubleEscaped;
            }
            pos = lt;
            if (cplen > 0 && pos + cplen < src.size() &&
                ascii_ieq(src.substr(pos, cplen), close_sv)) {
                size_t after = pos + cplen;
                if (delimiter(after)) {
                    if (state == ScriptState::DoubleEscaped) {
                        state = ScriptState::Escaped;
                        pos = after;
                        continue;
                    }
                    std::string lines;
                    auto content = normalize_lines(src.substr(start, pos - start), lines);
                    if (!content.empty()) {
                        if (tag == "title" || tag == "textarea") {
                            std::string txt = decode_html_entities(content);
                            elem->append_child(doc.create_text(txt));
                            if (tag == "title" && doc.title.empty()) {
                                bool in_foreign = false;
                                for (const Node* anc : stack) {
                                    if (is_table_scope_barrier(anc->tag)) {
                                        in_foreign = true;
                                        break;
                                    }
                                }
                                if (!in_foreign) doc.title = trim(txt);
                            }
                        } else {
                            elem->append_child(doc.create_text(content));
                        }
                    }
                    pos = after;
                    bool self_closing = false;
                    read_attributes(nullptr, self_closing);
                    return;
                }
            }
            ++pos;
        }
        if (pos > start) {
            std::string lines;
            auto content = normalize_lines(src.substr(start, pos - start), lines);
            if (elem->tag == "title" || elem->tag == "textarea")
                elem->append_child(doc.create_text(decode_html_entities(content)));
            else
                elem->append_child(doc.create_text(content));
        }
    }

    void parse_end_tag() {
        pos += 2; // "</"
        if (pos == src.size()) return append_text("</");
        if (src[pos] == '>') { ++pos; return; }
        if (!is_ascii_alpha(src[pos])) return bogus_comment(0);
#ifdef BRWSR_TEST_TOKENIZER
        if (!tokens_only && stack.size() > 1) {
#else
        if (stack.size() > 1) {
#endif
            std::string_view open = stack.back()->tag;
            if (open.size() < src.size() - pos && src[pos + open.size()] == '>' &&
                src.substr(pos, open.size()) == open) {
                pos += open.size() + 1;
                stack.pop_back();
                in_initial = false;
                return;
            }
        }
        size_t ns = pos;
        while (pos < src.size() && !is_ascii_space(src[pos]) && src[pos] != '>' && src[pos] != '/') ++pos;
        auto raw_tag = src.substr(ns, pos - ns);
        std::string storage;
        raw_tag = replace_nulls(raw_tag, storage);
        bool self_closing = false;
        if (pos < src.size() && src[pos] == '>') ++pos;
        else if (!read_attributes(nullptr, self_closing)) return;
        char low_buf[64];
        std::string low_heap;
        std::string_view tag = raw_tag;
        bool has_upper = false;
        for (char c : raw_tag) {
            if (c >= 'A' && c <= 'Z') { has_upper = true; break; }
        }
        if (has_upper) {
            if (raw_tag.size() <= sizeof(low_buf)) {
                for (size_t k = 0; k < raw_tag.size(); ++k) low_buf[k] = ascii_lower_char(raw_tag[k]);
                tag = std::string_view(low_buf, raw_tag.size());
            } else {
                low_heap = ascii_lower(raw_tag);
                tag = low_heap;
            }
        }
#ifdef BRWSR_TEST_TOKENIZER
        if (tokens_only) return record_token("EndTag", tag);
#endif
        in_initial = false;
        for (size_t i = stack.size(); i-- > 1;) {
            if (stack[i]->tag == tag) {
                stack.resize(i);
                return;
            }
        }
    }
};

// The tags of <html>, <head> and <body> are optional: gives every document one of each, with the content where the
// "before html" to "after after body" insertion modes of the HTML standard put it.
void ensure_html_structure(Document& doc) {
    auto is_tag = [](const Node* n, std::string_view tag) { return n->is_element() && n->tag == tag; };
    auto is_filler = [](const Node* n) {
        return n->type == NodeType::Comment || n->type == NodeType::DocumentType ||
               (n->is_text() && is_blank(n->text));
    };
    Node* root = doc.root.get();

    int stage = 0; // html, head and body in this order and nothing else: a complete page stays as it is
    for (const auto& ch : root->children) {
        if (stage == 0 && is_tag(ch.get(), "html")) {
            stage = 1;
            for (const auto& c : ch->children) {
                if (is_tag(c.get(), stage == 1 ? "head" : "body") && stage < 3) ++stage;
                else if (!is_filler(c.get())) stage = 4;
            }
        } else if (!is_filler(ch.get())) {
            stage = 4;
        }
    }
    if (stage == 3) {
        // A document has no text of its own: drop the white space around <html>
        for (auto& ch : root->children.take_all())
            if (!ch->is_text()) root->append_child(std::move(ch));
        return;
    }

    struct Item { std::unique_ptr<Node> node; bool in_html; bool after_html; };
    std::vector<Item> items;
    std::unique_ptr<Node> first_html;
    for (auto& ch : root->children.take_all()) {
        if (!is_tag(ch.get(), "html")) {
            items.push_back({std::move(ch), false, first_html != nullptr});
            continue;
        }
        for (auto& c : ch->children.take_all()) items.push_back({std::move(c), true, false});
        if (first_html) merge_attributes(first_html.get(), *ch);
        else first_html = std::move(ch);
    }

    Node *html = nullptr, *head = nullptr, *body = nullptr;
    bool head_open = false; // an implied <head> ends with the first other content
    bool body_open = false; // false after </body> or </html>, until more content follows
    bool ended = false;     // </html> was seen
    auto need_html = [&] { if (!html) html = root->append_child(first_html ? std::move(first_html) : doc.create_element("html")); };
    auto need_head = [&] { need_html(); if (!head) head = html->append_child(doc.create_element("head")), head_open = true; };
    auto need_body = [&] { need_head(); if (!body) body = html->append_child(doc.create_element("body")); };
    auto move_children = [](Node* from, Node* to) { for (auto& c : from->children.take_all()) to->append_child(std::move(c)); };
    for (auto& it : items) {
        Node* n = it.node.get();
        if (it.in_html) need_html();
        if (it.after_html && !ended) ended = true, body_open = false;
        if (n->type == NodeType::DocumentType) {
            root->append_child(std::move(it.node));
        } else if (n->type == NodeType::Comment) {
            Node* to = body ? (body_open ? body : it.after_html ? root : html) : head_open ? head : html ? html : root;
            to->append_child(std::move(it.node));
        } else if (!body && n->is_text() && is_blank(n->text)) {
            if (head) (head_open ? head : html)->append_child(std::move(it.node));
        } else if (is_tag(n, "head")) {
            need_html();
            if (!head && !body) head = html->append_child(std::move(it.node));
            else move_children(n, body ? body : head);
        } else if (is_tag(n, "body")) {
            need_head();
            if (!body) {
                body = html->append_child(std::move(it.node));
            } else {
                merge_attributes(body, *n);
                move_children(n, body);
            }
        } else if (!body && n->is_element() && (is_head_content_tag(n->tag) || (n->tag == "noscript" && (!head || head_open)))) {
            need_head();
            head->append_child(std::move(it.node));
        } else {
            if (!body && n->is_text())
                n->text.erase(0, static_cast<size_t>(std::find_if_not(n->text.begin(), n->text.end(), is_ascii_space) - n->text.begin()));
            need_body();
            if (!n->is_text() || !is_blank(n->text)) body_open = true;
            if (n->is_text() && !body->children.empty() && body->children.back()->is_text()) body->children.back()->text += n->text;
            else body->append_child(std::move(it.node));
        }
    }
    need_body();
}

std::string decode_entities(std::string_view input, bool attribute) {
    size_t first_amp = input.find('&');
    if (first_amp == std::string_view::npos) return std::string(input);
    std::string out;
    out.reserve(input.size());
    size_t i = 0, n = input.size();
    while (i < n) {
        size_t amp = (i == 0) ? first_amp : input.find('&', i);
        if (amp == std::string_view::npos) {
            out.append(input.substr(i));
            break;
        }
        if (amp > i) out.append(input.substr(i, amp - i));
        i = amp;
        if (i + 1 == n || input[i + 1] != '#') {
            size_t consumed = consume_named_entity(input.substr(i + 1), attribute, out);
            if (!consumed) out.push_back('&');
            i += consumed + 1;
            continue;
        }
        // HTML numeric character references consume all digits, even after
        // the value exceeds Unicode. Stop accumulating before it can overflow.
        size_t end = i + 2;
        bool hex = end < n && (input[end] == 'x' || input[end] == 'X');
        if (hex) ++end;
        size_t digits = end;
        uint32_t cp = 0;
        while (end < n) {
            int digit = hex_val(input[end]);
            if (digit < 0 || (!hex && digit >= 10)) break;
            if (cp <= 0x10FFFF) cp = cp * (hex ? 16u : 10u) + static_cast<uint32_t>(digit);
            ++end;
        }
        if (end == digits) {
            out.push_back(input[i++]);
            continue;
        }
        i = end + (end < n && input[end] == ';');
        if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
            cp = 0xFFFD;
        } else if (cp >= 0x80 && cp <= 0x9F) {
            // HTML's C1 replacement table. Unmapped controls pass through.
            static constexpr uint16_t c1[] = {
                0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
                0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
                0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
                0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178,
            };
            cp = c1[cp - 0x80];
        }
        append_utf8(out, cp);
    }
    return out;
}

} // namespace

std::string decode_html_entities(std::string_view input) {
    return decode_entities(input, false);
}

#ifdef BRWSR_TEST_TOKENIZER
void tokenize_for_test(std::string_view html) {
    Document doc;
    HtmlParser parser{doc, html};
    parser.tokens_only = true;
    parser.parse_into(doc.root.get());
}
#endif

std::unique_ptr<Document> parse_html(std::string_view html) {
    auto doc = std::make_unique<Document>();
    HtmlParser parser{*doc, html};
    parser.in_initial = true;
    doc->quirks = true; // until a doctype says otherwise
    parser.parse_into(doc->root.get());
    ensure_html_structure(*doc);
    if (Node* body = doc->body()) {
        if (parser.late_html) merge_attributes(body->parent, *parser.late_html);
        if (parser.late_body) merge_attributes(body, *parser.late_body);
    }
    return doc;
}

void parse_html_fragment(Document& doc, Node* container, std::string_view html) {
    if (!container) return;
    container->clear_children();
    HtmlParser parser{doc, html};
    parser.fragment = true;
    // The container is the context element: in one like <script> or <title> markup is text to the end
    if (is_rawtext_tag(container->tag)) parser.read_rawtext(container, {});
    else parser.parse_into(container);
    mark_dom_mutated(&doc, container, true, true);
}

} // namespace brwsr
