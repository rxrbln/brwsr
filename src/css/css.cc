// CSS3/4 stylesheet parser (escapes, @layer, @supports, @media L4, :is/:where/:not)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "css/css.h"
#include "core/str.h"

#include <algorithm>

namespace brwsr {

namespace {

std::string strip_comments(std::string_view css) {
    std::string out;
    out.reserve(css.size());
    size_t i = 0, n = css.size();
    char quote = 0;
    while (i < n) {
        if (quote) {
            char c = css[i++];
            out.push_back(c);
            if (c == '\\' && i < n) out.push_back(css[i++]);
            else if (c == quote) quote = 0;
            continue;
        }
        if (css[i] == '\\' && i + 1 < n) {
            out.push_back(css[i++]);
            out.push_back(css[i++]);
            continue;
        }
        if (css[i] == '"' || css[i] == '\'') {
            quote = css[i];
            out.push_back(css[i++]);
            continue;
        }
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

// Reads a CSS identifier supporting backslash escapes (\:, \[, \], \/, \2c , etc.) for Tailwind/modern CSS
std::string read_css_ident(std::string_view s, size_t& pos) {
    std::string out;
    size_t n = s.size();
    while (pos < n) {
        char c = s[pos];
        if (c == '\\' && pos + 1 < n) {
            ++pos;
            if (is_ascii_hex(s[pos])) {
                uint32_t cp = 0;
                int digits = 0;
                while (pos < n && digits < 6 && is_ascii_hex(s[pos])) {
                    cp = (cp << 4) | static_cast<uint32_t>(hex_val(s[pos++]));
                    ++digits;
                }
                if (pos < n && is_ascii_space(s[pos])) ++pos;
                if (cp > 0 && cp <= 0x10FFFFu) append_utf8(out, cp);
            } else {
                out.push_back(s[pos++]);
            }
            continue;
        }
        if (is_ascii_alpha(c) || is_ascii_digit(c) || c == '-' || c == '_' || static_cast<uint8_t>(c) >= 0x80u) {
            out.push_back(c);
            ++pos;
        } else {
            break;
        }
    }
    return out;
}

bool parse_simple_selector(std::string_view s, size_t& pos, SimpleSelector& out) {
    size_t n = s.size();
    bool any = false;

    if (pos < n && s[pos] == '*') {
        out.tag = "*";
        ++pos;
        any = true;
    } else if (pos < n && (is_ascii_alpha(s[pos]) || s[pos] == '_' || s[pos] == '-' || s[pos] == '\\')) {
        std::string id = read_css_ident(s, pos);
        if (!id.empty()) {
            out.tag = ascii_lower(id);
            any = true;
        }
    }

    while (pos < n) {
        char c = s[pos];
        if (c == '#') {
            ++pos;
            std::string id = read_css_ident(s, pos);
            if (!id.empty()) { out.id = std::move(id); any = true; }
            else break;
        } else if (c == '.') {
            ++pos;
            std::string cls = read_css_ident(s, pos);
            if (!cls.empty()) { out.classes.push_back(std::move(cls)); any = true; }
            else break;
        } else if (c == '[') {
            ++pos;
            while (pos < n && is_ascii_space(s[pos])) ++pos;
            AttrMatcher am;
            am.name = ascii_lower(read_css_ident(s, pos));
            while (pos < n && is_ascii_space(s[pos])) ++pos;
            if (pos < n && s[pos] != ']') {
                if (s[pos] == '=') { am.op = AttrMatcher::Op::Equals; ++pos; }
                else if (pos + 1 < n && s[pos + 1] == '=') {
                    if (s[pos] == '~') am.op = AttrMatcher::Op::Includes;
                    else if (s[pos] == '^') am.op = AttrMatcher::Op::Prefix;
                    else if (s[pos] == '$') am.op = AttrMatcher::Op::Suffix;
                    else if (s[pos] == '*') am.op = AttrMatcher::Op::Substring;
                    else if (s[pos] == '|') am.op = AttrMatcher::Op::DashMatch;
                    pos += 2;
                }
                while (pos < n && is_ascii_space(s[pos])) ++pos;
                if (pos < n && (s[pos] == '"' || s[pos] == '\'')) {
                    char q = s[pos++];
                    while (pos < n && s[pos] != q) {
                        if (s[pos] == '\\' && pos + 1 < n) ++pos;
                        am.value.push_back(s[pos++]);
                    }
                    if (pos < n) ++pos;
                } else {
                    size_t vs = pos;
                    while (pos < n && !is_ascii_space(s[pos]) && s[pos] != ']') ++pos;
                    am.value = std::string(s.substr(vs, pos - vs));
                }
                while (pos < n && is_ascii_space(s[pos])) ++pos;
                if (pos < n && (s[pos] == 'i' || s[pos] == 'I')) { am.case_insensitive = true; ++pos; }
            }
            size_t close = s.find(']', pos);
            pos = (close == std::string_view::npos) ? n : (close + 1);
            if (!am.name.empty()) out.attrs.push_back(std::move(am));
            any = true;
        } else if (c == ':') {
            ++pos;
            bool dbl = false;
            if (pos < n && s[pos] == ':') { dbl = true; ++pos; }
            size_t ps = pos;
            while (pos < n && (is_ascii_alpha(s[pos]) || is_ascii_digit(s[pos]) || s[pos] == '-' || s[pos] == '_')) ++pos;
            std::string pname = ascii_lower(s.substr(ps, pos - ps));
            if (pos < n && s[pos] == '(') {
                size_t open = pos++;
                int depth = 1;
                char q = 0;
                while (pos < n && depth > 0) {
                    char ch = s[pos++];
                    if (q) { if (ch == '\\' && pos < n) ++pos; else if (ch == q) q = 0; }
                    else if (ch == '"' || ch == '\'') q = ch;
                    else if (ch == '(') ++depth;
                    else if (ch == ')') --depth;
                }
                pname.append(s.substr(open, pos - open));
            }
            if (dbl || pname == "before" || pname == "after" || pname == "placeholder" ||
                pname == "selection" || pname == "first-line" || pname == "first-letter" || pname == "marker") {
                out.has_pseudo_element = true;
            }
            out.pseudos.push_back(std::move(pname));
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
        uint16_t pseudo_a = 0, pseudo_b = 0, pseudo_c = 0;
        for (const auto& p : ss.pseudos) {
            if (p.rfind("where(", 0) == 0) continue; // :where() has zero specificity
            if ((p.rfind("not(", 0) == 0 || p.rfind("is(", 0) == 0) && p.back() == ')') {
                size_t open = p.find('(');
                auto inner = parse_selector_list(std::string_view(p).substr(open + 1, p.size() - open - 2));
                Specificity best{};
                for (const auto& isel : inner)
                    if (isel.specificity.packed() > best.packed()) best = isel.specificity;
                pseudo_a += best.a; pseudo_b += best.b; pseudo_c += best.c;
                continue;
            }
            ++pseudo_b;
        }
        cs.specificity.a += pseudo_a;
        cs.specificity.b += static_cast<uint16_t>(ss.classes.size() + ss.attrs.size() + pseudo_b);
        cs.specificity.c += pseudo_c;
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
    if (pos < n || cs.combinators.size() + 1 != cs.parts.size()) {
        cs.parts.clear();
        cs.combinators.clear();
    }
    return cs;
}

bool eval_media_clause(std::string_view clause, float vw, float vh) {
    std::string low = ascii_lower(trim_view(clause));
    if (low.empty() || low == "all" || low == "screen") return true;
    bool negate = false;
    if (low.rfind("not ", 0) == 0) { negate = true; low = trim(std::string_view(low).substr(4)); }
    if (low.rfind("only ", 0) == 0) low = trim(std::string_view(low).substr(5));

    // Check media type prefix before first '('
    size_t first_p = low.find('(');
    std::string_view mtype = trim_view(first_p == std::string::npos ? std::string_view(low) : std::string_view(low).substr(0, first_p));
    if (mtype.size() >= 4 && mtype.substr(mtype.size() - 4) == " and")
        mtype = trim_view(mtype.substr(0, mtype.size() - 4));
    bool result = true;
    if (!mtype.empty() && mtype != "all" && mtype != "screen") {
        if (mtype == "print" || mtype == "speech") result = false;
    }

    auto parse_mq_px = [](std::string_view v, float& px) -> bool {
        if (!parse_float(v, px)) return false;
        if (v.find("rem") != std::string_view::npos || v.find("em") != std::string_view::npos) px *= 16.0f;
        return true;
    };

    size_t pos = 0;
    while (result && (pos = low.find('(', pos)) != std::string::npos) {
        int depth = 1;
        size_t end = pos + 1;
        while (end < low.size() && depth > 0) {
            if (low[end] == '(') ++depth;
            else if (low[end] == ')') --depth;
            ++end;
        }
        std::string_view cond = trim_view(std::string_view(low).substr(pos + 1, end - pos - 2));
        pos = end;

        size_t colon = cond.find(':');
        if (colon != std::string_view::npos) {
            std::string_view feat = trim_view(cond.substr(0, colon));
            std::string_view val = trim_view(cond.substr(colon + 1));
            float px = 0.0f;
            if (feat == "min-width") { if (parse_mq_px(val, px) && vw < px) result = false; }
            else if (feat == "max-width") { if (parse_mq_px(val, px) && vw > px) result = false; }
            else if (feat == "min-height") { if (parse_mq_px(val, px) && vh < px) result = false; }
            else if (feat == "max-height") { if (parse_mq_px(val, px) && vh > px) result = false; }
            else if (feat == "prefers-color-scheme") { if (val != "light") result = false; }
            else if (feat == "prefers-contrast") { if (val == "more" || val == "high" || val == "custom") result = false; }
            else if (feat == "forced-colors") { if (val == "active") result = false; }
            else if (feat == "prefers-reduced-motion") { if (val == "reduce") result = false; }
            else if (feat == "hover") { if (val == "none") result = false; }
            else if (feat == "pointer") { if (val == "coarse" || val == "none") result = false; }
            else if (feat == "orientation") {
                bool landscape = vw >= vh;
                if (val == "portrait" && landscape) result = false;
                if (val == "landscape" && !landscape) result = false;
            }
        } else {
            // Media Queries Level 4 range syntax: (width >= 768px), (width < 640px)
            auto check_range = [&](std::string_view op, float& out_v) -> size_t {
                size_t p = cond.find(op);
                if (p == std::string_view::npos) return std::string_view::npos;
                if (!parse_mq_px(trim_view(cond.substr(p + op.size())), out_v)) return std::string_view::npos;
                return p;
            };
            float v = 0;
            size_t p = std::string_view::npos;
            if ((p = check_range(">=", v)) != std::string_view::npos) {
                std::string_view lhs = trim_view(cond.substr(0, p));
                if (lhs == "width" && vw < v) result = false;
                else if (lhs == "height" && vh < v) result = false;
            } else if ((p = check_range("<=", v)) != std::string_view::npos) {
                std::string_view lhs = trim_view(cond.substr(0, p));
                if (lhs == "width" && vw > v) result = false;
                else if (lhs == "height" && vh > v) result = false;
            } else if ((p = check_range(">", v)) != std::string_view::npos) {
                std::string_view lhs = trim_view(cond.substr(0, p));
                if (lhs == "width" && vw <= v) result = false;
                else if (lhs == "height" && vh <= v) result = false;
            } else if ((p = check_range("<", v)) != std::string_view::npos) {
                std::string_view lhs = trim_view(cond.substr(0, p));
                if (lhs == "width" && vw >= v) result = false;
                else if (lhs == "height" && vh >= v) result = false;
            }
        }
    }
    return negate ? !result : result;
}

void parse_rules_into(std::string_view s, Stylesheet& sheet, uint32_t& order, float vw, float vh, int depth = 0) {
    if (depth > 8) return;
    size_t i = 0, n = s.size();
    while (i < n) {
        while (i < n && (is_ascii_space(s[i]) || s[i] == ';')) ++i;
        if (i >= n) break;

        if (s[i] == '@') {
            size_t start = i;
            char q = 0;
            while (i < n) {
                char c = s[i];
                if (q) { if (c == '\\' && i + 1 < n) ++i; else if (c == q) q = 0; }
                else if (c == '\\' && i + 1 < n) ++i;
                else if (c == '"' || c == '\'') q = c;
                else if (c == '{' || c == ';') break;
                ++i;
            }
            if (i >= n) break;
            if (s[i] == ';') { ++i; continue; }
            std::string_view prelude = trim_view(s.substr(start, i - start));
            ++i;
            size_t body_start = i;
            int bd = 1;
            q = 0;
            while (i < n && bd > 0) {
                char c = s[i++];
                if (q) { if (c == '\\' && i < n) ++i; else if (c == q) q = 0; }
                else if (c == '\\' && i < n) ++i;
                else if (c == '"' || c == '\'') q = c;
                else if (c == '{') ++bd;
                else if (c == '}') --bd;
            }
            std::string_view body = s.substr(body_start, (i > body_start ? i - body_start - 1 : 0));
            if (ascii_istarts_with(prelude, "@media")) {
                if (eval_media_query(prelude.substr(6), vw, vh))
                    parse_rules_into(body, sheet, order, vw, vh, depth + 1);
            } else if (ascii_istarts_with(prelude, "@layer") ||
                       ascii_istarts_with(prelude, "@supports") ||
                       ascii_istarts_with(prelude, "@container")) {
                // Unwrap modern @layer / @supports / @container blocks
                parse_rules_into(body, sheet, order, vw, vh, depth + 1);
            }
            continue;
        }

        size_t sel_start = i;
        char q = 0;
        while (i < n) {
            char c = s[i];
            if (q) { if (c == '\\' && i + 1 < n) ++i; else if (c == q) q = 0; }
            else if (c == '\\' && i + 1 < n) ++i;
            else if (c == '"' || c == '\'') q = c;
            else if (c == '{' || c == '}') break;
            ++i;
        }
        if (i >= n || s[i] == '}') { if (i < n) ++i; continue; }
        std::string_view sel_text = s.substr(sel_start, i - sel_start);
        ++i;
        size_t body_start = i;
        int bd = 1;
        q = 0;
        while (i < n && bd > 0) {
            char c = s[i++];
            if (q) { if (c == '\\' && i < n) ++i; else if (c == q) q = 0; }
            else if (c == '\\' && i < n) ++i;
            else if (c == '"' || c == '\'') q = c;
            else if (c == '{') ++bd;
            else if (c == '}') --bd;
        }
        std::string_view decl_text = s.substr(body_start, (i > body_start ? i - body_start - 1 : 0));

        // Filter out nested sub-blocks inside declarations cleanly (basic CSS Nesting support)
        std::string flat_decls;
        std::vector<std::pair<std::string, std::string>> nested_rules;
        if (decl_text.find('{') == std::string_view::npos) {
            flat_decls = std::string(decl_text);
        } else {
            size_t p = 0, dn = decl_text.size();
            while (p < dn) {
                while (p < dn && (is_ascii_space(decl_text[p]) || decl_text[p] == ';')) ++p;
                if (p >= dn) break;
                size_t seg_s = p;
                int par = 0;
                char nq = 0;
                while (p < dn) {
                    char c = decl_text[p];
                    if (nq) { if (c == '\\' && p + 1 < dn) ++p; else if (c == nq) nq = 0; }
                    else if (c == '\\' && p + 1 < dn) ++p;
                    else if (c == '"' || c == '\'') nq = c;
                    else if (c == '(') ++par;
                    else if (c == ')' && par > 0) --par;
                    else if (par == 0 && (c == ';' || c == '{')) break;
                    ++p;
                }
                if (p < dn && decl_text[p] == '{') {
                    std::string_view nsel = trim_view(decl_text.substr(seg_s, p - seg_s));
                    ++p;
                    size_t nb_s = p;
                    int nbd = 1;
                    char bq = 0;
                    while (p < dn && nbd > 0) {
                        char c = decl_text[p++];
                        if (bq) { if (c == '\\' && p < dn) ++p; else if (c == bq) bq = 0; }
                        else if (c == '\\' && p < dn) ++p;
                        else if (c == '"' || c == '\'') bq = c;
                        else if (c == '{') ++nbd;
                        else if (c == '}') --nbd;
                    }
                    std::string_view nbody = decl_text.substr(nb_s, (p > nb_s ? p - nb_s - 1 : 0));
                    if (!nsel.empty() && nsel[0] != '@') {
                        std::string parent_s = trim(sel_text);
                        std::string sub(nsel);
                        if (sub.find('&') != std::string::npos) {
                            std::string rep;
                            for (char ch : sub) {
                                if (ch == '&') rep += parent_s;
                                else rep.push_back(ch);
                            }
                            nested_rules.emplace_back(std::move(rep), std::string(nbody));
                        } else {
                            nested_rules.emplace_back(parent_s + " " + sub, std::string(nbody));
                        }
                    } else if (ascii_istarts_with(nsel, "@media") && eval_media_query(nsel.substr(6), vw, vh)) {
                        flat_decls.append(nbody);
                        flat_decls.push_back(';');
                    }
                } else {
                    flat_decls.append(decl_text.substr(seg_s, p - seg_s));
                    flat_decls.push_back(';');
                    if (p < dn) ++p;
                }
            }
        }

        StyleRule rule;
        rule.selectors = parse_selector_list(sel_text);
        rule.declarations = parse_inline_style(flat_decls);
        rule.order = order++;
        if (!rule.selectors.empty() && !rule.declarations.empty())
            sheet.rules.push_back(std::move(rule));

        for (const auto& nr : nested_rules) {
            StyleRule nrule;
            nrule.selectors = parse_selector_list(nr.first);
            nrule.declarations = parse_inline_style(nr.second);
            nrule.order = order++;
            if (!nrule.selectors.empty() && !nrule.declarations.empty())
                sheet.rules.push_back(std::move(nrule));
        }
    }
}

bool eval_an_plus_b(std::string_view expr, int idx) {
    std::string s = ascii_lower(trim_view(expr));
    if (s == "odd") return (idx % 2) == 1;
    if (s == "even") return (idx % 2) == 0;
    size_t npos = s.find('n');
    if (npos == std::string::npos) {
        int target = 0;
        return parse_int(s, target) && idx == target;
    }
    int a = 1, b = 0;
    std::string_view sa = trim_view(std::string_view(s).substr(0, npos));
    if (sa.empty() || sa == "+") a = 1;
    else if (sa == "-") a = -1;
    else if (!parse_int(sa, a)) return false;

    std::string sb;
    for (char c : std::string_view(s).substr(npos + 1))
        if (!is_ascii_space(c)) sb.push_back(c);
    if (!sb.empty() && !parse_int(sb, b)) return false;
    if (a == 0) return idx == b;
    int diff = idx - b;
    return (diff % a == 0) && (diff / a >= 0);
}

bool match_simple(const Node* node, const SimpleSelector& ss) {
    if (!node || !node->is_element()) return false;
    if (ss.has_pseudo_element) return false;
    if (!ss.tag.empty() && ss.tag != "*" && node->tag != ss.tag) return false;
    if (!ss.id.empty() && node->id_attr() != ss.id) return false;
    for (const auto& cls : ss.classes)
        if (!node->has_class(cls)) return false;

    for (const auto& am : ss.attrs) {
        if (!node->has_attr(am.name)) return false;
        std::string_view val = node->attr(am.name);
        std::string lv, la;
        std::string_view v = val, a = am.value;
        if (am.case_insensitive) { lv = ascii_lower(val); la = ascii_lower(am.value); v = lv; a = la; }
        switch (am.op) {
        case AttrMatcher::Op::Exists: break;
        case AttrMatcher::Op::Equals:
            if (v != a) return false;
            break;
        case AttrMatcher::Op::Includes: {
            bool found = false;
            for (auto w : split_ws(v))
                if (w == a) { found = true; break; }
            if (!found) return false;
            break;
        }
        case AttrMatcher::Op::Prefix:
            if (a.empty() || v.size() < a.size() || v.substr(0, a.size()) != a) return false;
            break;
        case AttrMatcher::Op::Suffix:
            if (a.empty() || v.size() < a.size() || v.substr(v.size() - a.size()) != a) return false;
            break;
        case AttrMatcher::Op::Substring:
            if (a.empty() || v.find(a) == std::string_view::npos) return false;
            break;
        case AttrMatcher::Op::DashMatch:
            if (v != a && !(v.size() > a.size() && v.substr(0, a.size()) == a && v[a.size()] == '-')) return false;
            break;
        }
    }

    for (const auto& p : ss.pseudos) {
        if (p == "hover") { if (!node->hovered) return false; }
        else if (p == "active") { if (!node->active) return false; }
        else if (p == "focus" || p == "focus-visible" || p == "focus-within") { if (!node->focused) return false; }
        else if (p == "root") { if (node->tag != "html") return false; }
        else if (p == "first-child") { if (node->prev_element_sibling() != nullptr) return false; }
        else if (p == "last-child") { if (node->next_element_sibling() != nullptr) return false; }
        else if (p == "only-child") { if (node->prev_element_sibling() || node->next_element_sibling()) return false; }
        else if (p == "empty") {
            bool emp = true;
            for (const auto& ch : node->children)
                if (ch->is_element() || (ch->is_text() && !ch->text.empty())) { emp = false; break; }
            if (!emp) return false;
        } else if (p == "first-of-type") {
            for (const Node* s = node->prev_element_sibling(); s; s = s->prev_element_sibling())
                if (s->tag == node->tag) return false;
        } else if (p == "last-of-type") {
            for (const Node* s = node->next_element_sibling(); s; s = s->next_element_sibling())
                if (s->tag == node->tag) return false;
        } else if (p == "link" || p == "any-link") {
            if (node->tag != "a" || !node->has_attr("href")) return false;
        } else if (p == "visited") {
            return false;
        } else if (p == "checked") {
            if (!node->has_attr("checked")) return false;
        } else if (p == "disabled") {
            if (!node->has_attr("disabled")) return false;
        } else if (p == "enabled") {
            if (node->has_attr("disabled")) return false;
        } else if (p == "defined") {
            // Standard HTML elements (no hyphen in tag) are always :defined
            if (node->tag.find('-') != std::string::npos) return false;
        } else if (p == "scope") {
            // Matches current element
        } else if (p.rfind("dir(", 0) == 0 && p.back() == ')') {
            std::string_view d = trim_view(std::string_view(p).substr(4, p.size() - 5));
            bool is_rtl = false;
            for (const Node* cur = node; cur; cur = cur->parent) {
                if (cur->is_element() && cur->has_attr("dir")) {
                    is_rtl = ascii_ieq(cur->attr("dir"), "rtl");
                    break;
                }
            }
            if (ascii_ieq(d, "rtl") && !is_rtl) return false;
            if (ascii_ieq(d, "ltr") && is_rtl) return false;
        } else if (p.rfind("not(", 0) == 0 && p.back() == ')') {
            auto inner = parse_selector_list(std::string_view(p).substr(4, p.size() - 5));
            if (matches_selector_list(node, inner)) return false;
        } else if ((p.rfind("is(", 0) == 0 || p.rfind("where(", 0) == 0) && p.back() == ')') {
            size_t open = p.find('(');
            auto inner = parse_selector_list(std::string_view(p).substr(open + 1, p.size() - open - 2));
            if (!matches_selector_list(node, inner)) return false;
        } else if (p.rfind("nth-child(", 0) == 0 && p.back() == ')') {
            int idx = 1;
            for (const Node* sib = node->prev_element_sibling(); sib; sib = sib->prev_element_sibling()) ++idx;
            if (!eval_an_plus_b(std::string_view(p).substr(10, p.size() - 11), idx)) return false;
        } else if (p.rfind("nth-last-child(", 0) == 0 && p.back() == ')') {
            int idx = 1;
            for (const Node* sib = node->next_element_sibling(); sib; sib = sib->next_element_sibling()) ++idx;
            if (!eval_an_plus_b(std::string_view(p).substr(15, p.size() - 16), idx)) return false;
        } else if (p.rfind("nth-of-type(", 0) == 0 && p.back() == ')') {
            int idx = 1;
            for (const Node* sib = node->prev_element_sibling(); sib; sib = sib->prev_element_sibling())
                if (sib->tag == node->tag) ++idx;
            if (!eval_an_plus_b(std::string_view(p).substr(12, p.size() - 13), idx)) return false;
        } else if (p.rfind("nth-last-of-type(", 0) == 0 && p.back() == ')') {
            int idx = 1;
            for (const Node* sib = node->next_element_sibling(); sib; sib = sib->next_element_sibling())
                if (sib->tag == node->tag) ++idx;
            if (!eval_an_plus_b(std::string_view(p).substr(17, p.size() - 18), idx)) return false;
        } else {
            return false;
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

bool eval_media_query(std::string_view mq, float vw, float vh) {
    if (trim_view(mq).empty()) return true;
    // Comma-separated OR list of media queries
    size_t i = 0, n = mq.size(), start = 0;
    int paren = 0;
    while (i <= n) {
        if (i < n) {
            if (mq[i] == '(') ++paren;
            else if (mq[i] == ')' && paren > 0) --paren;
        }
        if (i == n || (mq[i] == ',' && paren == 0)) {
            if (eval_media_clause(mq.substr(start, i - start), vw, vh)) return true;
            start = i + 1;
        }
        ++i;
    }
    return false;
}

std::vector<ComplexSelector> parse_selector_list(std::string_view input) {
    std::vector<ComplexSelector> out;
    size_t i = 0, n = input.size(), start = 0;
    int paren = 0, brack = 0;
    char q = 0;
    while (i <= n) {
        if (i < n) {
            char c = input[i];
            if (q) { if (c == '\\' && i + 1 < n) ++i; else if (c == q) q = 0; }
            else if (c == '"' || c == '\'') q = c;
            else if (c == '\\' && i + 1 < n) ++i;
            else if (c == '(') ++paren;
            else if (c == ')' && paren > 0) --paren;
            else if (c == '[') ++brack;
            else if (c == ']' && brack > 0) --brack;
        }
        if (i == n || (input[i] == ',' && paren == 0 && brack == 0 && !q)) {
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
                if (c == '\\' && semi + 1 < n) ++semi;
                else if (c == quote) quote = 0;
            } else {
                if (c == '\\' && semi + 1 < n) ++semi;
                else if (c == '"' || c == '\'') quote = c;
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
