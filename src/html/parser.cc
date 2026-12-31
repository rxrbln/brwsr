// HTML5 tokenizer and tree builder implementation
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "html/parser.h"
#include "core/str.h"

#include <algorithm>
#include <vector>

namespace brwsr {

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

uint32_t lookup_named_entity(std::string_view name) {
    struct Ent { std::string_view name; uint32_t cp; };
    // Sorted in strict ASCII lexicographical order for O(log N) binary search
    static constexpr Ent kEnt[] = {
        {"Auml", 0x00C4}, {"Ouml", 0x00D6}, {"Uuml", 0x00DC},
        {"amp", '&'}, {"apos", '\''}, {"asymp", 0x2248}, {"auml", 0x00E4},
        {"bull", 0x2022},
        {"cent", 0x00A2}, {"check", 0x2713}, {"copy", 0x00A9}, {"cross", 0x2717},
        {"darr", 0x2193}, {"deg", 0x00B0}, {"divide", 0x00F7},
        {"emsp", 0x2003}, {"ensp", 0x2002}, {"euro", 0x20AC},
        {"frac12", 0x00BD}, {"frac14", 0x00BC}, {"frac34", 0x00BE},
        {"ge", 0x2265}, {"gt", '>'},
        {"hairsp", 0x200A}, {"hellip", 0x2026},
        {"iexcl", 0x00A1}, {"infin", 0x221E}, {"iquest", 0x00BF},
        {"laquo", 0x00AB}, {"larr", 0x2190}, {"ldquo", 0x201C}, {"le", 0x2264},
        {"lrm", 0x200E}, {"lsquo", 0x2018}, {"lt", '<'},
        {"mdash", 0x2014}, {"micro", 0x00B5}, {"middot", 0x00B7}, {"minus", 0x2212},
        {"nbsp", 0x00A0}, {"ndash", 0x2013}, {"ne", 0x2260},
        {"ouml", 0x00F6},
        {"para", 0x00B6}, {"plusmn", 0x00B1}, {"pound", 0x00A3},
        {"quot", '"'},
        {"raquo", 0x00BB}, {"rarr", 0x2192}, {"rdquo", 0x201D}, {"reg", 0x00AE},
        {"rlm", 0x200F}, {"rsquo", 0x2019},
        {"sect", 0x00A7}, {"shy", 0x00AD}, {"star", 0x2605},
        {"sup1", 0x00B9}, {"sup2", 0x00B2}, {"sup3", 0x00B3}, {"szlig", 0x00DF},
        {"thinsp", 0x2009}, {"times", 0x00D7}, {"trade", 0x2122},
        {"uarr", 0x2191}, {"uuml", 0x00FC},
        {"yen", 0x00A5},
        {"zwj", 0x200D}, {"zwnj", 0x200C},
    };
    constexpr auto is_sorted = []() constexpr {
        for (size_t i = 1; i < sizeof(kEnt) / sizeof(kEnt[0]); ++i) {
            if (!(kEnt[i - 1].name < kEnt[i].name)) return false;
        }
        return true;
    };
    static_assert(is_sorted(), "kEnt must be sorted in ascending ASCII order");

    size_t lo = 0, hi = sizeof(kEnt) / sizeof(kEnt[0]);
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (kEnt[mid].name < name) lo = mid + 1;
        else hi = mid;
    }
    if (lo < sizeof(kEnt) / sizeof(kEnt[0]) && kEnt[lo].name == name) return kEnt[lo].cp;
    return 0;
}

void merge_attributes(Node* into, const Node& from) {
    for (const auto& kv : from.attrs)
        if (!into->has_attr_lower(kv.first)) into->set_attr(kv.first, kv.second);
}

struct HtmlParser {
    Document& doc;
    std::string_view src;
    size_t pos = 0;
    std::vector<Node*> stack;
    bool fragment = false; // for innerHTML and its like: scripts never run
    std::unique_ptr<Node> late_html{}, late_body{}; // tags inside other content: only their attributes count

    void parse_into(Node* container) {
        stack.clear();
        stack.push_back(container);

        while (pos < src.size()) {
            if (src[pos] == '<') {
                if (pos + 4 <= src.size() && src.substr(pos, 4) == "<!--") {
                    parse_comment();
                } else if (pos + 2 <= src.size() && src[pos + 1] == '!') {
                    skip_decl();
                } else if (pos + 2 <= src.size() && src[pos + 1] == '?') {
                    skip_pi();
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
                size_t lt = src.find('<', pos);
                pos = (lt == std::string_view::npos) ? src.size() : lt;
                std::string_view raw_txt = src.substr(start, pos - start);
                if (raw_txt.find('&') == std::string_view::npos) {
                    append_text(raw_txt);
                } else {
                    append_text(decode_html_entities(raw_txt));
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
        if (stack.size() > 1 && stack.back()->tag == "head" && !is_blank(txt)) stack.pop_back();
        Node* cur = current_target();
        if (!cur->children.empty() && cur->children.back()->is_text()) {
            cur->children.back()->text.append(txt);
        } else {
            cur->append_child(doc.create_text(txt));
        }
    }

    void parse_comment() {
        pos += 4;
        size_t end = src.find("-->", pos);
        size_t cend = (end == std::string_view::npos) ? src.size() : end;
        if (!stack.empty()) {
            current_target()->append_child(doc.create_comment(src.substr(pos, cend - pos)));
        }
        pos = (end == std::string_view::npos) ? src.size() : (end + 3);
    }

    void skip_decl() {
        size_t end = src.find('>', pos);
        pos = (end == std::string_view::npos) ? src.size() : (end + 1);
    }

    void skip_pi() {
        // HTML5 §13.2.5.42 Bogus comment state: `<?...>` emits a Comment node with data `?...`
        ++pos; // '<'
        size_t start = pos;
        size_t end = src.find('>', pos);
        size_t cend = (end == std::string_view::npos) ? src.size() : end;
        if (!stack.empty()) {
            current_target()->append_child(doc.create_comment(src.substr(start, cend - start)));
        }
        pos = (end == std::string_view::npos) ? src.size() : (end + 1);
    }

    void skip_ws() {
        while (pos < src.size() && is_ascii_space(src[pos])) ++pos;
    }

    void parse_start_tag() {
        ++pos; // '<'
        size_t name_start = pos;
        while (pos < src.size() && !is_ascii_space(src[pos]) && src[pos] != '>' && src[pos] != '/') ++pos;
        auto elem = doc.create_element(src.substr(name_start, pos - name_start));
        std::string_view tag = elem->tag;
        bool self_closing = false;

        while (pos < src.size()) {
            skip_ws();
            if (pos >= src.size()) break;
            if (src[pos] == '>') { ++pos; break; }
            if (src[pos] == '/' && pos + 1 < src.size() && src[pos + 1] == '>') {
                self_closing = true;
                pos += 2;
                break;
            }
            if (src[pos] == '/') { ++pos; continue; }

            size_t ak_start = pos;
            while (pos < src.size() && !is_ascii_space(src[pos]) && src[pos] != '=' && src[pos] != '>' && src[pos] != '/') ++pos;
            std::string_view akey = src.substr(ak_start, pos - ak_start);
            skip_ws();
            std::string_view aval_view;
            std::string aval_owned;
            if (pos < src.size() && src[pos] == '=') {
                ++pos;
                skip_ws();
                std::string_view raw_v;
                if (pos < src.size() && (src[pos] == '"' || src[pos] == '\'')) {
                    char q = src[pos++];
                    size_t vs = pos;
                    size_t qe = src.find(q, pos);
                    if (qe == std::string_view::npos) {
                        raw_v = src.substr(vs);
                        pos = src.size();
                    } else {
                        raw_v = src.substr(vs, qe - vs);
                        pos = qe + 1;
                    }
                } else {
                    size_t vs = pos;
                    while (pos < src.size() && !is_ascii_space(src[pos]) && src[pos] != '>') ++pos;
                    raw_v = src.substr(vs, pos - vs);
                }
                if (raw_v.find('&') == std::string_view::npos) {
                    aval_view = raw_v;
                } else {
                    aval_owned = decode_html_entities(raw_v);
                    aval_view = aval_owned;
                }
            }
            if (!akey.empty()) elem->append_attr_initial(akey, aval_view);
        }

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

        elem->script_started = fragment || (tag == "script" && std::any_of(stack.begin(), stack.end(), [](const Node* n) { return n->tag == "noscript"; }));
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
        while (pos < src.size()) {
            size_t lt = src.find('<', pos);
            if (lt == std::string_view::npos) {
                pos = src.size();
                break;
            }
            pos = lt;
            if (cplen > 0 && pos + cplen < src.size() &&
                ascii_ieq(src.substr(pos, cplen), close_sv)) {
                size_t after = pos + cplen;
                if (after < src.size() && (src[after] == '>' || is_ascii_space(src[after]))) {
                    std::string_view content = src.substr(start, pos - start);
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
                    size_t gt = src.find('>', after);
                    pos = (gt == std::string_view::npos) ? src.size() : (gt + 1);
                    return;
                }
            }
            ++pos;
        }
        if (pos > start) elem->append_child(doc.create_text(src.substr(start, pos - start)));
    }

    void parse_end_tag() {
        pos += 2; // "</"
        size_t ns = pos;
        while (pos < src.size() && !is_ascii_space(src[pos]) && src[pos] != '>') ++pos;
        std::string_view raw_tag = src.substr(ns, pos - ns);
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
        size_t gt = src.find('>', pos);
        pos = (gt == std::string_view::npos) ? src.size() : (gt + 1);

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
    auto is_filler = [](const Node* n) { return n->type == NodeType::Comment || (n->is_text() && is_blank(n->text)); };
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
        if (n->type == NodeType::Comment) {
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

} // namespace

std::string decode_html_entities(std::string_view input) {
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
        // Cap ';' search window to max entity length (32 chars) to eliminate O(L^2) on bare '&'
        size_t limit = std::min(n, i + 33);
        size_t semi = std::string_view::npos;
        for (size_t k = i + 1; k < limit; ++k) {
            char c = input[k];
            if (c == ';') { semi = k; break; }
            if (c == '&' || c == '<' || is_ascii_space(c)) break;
        }
        if (semi == std::string_view::npos || semi - i > 16) {
            out.push_back(input[i++]);
            continue;
        }
        std::string_view body = input.substr(i + 1, semi - i - 1);
        uint32_t cp = 0;
        if (!body.empty() && body[0] == '#') {
            if (body.size() >= 2 && (body[1] == 'x' || body[1] == 'X')) {
                for (size_t k = 2; k < body.size(); ++k) {
                    int hv = hex_val(body[k]);
                    if (hv < 0) { cp = 0; break; }
                    cp = (cp << 4) | static_cast<uint32_t>(hv);
                }
            } else {
                for (size_t k = 1; k < body.size(); ++k) {
                    if (!is_ascii_digit(body[k])) { cp = 0; break; }
                    cp = cp * 10 + static_cast<uint32_t>(body[k] - '0');
                }
            }
        } else {
            cp = lookup_named_entity(body);
        }

        if (cp != 0 && cp <= 0x10FFFFu) {
            append_utf8(out, cp);
            i = semi + 1;
        } else {
            out.push_back(input[i++]);
        }
    }
    return out;
}

std::unique_ptr<Document> parse_html(std::string_view html) {
    auto doc = std::make_unique<Document>();
    HtmlParser parser{*doc, html, 0, {}};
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
    HtmlParser parser{doc, html, 0, {}};
    parser.fragment = true;
    parser.parse_into(container);
    mark_dom_mutated(&doc, container, true, true);
}

} // namespace brwsr
