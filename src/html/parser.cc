// HTML5 tokenizer and tree builder implementation
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "html/parser.h"
#include "html/tree_builder.h"
#include "html/xml_entities.h"
#include "core/str.h"
#include "core/text.h"

#include <algorithm>
#include <cstring>
#include <vector>
#if defined(__x86_64__) && defined(__GNUC__) && !defined(BRWSR_KRNL) && !defined(_WIN32)
#include <immintrin.h>
#define BRWSR_WIDE_TEXT_SCAN
#elif defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#define BRWSR_NEON_TEXT_SCAN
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

// Length of the `n` bytes at `p` before the first '<'. `special` tells whether
// a '&' or CR comes before it, which need entity or newline processing.
size_t text_run_scalar(const char* p, size_t n, bool& special) {
    size_t i = 0;
    special = false;
    for (; i < n && p[i] != '<'; ++i) special |= p[i] == '&' || p[i] == '\r';
    return i;
}

#ifdef BRWSR_NEON_TEXT_SCAN
// NEON is part of every AArch64 CPU. One pass finds the end of the text and
// all delimiters in it. Positions come from the minimum of lane indexes, not
// from bit masks, so lane order does not matter and big-endian works as well.
size_t text_run_neon(const char* text, size_t n, bool& special) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(text);
    const uint8x16_t lt = vdupq_n_u8('<'), amp = vdupq_n_u8('&'), cr = vdupq_n_u8('\r');
    static constexpr uint8_t kLanes[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    const uint8x16_t lanes = vld1q_u8(kLanes);
    uint8x16_t seen = vdupq_n_u8(0);
    size_t i = 0;
    for (; n - i >= 16; i += 16) {
        const uint8x16_t bytes = vld1q_u8(p + i);
        const uint8x16_t ends = vceqq_u8(bytes, lt);
        uint8x16_t delims = vorrq_u8(vceqq_u8(bytes, amp), vceqq_u8(bytes, cr));
        if (vmaxvq_u8(ends)) {
            const uint8_t first = vminvq_u8(vorrq_u8(vandq_u8(ends, lanes), vmvnq_u8(ends)));
            delims = vandq_u8(delims, vcltq_u8(lanes, vdupq_n_u8(first)));
            special = vmaxvq_u8(vorrq_u8(seen, delims)) != 0;
            return i + first;
        }
        seen = vorrq_u8(seen, delims);
    }
    bool tail = false;
    i += text_run_scalar(text + i, n - i, tail);
    special = tail || vmaxvq_u8(seen) != 0;
    return i;
}
#endif

size_t text_run(std::string_view s, bool& special) {
#ifdef BRWSR_NEON_TEXT_SCAN
    return text_run_neon(s.data(), s.size(), special);
#else
    return text_run_scalar(s.data(), s.size(), special);
#endif
}

struct HtmlParser {
    Document& doc;
    std::string_view src;
    size_t pos = 0;
    bool scripting = false;  // <noscript> is text
    bool xml = false;        // elements nest as they are written, none has rules of its own
    TreeBuilder tree{doc, scripting};
    std::vector<Node*> open{}; // of XML
    std::string expanded{};    // the rest of XML with its entities replaced
#ifdef BRWSR_TEST_TOKENIZER
    bool tokens_only = false;
#endif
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

    bool places = false;  // notes the script_places of the document
    SourcePlace here{1, 1}; // at `counted`
    size_t counted = 0;
    size_t written = 0, written_end = 0; // what document.write() added, which has no place

    void count_to(size_t end) {
        while (counted < end) {
            const size_t stop = std::min(src.substr(0, end).find_first_of("\r\n", counted), end);
            here.column += static_cast<uint32_t>(utf16_length(src.substr(counted, stop - counted)));
            if ((counted = stop) == end) break;
            if (src.substr(counted, 2) == "\r\n") ++counted;
            ++counted;
            here = {here.line + 1, 1};
        }
    }

    // Of pos
    SourcePlace place() {
        if (counted <= written && pos > written) {
            count_to(written);
            if (pos < written_end) return {};
            counted = written_end;
        }
        count_to(pos);
        return here;
    }

    // document.write() puts `size` bytes before those at `at`, which is not before pos
    void add_written(size_t at, size_t size) {
        if (!places) return;
        if (pos >= written_end) {
            place(); // leaves the part before
            written = written_end = at;
        }
        written_end += size;
    }

    void note_place(const Node& elem) {
        const bool inline_script = elem.tag == "script" && !elem.has_attr("src");
        if (!inline_script && std::none_of(elem.attrs.begin(), elem.attrs.end(), [](const auto& a) { return a.first.starts_with("on"); })) return;
        if (const SourcePlace at = place(); at.line) doc.script_places[elem.id] = at;
    }

    bool stops = false;   // after scripts that the document noted and at custom elements
    bool partial = false; // more text may come behind src
    bool measuring = false; // read_text() only looks for the end

    // With `partial`, whether the token at pos ends before the end of src
    bool complete() {
        const std::string_view rest = src.substr(pos);
        if (rest[0] != '<') return true;
        if (rest.size() < 2) return false;
        if (rest[1] == '!' || rest[1] == '?') {
            if (rest.starts_with("<!--")) return rest.starts_with("<!-->") || rest.starts_with("<!--->") || rest.find("-->", 4) != std::string_view::npos || rest.find("--!>", 4) != std::string_view::npos;
            if (rest.starts_with("<![CDATA[") && tree.in_foreign_content()) return rest.find("]]>") != std::string_view::npos;
            return rest.find('>') != std::string_view::npos;
        }
        const bool end_tag = rest[1] == '/';
        if (!end_tag && !is_ascii_alpha(rest[1])) return true;
        const size_t from = pos, name = pos + (end_tag ? 2 : 1);
        pos = name;
        while (pos < src.size() && !is_ascii_space(src[pos]) && src[pos] != '>' && src[pos] != '/') ++pos;
        const std::string tag = ascii_lower(src.substr(name, pos - name));
        bool self_closing = false;
        bool whole = read_attributes(nullptr, self_closing);
        if (whole && !end_tag && !tree.in_foreign_content()) { // the text of these comes with them
            for (const std::string_view raw : {"script", "style", "title", "textarea", "xmp", "iframe", "noembed", "noframes", "noscript", "plaintext"}) {
                if (tag != raw || (raw == "noscript" && !scripting)) continue;
                measuring = true;
                whole = read_text(raw == "plaintext" ? TreeBuilder::Text::Plaintext : raw == "script" ? TreeBuilder::Text::Script : TreeBuilder::Text::Rawtext, tag);
                measuring = false;
            }
        }
        pos = from;
        return whole;
    }

    // A character reference or a line end at the end of src may go on
    static std::string_view without_open_end(std::string_view text) {
        if (const size_t amp = text.rfind('&'); amp != std::string_view::npos && text.size() - amp < 40 && text.find(';', amp) == std::string_view::npos) text = text.substr(0, amp);
        if (text.ends_with("\r")) text.remove_suffix(1);
        return text;
    }

    // True if it stopped
    bool run() {
        const size_t noted = doc.inserted_scripts.size();
        bool ended_script = false;
        while (pos < src.size()) {
            if (stops && std::exchange(ended_script, false) && doc.inserted_scripts.size() > noted) return true;
            if (stops && std::exchange(tree.met_custom, false)) return true;
            if (partial && !complete()) return false;
            if (stops && src[pos] == '<') {
                const std::string_view name = src.substr(pos + (src.substr(pos, 2) == "</" ? 2 : 1), 6);
                ended_script = ascii_ieq(name, "script"); // a start tag was read with its text
            }
            if (src[pos] == '<') {
                if (pos + 4 <= src.size() && src.substr(pos, 4) == "<!--") {
                    parse_comment();
                } else if (pos + 2 <= src.size() && src[pos + 1] == '!') {
                    if (src.substr(pos + 2, 7) == "[CDATA[" && (xml || (!tokens() && tree.in_foreign_content()))) parse_cdata();
                    else if (ascii_ieq(src.substr(pos + 2, 7), "doctype")) parse_doctype();
                    else bogus_comment(2);
                } else if (pos + 2 <= src.size() && src[pos + 1] == '?') {
                    if (xml) skip_instruction();
                    else bogus_comment(1);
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
#elif defined(BRWSR_NEON_TEXT_SCAN)
                bool special;
                size_t lt = text_run(remaining, special);
                if (!special) {
                    append_text(remaining.substr(0, lt));
                    pos += lt;
                    continue;
                }
                if (lt == remaining.size()) lt = std::string_view::npos;
#else
                size_t lt = remaining.find('<');
#endif
                pos = lt == std::string_view::npos ? src.size() : start + lt;
                auto text = src.substr(start, pos - start);
                if (partial && pos == src.size()) {
                    text = without_open_end(text);
                    pos = start + text.size();
                    if (text.empty()) return false;
                }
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
        return ended_script && doc.inserted_scripts.size() > noted;
    }

    bool tokens() const {
#ifdef BRWSR_TEST_TOKENIZER
        return tokens_only;
#else
        return false;
#endif
    }

    void append_text(std::string_view txt) {
        if (txt.empty()) return;
#ifdef BRWSR_TEST_TOKENIZER
        if (tokens_only) return record_token("Character", txt);
#endif
        if (!xml) return tree.text(txt);
        Node* cur = open.back();
        if (!cur->children.empty() && cur->children.back()->is_text()) {
            cur->children.back()->text += txt;
            cur->children.back()->note_children_changed();
        } else if (open.size() > 1 || !std::all_of(txt.begin(), txt.end(), is_ascii_space)) cur->append_child(doc.create_text(txt));
    }

    void parse_cdata() {
        pos += 9;
        const size_t end = src.find("]]>", pos);
        std::string lines;
        append_text(normalize_lines(src.substr(pos, end == std::string_view::npos ? end : end - pos), lines));
        pos = end == std::string_view::npos ? src.size() : end + 3;
    }

    void skip_instruction() {
        const size_t end = src.find("?>", pos);
        pos = end == std::string_view::npos ? src.size() : end + 2;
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
        if (xml) open.back()->append_child(doc.create_comment(text));
        else tree.comment(text);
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
        if (xml) return skip_xml_decl();
        skip_decl();
#ifdef BRWSR_TEST_TOKENIZER
        if (tokens_only) return record_doctype(name, has_pub ? &pub : nullptr,
                                               has_sys ? &sys : nullptr, force_quirks);
#endif
        tree.doctype(name, pub, sys, force_quirks || is_quirks_doctype(name, pub, has_sys, sys));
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

    // A doctype of XML may have declarations of its own in brackets
    void skip_xml_decl() {
        XmlEntities entities;
        pos = xml_doctype_end(src, pos, entities);
        if (entities.empty() || !expanded.empty()) return;
        if (!expand_xml_entities(src.substr(pos), entities, expanded)) expanded.clear();
        src = expanded;
        pos = 0;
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
            const std::string_view written = key;
            for (char c : key) {
                if (!c || (c >= 'A' && c <= 'Z')) {
                    key_storage = ascii_lower(replace_nulls(key, key_storage));
                    key = key_storage;
                    break;
                }
            }
            if (!elem->attrs.empty() && duplicate_attribute(*elem, key, index_ready)) continue;
            if (xml && key != written) elem->set_attr_name(written, {});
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
        const std::string_view written = replace_nulls(src.substr(start, pos - start), storage);
        auto elem = doc.create_element(written);
        if (xml && elem->tag != written) elem->names = std::make_unique<Node::Names>(Node::Names{.local = std::string(written), .prefix = {}, .uri = {}, .attrs = {}});
        bool self_closing = false;
        if (pos < src.size() && src[pos] == '>') ++pos;
        else if (!read_attributes(elem.get(), self_closing)) return;

#ifdef BRWSR_TEST_TOKENIZER
        if (tokens_only) return record_token("StartTag", elem->tag, elem.get(), self_closing);
#endif
        if (xml) {
            elem->script_started = true;
            elem->force_async = false;
            Node* inserted = open[std::min(open.size(), kMaxXmlDepth) - 1]->append_child(std::move(elem));
            if (!self_closing) open.push_back(inserted);
            return;
        }
        if (places) note_place(*elem);
        const std::string tag = elem->tag;
        read_text(tree.start_tag(std::move(elem), self_closing), tag);
    }

    static constexpr size_t kMaxXmlDepth = 512; // deeper elements become siblings

    // The content of an element that has no tags inside. Without the name of an end tag it has no end. False if the end is missing
    bool read_text(TreeBuilder::Text kind, std::string_view tag) {
        if (kind == TreeBuilder::Text::Data) return true;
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
        const bool script = kind == TreeBuilder::Text::Script;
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
            if (kind != TreeBuilder::Text::Plaintext && cplen > 0 && pos + cplen < src.size() &&
                ascii_ieq(src.substr(pos, cplen), close_sv)) {
                size_t after = pos + cplen;
                if (delimiter(after)) {
                    if (state == ScriptState::DoubleEscaped) {
                        state = ScriptState::Escaped;
                        pos = after;
                        continue;
                    }
                    finish_text(kind, src.substr(start, pos - start));
                    pos = after;
                    bool self_closing = false;
                    return read_attributes(nullptr, self_closing);
                }
            }
            ++pos;
        }
        finish_text(kind, src.substr(start));
        return false;
    }

    void finish_text(TreeBuilder::Text kind, std::string_view text) {
        if (measuring) return;
        std::string lines;
        text = normalize_lines(text, lines);
        if (kind == TreeBuilder::Text::Rcdata) tree.raw_text(decode_html_entities(text));
        else if (kind == TreeBuilder::Text::Plaintext) {
            std::string storage;
            tree.text(replace_nulls(text, storage));
        }
        else tree.raw_text(text);
    }

    void parse_end_tag() {
        pos += 2; // "</"
        if (pos == src.size()) return append_text("</");
        if (src[pos] == '>') { ++pos; return; }
        if (!is_ascii_alpha(src[pos])) return bogus_comment(0);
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
        if (!xml) return tree.end_tag(tag);
        for (size_t i = open.size(); i-- > 1;)
            if ((open[i]->names && !open[i]->names->local.empty() ? open[i]->names->local : open[i]->tag) == raw_tag) return open.resize(i);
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

size_t scan_text_run(std::string_view text, bool wide, bool& special) {
    if (wide) return text_run(text, special);
    return text_run_scalar(text.data(), text.size(), special);
}

#ifdef BRWSR_TEST_TOKENIZER
void tokenize_for_test(std::string_view html) {
    Document doc;
    HtmlParser parser{doc, html};
    parser.tokens_only = true;
    parser.run();
}
#endif

std::unique_ptr<Document> parse_html(std::string_view html, bool scripting) {
    auto doc = std::make_unique<Document>();
    doc->quirks = true; // until a doctype says otherwise
    HtmlParser parser{.doc = *doc, .src = html, .scripting = scripting, .places = true};
    parser.tree.start_document();
    parser.run();
    parser.tree.end();
    return doc;
}

struct DocumentParser::State {
    HtmlParser parser;
};

DocumentParser::DocumentParser(Document& doc, std::string html, bool scripting)
    : _state(new State{{.doc = doc, .src = {}, .scripting = scripting}}), _text(std::move(html)) {
    doc.quirks = !doc.is_srcdoc; // until a doctype says otherwise
    _state->parser.stops = _state->parser.places = true;
    _state->parser.tree.noting = true;
    _state->parser.tree.start_document();
}

DocumentParser::~DocumentParser() = default;

bool DocumentParser::read(size_t end) {
    HtmlParser& p = _state->parser;
    p.tree.resume();
    p.src = std::string_view(_text).substr(0, end);
    p.pos = _pos;
    p.partial = end < _text.size() || takes_text();
    p.tree.met_custom = false;
    const bool stopped = p.run();
    _pos = p.pos;
    if (!stopped && !p.partial && !_done) {
        _done = true;
        p.tree.end();
    }
    p.tree.hold();
    return stopped;
}

ParsedNodes DocumentParser::take_added() { return _state->parser.tree.take_added(); }

bool DocumentParser::next() { return !_done && read(_text.size()); }

void DocumentParser::write(std::string_view text) {
    if (!takes_text()) return;
    _state->parser.src = _text;
    _state->parser.add_written(place(), text.size());
    _text.insert(place(), text.data(), text.size());
}

bool DocumentParser::next_written() { return !_done && read(place()); }

void parse_html_fragment(Document& doc, Node* container, std::string_view html, const Node* context, bool scripting) {
    if (!container) return;
    container->clear_children();
    HtmlParser parser{.doc = doc, .src = html, .scripting = scripting};
    parser.read_text(parser.tree.start_fragment(container, context ? context : container), {});
    parser.run();
    parser.tree.end();
    mark_children_mutated(&doc, container);
}

// Namespaces in XML 1.0: the declarations in the markup tell the namespaces of its names
static void resolve_xml_names(Node* root, bool dom) {
    std::vector<std::pair<Node*, std::string>> work{{root, {}}}; // and the default of the place
    while (!work.empty()) {
        auto [n, uri] = std::move(work.back());
        work.pop_back();
        if (n->is_element() && n != root) {
            if (const std::string* own = n->find_attr_lower("xmlns")) uri = *own;
            const std::string name = n->names && !n->names->local.empty() ? n->names->local : n->tag;
            const size_t colon = name.find(':');
            const std::string_view of = colon == std::string::npos ? uri : n->declared_namespace(std::string_view(name).substr(0, colon));
            if (colon == std::string::npos ? dom || !of.empty() : !of.empty()) n->set_name(name, of);
            else if (dom) n->ns = Node::Ns::Other;
            for (const auto& [key, value] : n->attrs) {
                const std::string shown(n->attr_name(key));
                const size_t at = shown.find(':');
                const std::string_view in = shown == "xmlns" ? kXmlnsNs : at == std::string::npos ? std::string_view() : n->declared_namespace(std::string_view(shown).substr(0, at));
                if (!in.empty() || n->names) n->set_attr_name(shown, in);
            }
        }
        for (const auto& child : n->children) work.emplace_back(child.get(), uri);
    }
}

void parse_xml(Document& doc, Node* container, std::string_view xml, bool dom) {
    HtmlParser parser{.doc = doc, .src = xml, .xml = true};
    parser.open.push_back(container);
    parser.run();
    resolve_xml_names(container, dom);
}

} // namespace brwsr
