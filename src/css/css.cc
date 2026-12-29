// CSS3 stylesheet parser, selector matcher, and querySelector implementation
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "css/css.h"
#include "core/str.h"

namespace brwsr {

namespace {

std::string strip_comments(std::string_view css) {
    std::string out;
    out.reserve(css.size());
    size_t i = 0, n = css.size();
    while (i < n) {
        if (i + 1 < n && css[i] == '/' && css[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(css[i] == '*' && css[i + 1] == '/')) ++i;
            i = (i + 1 < n) ? (i + 2) : n;
            continue;
        }
        out.push_back(css[i++]);
    }
    return out;
}

bool parse_simple_selector(std::string_view s, size_t& pos, SimpleSelector& out) {
    size_t n = s.size();
    bool any = false;

    if (pos < n && (is_ascii_alpha(s[pos]) || s[pos] == '*' || s[pos] == '_' || s[pos] == '-')) {
        size_t start = pos;
        while (pos < n && (is_ascii_alpha(s[pos]) || is_ascii_digit(s[pos]) || s[pos] == '-' || s[pos] == '_' || s[pos] == '*')) ++pos;
        out.tag = ascii_lower(s.substr(start, pos - start));
        any = true;
    }

    while (pos < n) {
        char c = s[pos];
        if (c == '#') {
            ++pos;
            size_t start = pos;
            while (pos < n && (is_ascii_alpha(s[pos]) || is_ascii_digit(s[pos]) || s[pos] == '-' || s[pos] == '_')) ++pos;
            out.id = std::string(s.substr(start, pos - start));
            any = true;
        } else if (c == '.') {
            ++pos;
            size_t start = pos;
            while (pos < n && (is_ascii_alpha(s[pos]) || is_ascii_digit(s[pos]) || s[pos] == '-' || s[pos] == '_')) ++pos;
            out.classes.emplace_back(s.substr(start, pos - start));
            any = true;
        } else if (c == '[') {
            ++pos;
            while (pos < n && is_ascii_space(s[pos])) ++pos;
            size_t ns = pos;
            while (pos < n && !is_ascii_space(s[pos]) && s[pos] != '=' && s[pos] != '~' && s[pos] != '^' && s[pos] != '$' && s[pos] != '*' && s[pos] != ']') ++pos;
            AttrMatcher am;
            am.name = ascii_lower(s.substr(ns, pos - ns));
            while (pos < n && is_ascii_space(s[pos])) ++pos;
            if (pos < n && s[pos] != ']') {
                if (s[pos] == '=') { am.op = AttrMatcher::Op::Equals; ++pos; }
                else if (pos + 1 < n && s[pos + 1] == '=') {
                    if (s[pos] == '~') am.op = AttrMatcher::Op::Includes;
                    else if (s[pos] == '^') am.op = AttrMatcher::Op::Prefix;
                    else if (s[pos] == '$') am.op = AttrMatcher::Op::Suffix;
                    else if (s[pos] == '*') am.op = AttrMatcher::Op::Substring;
                    pos += 2;
                }
                while (pos < n && is_ascii_space(s[pos])) ++pos;
                if (pos < n && (s[pos] == '"' || s[pos] == '\'')) {
                    char q = s[pos++];
                    size_t vs = pos;
                    while (pos < n && s[pos] != q) ++pos;
                    am.value = std::string(s.substr(vs, pos - vs));
                    if (pos < n) ++pos;
                } else {
                    size_t vs = pos;
                    while (pos < n && !is_ascii_space(s[pos]) && s[pos] != ']') ++pos;
                    am.value = std::string(s.substr(vs, pos - vs));
                }
            }
            size_t close = s.find(']', pos);
            pos = (close == std::string_view::npos) ? n : (close + 1);
            if (!am.name.empty()) out.attrs.push_back(std::move(am));
            any = true;
        } else if (c == ':') {
            ++pos;
            if (pos < n && s[pos] == ':') ++pos; // ::before/::after
            size_t ps = pos;
            while (pos < n && (is_ascii_alpha(s[pos]) || is_ascii_digit(s[pos]) || s[pos] == '-' || s[pos] == '_')) ++pos;
            if (pos < n && s[pos] == '(') {
                int depth = 1;
                ++pos;
                while (pos < n && depth > 0) {
                    if (s[pos] == '(') ++depth;
                    else if (s[pos] == ')') --depth;
                    ++pos;
                }
            }
            out.pseudos.push_back(ascii_lower(s.substr(ps, pos - ps)));
            any = true;
        } else {
            break;
        }
    }
    return any;
}

ComplexSelector parse_complex_selector(std::string_view raw) {
    ComplexSelector cs;
    std::string_view s = trim_view(raw);
    size_t pos = 0, n = s.size();
    while (pos < n) {
        SimpleSelector ss;
        if (!parse_simple_selector(s, pos, ss)) break;
        if (!ss.id.empty()) ++cs.specificity.a;
        cs.specificity.b += static_cast<uint16_t>(ss.classes.size() + ss.attrs.size() + ss.pseudos.size());
        if (!ss.tag.empty() && ss.tag != "*") ++cs.specificity.c;
        cs.parts.push_back(std::move(ss));

        bool saw_ws = false;
        while (pos < n && is_ascii_space(s[pos])) { saw_ws = true; ++pos; }
        if (pos >= n) break;
        Combinator comb = Combinator::None;
        if (s[pos] == '>') { comb = Combinator::Child; ++pos; }
        else if (s[pos] == '+') { comb = Combinator::Adjacent; ++pos; }
        else if (s[pos] == '~') { comb = Combinator::Sibling; ++pos; }
        else if (saw_ws) comb = Combinator::Descendant;
        else break;
        while (pos < n && is_ascii_space(s[pos])) ++pos;
        if (pos < n) cs.combinators.push_back(comb);
    }
    return cs;
}

bool eval_media_query(std::string_view mq, float vw, float vh) {
    std::string low = ascii_lower(trim_view(mq));
    if (low.empty() || low == "all" || low == "screen") return true;
    if (low == "print") return false;

    // Check (min-width: Xpx) and (max-width: Xpx) clauses
    size_t pos = 0;
    while ((pos = low.find('(', pos)) != std::string::npos) {
        size_t end = low.find(')', pos);
        if (end == std::string::npos) break;
        std::string_view cond = std::string_view(low).substr(pos + 1, end - pos - 1);
        size_t colon = cond.find(':');
        if (colon != std::string_view::npos) {
            std::string_view feat = trim_view(cond.substr(0, colon));
            std::string_view val = trim_view(cond.substr(colon + 1));
            float px = 0.0f;
            if (parse_float(val, px)) {
                if (val.find("rem") != std::string_view::npos || val.find("em") != std::string_view::npos) px *= 16.0f;
                if (feat == "min-width" && vw < px) return false;
                if (feat == "max-width" && vw > px) return false;
                if (feat == "min-height" && vh < px) return false;
                if (feat == "max-height" && vh > px) return false;
            }
        }
        pos = end + 1;
    }
    return true;
}

void parse_rules_into(std::string_view s, Stylesheet& sheet, uint32_t& order, float vw, float vh) {
    size_t i = 0, n = s.size();
    while (i < n) {
        while (i < n && is_ascii_space(s[i])) ++i;
        if (i >= n) break;

        if (s[i] == '@') {
            size_t start = i;
            while (i < n && s[i] != '{' && s[i] != ';') ++i;
            if (i >= n) break;
            if (s[i] == ';') { ++i; continue; } // @import / @charset
            std::string_view prelude = trim_view(s.substr(start, i - start));
            ++i; // '{'
            size_t body_start = i;
            int depth = 1;
            while (i < n && depth > 0) {
                if (s[i] == '{') ++depth;
                else if (s[i] == '}') --depth;
                ++i;
            }
            std::string_view body = s.substr(body_start, (i > body_start ? i - body_start - 1 : 0));
            if (ascii_istarts_with(prelude, "@media")) {
                if (eval_media_query(prelude.substr(6), vw, vh))
                    parse_rules_into(body, sheet, order, vw, vh);
            }
            continue;
        }

        size_t sel_start = i;
        while (i < n && s[i] != '{' && s[i] != '}') ++i;
        if (i >= n || s[i] == '}') { if (i < n) ++i; continue; }
        std::string_view sel_text = s.substr(sel_start, i - sel_start);
        ++i; // '{'
        size_t body_start = i;
        int depth = 1;
        while (i < n && depth > 0) {
            if (s[i] == '{') ++depth;
            else if (s[i] == '}') --depth;
            ++i;
        }
        std::string_view decl_text = s.substr(body_start, (i > body_start ? i - body_start - 1 : 0));

        StyleRule rule;
        rule.selectors = parse_selector_list(sel_text);
        rule.declarations = parse_inline_style(decl_text);
        rule.order = order++;
        if (!rule.selectors.empty() && !rule.declarations.empty())
            sheet.rules.push_back(std::move(rule));
    }
}

bool match_simple(const Node* node, const SimpleSelector& ss) {
    if (!node || !node->is_element()) return false;
    if (!ss.tag.empty() && ss.tag != "*" && node->tag != ss.tag) return false;
    if (!ss.id.empty() && node->id_attr() != ss.id) return false;
    for (const auto& cls : ss.classes)
        if (!node->has_class(cls)) return false;

    for (const auto& am : ss.attrs) {
        if (!node->has_attr(am.name)) return false;
        std::string_view val = node->attr(am.name);
        switch (am.op) {
        case AttrMatcher::Op::Exists: break;
        case AttrMatcher::Op::Equals:
            if (val != am.value) return false;
            break;
        case AttrMatcher::Op::Includes: {
            bool found = false;
            for (auto w : split_ws(val))
                if (w == am.value) { found = true; break; }
            if (!found) return false;
            break;
        }
        case AttrMatcher::Op::Prefix:
            if (am.value.empty() || val.size() < am.value.size() || val.substr(0, am.value.size()) != am.value) return false;
            break;
        case AttrMatcher::Op::Suffix:
            if (am.value.empty() || val.size() < am.value.size() || val.substr(val.size() - am.value.size()) != am.value) return false;
            break;
        case AttrMatcher::Op::Substring:
            if (am.value.empty() || val.find(am.value) == std::string_view::npos) return false;
            break;
        }
    }

    for (const auto& p : ss.pseudos) {
        if (p == "hover") { if (!node->hovered) return false; }
        else if (p == "active") { if (!node->active) return false; }
        else if (p == "focus") { if (!node->focused) return false; }
        else if (p == "root") { if (node->tag != "html") return false; }
        else if (p == "first-child") { if (node->prev_element_sibling() != nullptr) return false; }
        else if (p == "last-child") { if (node->next_element_sibling() != nullptr) return false; }
        else if (p == "link" || p == "any-link") { if (node->tag != "a" || !node->has_attr("href")) return false; }
        else if (p.rfind("not(", 0) == 0 && p.back() == ')') {
            auto inner = parse_selector_list(std::string_view(p).substr(4, p.size() - 5));
            if (matches_selector_list(node, inner)) return false;
        } else if (p.rfind("nth-child(", 0) == 0 && p.back() == ')') {
            int idx = 1;
            for (const Node* sib = node->prev_element_sibling(); sib; sib = sib->prev_element_sibling()) ++idx;
            std::string_view arg = trim_view(std::string_view(p).substr(10, p.size() - 11));
            if (arg == "odd") { if ((idx % 2) == 0) return false; }
            else if (arg == "even") { if ((idx % 2) != 0) return false; }
            else {
                int target = 0;
                if (!parse_int(arg, target) || idx != target) return false;
            }
        } else {
            return false; // unsupported pseudo-class/element does not match element directly
        }
    }
    return true;
}

bool match_from(const Node* node, const ComplexSelector& sel, size_t idx) {
    if (!match_simple(node, sel.parts[idx])) return false;
    if (idx == 0) return true;

    Combinator comb = sel.combinators[idx - 1];
    switch (comb) {
    case Combinator::Child:
        return node->parent && match_from(node->parent, sel, idx - 1);
    case Combinator::Descendant:
        for (const Node* p = node->parent; p; p = p->parent)
            if (match_from(p, sel, idx - 1)) return true;
        return false;
    case Combinator::Adjacent:
        return node->prev_element_sibling() && match_from(node->prev_element_sibling(), sel, idx - 1);
    case Combinator::Sibling:
        for (const Node* s = node->prev_element_sibling(); s; s = s->prev_element_sibling())
            if (match_from(s, sel, idx - 1)) return true;
        return false;
    case Combinator::None:
        return false;
    }
    return false;
}

void qsa_rec(Node* n, const std::vector<ComplexSelector>& sels, std::vector<Node*>& out, bool first_only) {
    if (!n) return;
    if (n->is_element() && matches_selector_list(n, sels)) {
        out.push_back(n);
        if (first_only) return;
    }
    for (const auto& ch : n->children) {
        qsa_rec(ch.get(), sels, out, first_only);
        if (first_only && !out.empty()) return;
    }
}

} // namespace

std::vector<ComplexSelector> parse_selector_list(std::string_view input) {
    std::vector<ComplexSelector> out;
    size_t i = 0, n = input.size(), start = 0;
    int paren = 0, brack = 0;
    while (i <= n) {
        if (i < n) {
            if (input[i] == '(') ++paren;
            else if (input[i] == ')') --paren;
            else if (input[i] == '[') ++brack;
            else if (input[i] == ']') --brack;
        }
        if (i == n || (input[i] == ',' && paren == 0 && brack == 0)) {
            auto cs = parse_complex_selector(input.substr(start, i - start));
            if (!cs.parts.empty()) out.push_back(std::move(cs));
            start = i + 1;
        }
        ++i;
    }
    return out;
}

std::vector<Declaration> parse_inline_style(std::string_view decls) {
    std::vector<Declaration> out;
    size_t i = 0, n = decls.size();
    while (i < n) {
        size_t semi = i;
        int paren = 0;
        char quote = 0;
        while (semi < n) {
            char c = decls[semi];
            if (quote) {
                if (c == quote) quote = 0;
            } else {
                if (c == '"' || c == '\'') quote = c;
                else if (c == '(') ++paren;
                else if (c == ')' && paren > 0) --paren;
                else if (c == ';' && paren == 0) break;
            }
            ++semi;
        }
        std::string_view item = trim_view(decls.substr(i, semi - i));
        i = (semi < n) ? (semi + 1) : n;
        size_t colon = item.find(':');
        if (colon == std::string_view::npos) continue;
        std::string prop = trim(item.substr(0, colon));
        if (!(prop.size() >= 2 && prop[0] == '-' && prop[1] == '-'))
            prop = ascii_lower(prop);
        std::string_view val = trim_view(item.substr(colon + 1));
        bool imp = false;
        if (val.size() >= 10) {
            std::string_view tail = val.substr(val.size() - 10);
            if (ascii_ieq(tail, "!important")) {
                imp = true;
                val = trim_view(val.substr(0, val.size() - 10));
            }
        }
        if (!prop.empty() && !val.empty())
            out.push_back({std::move(prop), std::string(val), imp});
    }
    return out;
}

Stylesheet parse_css(std::string_view css, float viewport_w, float viewport_h) {
    Stylesheet sheet;
    std::string clean = strip_comments(css);
    uint32_t order = 0;
    parse_rules_into(clean, sheet, order, viewport_w, viewport_h);
    return sheet;
}

bool matches_selector(const Node* node, const ComplexSelector& sel) {
    if (sel.parts.empty()) return false;
    return match_from(node, sel, sel.parts.size() - 1);
}

bool matches_selector_list(const Node* node, const std::vector<ComplexSelector>& sels) {
    for (const auto& s : sels)
        if (matches_selector(node, s)) return true;
    return false;
}

Node* query_selector(Node* root, std::string_view selector) {
    auto sels = parse_selector_list(selector);
    if (sels.empty()) return nullptr;
    std::vector<Node*> out;
    qsa_rec(root, sels, out, true);
    return out.empty() ? nullptr : out[0];
}

std::vector<Node*> query_selector_all(Node* root, std::string_view selector) {
    auto sels = parse_selector_list(selector);
    std::vector<Node*> out;
    if (!sels.empty()) qsa_rec(root, sels, out, false);
    return out;
}

} // namespace brwsr
