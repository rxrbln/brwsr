// HTML5 tokenizer and tree builder implementation
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "html/parser.h"
#include "core/str.h"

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
    case 's': return tag == "script" || tag == "style";
    case 't': return tag == "title" || tag == "textarea";
    case 'x': return tag == "xmp";
    default:  return false;
    }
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
        size_t key = p[0], value = p[1];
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

struct HtmlParser {
    Document& doc;
    std::string_view src;
    size_t pos = 0;
    std::vector<Node*> stack;
#ifdef BRWSR_TEST_TOKENIZER
    bool tokens_only = false;
#endif

    // Fragments and standalone tokenization never synthesize document nodes.
    enum class Mode { Fragment, Initial, BeforeHtml, BeforeHead, InHead, AfterHead, InBody };
    Mode mode = Mode::Fragment;
    std::vector<size_t> attr_index{};

    void open_section(std::string_view name, Mode next, std::unique_ptr<Node> node = {}) {
        if (!node) node = doc.create_element(name);
        stack.push_back(stack.back()->append_child(std::move(node)));
        mode = next;
    }

    void ensure_head() {
        if (mode == Mode::Initial || mode == Mode::BeforeHtml) open_section("html", Mode::BeforeHead);
        if (mode == Mode::BeforeHead) open_section("head", Mode::InHead);
    }

    void close_head() {
        ensure_head();
        if (mode == Mode::InHead) {
            stack.resize(2); // document, html
            mode = Mode::AfterHead;
        }
    }

    void ensure_body() {
        close_head();
        if (mode == Mode::AfterHead) open_section("body", Mode::InBody);
    }

    // Consume explicit section tags and select the insertion point for other
    // tokens. Keep nested template/noscript content in its own container.
    bool start_section(std::unique_ptr<Node>& elem) {
        std::string_view tag = elem->tag;
        if (tag == "html") {
            if (mode != Mode::Initial && mode != Mode::BeforeHtml) return false; // merge attributes below
            open_section("html", Mode::BeforeHead, std::move(elem));
            return true;
        }
        if (mode == Mode::Initial || mode == Mode::BeforeHtml) open_section("html", Mode::BeforeHead);
        if (tag == "head") {
            if (mode == Mode::BeforeHead) open_section("head", Mode::InHead, std::move(elem));
            return true;
        }
        ensure_head();
        if (mode == Mode::InHead && stack.size() > 3) return false;
        if (tag == "body") {
            close_head();
            open_section("body", Mode::InBody, std::move(elem));
            return true;
        }
        if (mode == Mode::InHead &&
            (tag == "base" || tag == "link" || tag == "meta" || tag == "title" ||
             tag == "style" || tag == "script" || tag == "noscript" || tag == "template"))
            return false;
        ensure_body();
        return false;
    }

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
        if (mode != Mode::Fragment && mode != Mode::InBody && stack.size() <= 3) {
            size_t spaces = 0;
            while (spaces < txt.size() && is_ascii_space(txt[spaces])) ++spaces;
            if (spaces && (mode == Mode::InHead || mode == Mode::AfterHead))
                insert_text(txt.substr(0, spaces));
            txt.remove_prefix(spaces);
            if (txt.empty()) return;
            ensure_body();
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
        [[maybe_unused]] bool force_quirks = !identifiers();
        skip_decl();
#ifdef BRWSR_TEST_TOKENIZER
        if (tokens_only) return record_doctype(name, has_pub ? &pub : nullptr,
                                               has_sys ? &sys : nullptr, force_quirks);
#endif
        // Only the initial insertion mode accepts a doctype. Comments and
        // leading whitespace leave us there, but the first doctype ends it.
        if (mode == Mode::Initial) {
            doc.root->append_child(doc.create_doctype(name, pub, sys));
            mode = Mode::BeforeHtml;
        }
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
    bool duplicate_attribute(const Node& elem, std::string_view key) {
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
        if (attrs.size() == 12 || attrs.size() * 2 >= attr_index.size()) {
            size_t size = 32;
            while (size <= attrs.size() * 2) size *= 2;
            attr_index.assign(size, 0);
            for (size_t i = 0; i < attrs.size(); ++i) slot(attrs[i].first) = i + 1;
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
            if (!elem->attrs.empty() && duplicate_attribute(*elem, key)) continue;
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
        ++pos;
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
        if (mode != Mode::Fragment && mode != Mode::InBody && start_section(elem)) return;
        if (mode == Mode::InBody && tag == "head") return;

        // HTML5 §13.2.6.4.3 / §13.2.6.4.7: duplicate <html> or <body> start tags merge
        // missing attributes onto the already-open element rather than nesting a second one.
        if (tag == "html" || tag == "body") {
            for (Node* open : stack) {
                if (open->is_element() && open->tag == tag) {
                    for (const auto& kv : elem->attrs) {
                        if (!open->has_attr_lower(kv.first)) open->set_attr(kv.first, kv.second);
                    }
                    return;
                }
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
        }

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

    void read_rawtext(Node* elem, std::string_view tag) {
        size_t start = pos;
        char close_pat[16];
        size_t cplen = 0;
        if (tag.size() + 2 <= sizeof(close_pat)) {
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
                            if (tag == "title") doc.title = trim(txt);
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
            if (tag == "title" || tag == "textarea")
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
        // Match a simple closing tag in one comparison. Other spellings and
        // document insertion modes still need the full end-tag handling.
        if (stack.size() > 3 && mode == Mode::InBody) {
            std::string_view open = stack.back()->tag;
            if (open.size() < src.size() - pos && src[pos + open.size()] == '>' &&
                src.substr(pos, open.size()) == open) {
                pos += open.size() + 1;
                stack.pop_back();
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
        if (mode != Mode::Fragment) {
            if (tag == "html" || tag == "body") {
                ensure_body();
                return;
            }
            if (tag == "head") {
                if (mode != Mode::InBody && stack.size() <= 3) close_head();
                return;
            }
        }
        for (size_t i = stack.size(); i-- > 1;) {
            if (stack[i]->tag == tag) {
                stack.resize(i);
                return;
            }
        }
    }
};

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
    HtmlParser parser{doc, html, 0, {}, true};
    parser.parse_into(doc.root.get());
}
#endif

std::unique_ptr<Document> parse_html(std::string_view html) {
    auto doc = std::make_unique<Document>();
    HtmlParser parser{*doc, html, 0, {}};
    parser.mode = HtmlParser::Mode::Initial;
    parser.parse_into(doc->root.get());
    parser.ensure_body();
    return doc;
}

void parse_html_fragment(Document& doc, Node* container, std::string_view html) {
    if (!container) return;
    container->clear_children();
    HtmlParser parser{doc, html, 0, {}};
    parser.parse_into(container);
    mark_dom_mutated(&doc, container, true, true);
}

} // namespace brwsr
