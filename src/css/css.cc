// CSS3/4 stylesheet parser (escapes, @layer, @supports, @media L4, :is/:where/:not)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "css/css.h"
#include "core/str.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
#include <unordered_map>
#ifndef BRWSR_KRNL
#include <mutex>
#endif

namespace brwsr {

namespace {

using SelectorListPtr = std::shared_ptr<const std::vector<ComplexSelector>>;
using SelectorCacheMap = std::unordered_map<std::string, SelectorListPtr>;

#ifndef BRWSR_KRNL
std::mutex g_selector_cache_mu;
#endif
SelectorCacheMap* g_selector_cache = nullptr;
constexpr size_t kMaxSelectorCacheEntries = 1024;
constexpr size_t kMaxCachedSelectorLen = 2048;

SelectorListPtr parse_selector_list_cached(std::string_view input, int depth = 0);
std::vector<ComplexSelector> parse_selector_list_uncached(std::string_view input, int depth = 0);
ComplexSelector parse_complex_selector(std::string_view raw, int depth = 0);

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
            if (pname == "before") {
                out.pseudo_element = PseudoElement::Before;
            } else if (pname == "after") {
                out.pseudo_element = PseudoElement::After;
            } else if (pname.rfind("slotted(", 0) == 0 && pname.back() == ')') {
                out.pseudo_element = PseudoElement::Slotted;
                out.pseudos.push_back(std::move(pname));
            } else if (dbl || pname == "placeholder" || pname == "selection" ||
                       pname == "first-line" || pname == "first-letter" || pname == "marker") {
                out.pseudo_element = PseudoElement::Other;
            } else {
                out.pseudos.push_back(std::move(pname));
            }
            any = true;
        } else {
            break;
        }
    }
    return any;
}

ComplexSelector parse_complex_selector(std::string_view raw, int depth) {
    ComplexSelector cs;
    if (depth > 16) return cs;
    std::string_view s = trim_view(raw);
    size_t pos = 0, n = s.size();
    while (pos < n) {
        SimpleSelector ss;
        if (!parse_simple_selector(s, pos, ss)) break;
        if (!ss.id.empty()) ++cs.specificity.a;
        uint16_t pseudo_a = 0, pseudo_b = 0, pseudo_c = 0;
        ss.pseudo_selectors.resize(ss.pseudos.size());
        for (size_t pi = 0; pi < ss.pseudos.size(); ++pi) {
            const auto& p = ss.pseudos[pi];
            if (p.rfind("where(", 0) == 0 && p.back() == ')') {
                // :where() has zero specificity; still pre-parse inner selector list once
                ss.pseudo_selectors[pi] = parse_selector_list_cached(std::string_view(p).substr(6, p.size() - 7), depth + 1);
                continue;
            }
            if ((p.rfind("not(", 0) == 0 || p.rfind("is(", 0) == 0) && p.back() == ')') {
                size_t open = p.find('(');
                if (auto inner = parse_selector_list_cached(std::string_view(p).substr(open + 1, p.size() - open - 2), depth + 1)) {
                    ss.pseudo_selectors[pi] = inner;
                    Specificity best{};
                    for (const auto& isel : *inner)
                        if (isel.specificity.packed() > best.packed()) best = isel.specificity;
                    pseudo_a += best.a; pseudo_b += best.b; pseudo_c += best.c;
                }
                continue;
            }
            if (p.rfind("slotted(", 0) == 0 && p.back() == ')') {
                // CSS Scoping L1 §3.2: ::slotted(S) has specificity of pseudo-element (0,0,1) + S
                Specificity best{};
                if (auto inner = parse_selector_list_cached(std::string_view(p).substr(8, p.size() - 9), depth + 1)) {
                    ss.pseudo_selectors[pi] = inner;
                    for (const auto& isel : *inner)
                        if (isel.specificity.packed() > best.packed()) best = isel.specificity;
                }
                pseudo_a += best.a; pseudo_b += best.b; pseudo_c += static_cast<uint16_t>(best.c + 1);
                continue;
            }
            if (p.rfind("host(", 0) == 0 && p.back() == ')') {
                // CSS Scoping L1 §3.1: :host(S) has specificity of pseudo-class (0,1,0) + S
                Specificity best{};
                if (auto inner = parse_selector_list_cached(std::string_view(p).substr(5, p.size() - 6), depth + 1)) {
                    ss.pseudo_selectors[pi] = inner;
                    for (const auto& isel : *inner)
                        if (isel.specificity.packed() > best.packed()) best = isel.specificity;
                }
                pseudo_a += best.a; pseudo_b += static_cast<uint16_t>(best.b + 1); pseudo_c += best.c;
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

bool eval_media_feature(std::string_view cond, const MediaEnv& env) {
    const float vw = env.vw, vh = env.vh;
    cond = trim_view(cond);
    if (cond.empty()) return true;
    while (cond.size() >= 2 && cond.front() == '(' && cond.back() == ')') {
        int d = 0;
        bool wraps = true;
        for (size_t i = 0; i < cond.size(); ++i) {
            if (cond[i] == '(') ++d;
            else if (cond[i] == ')') --d;
            if (d == 0 && i + 1 < cond.size()) { wraps = false; break; }
        }
        if (!wraps) break;
        cond = trim_view(cond.substr(1, cond.size() - 2));
    }

    auto find_top_kw = [](std::string_view s, std::string_view kw) -> size_t {
        int d = 0;
        for (size_t i = 0; i + kw.size() <= s.size(); ++i) {
            if (s[i] == '(') ++d;
            else if (s[i] == ')' && d > 0) --d;
            if (d == 0 && s.substr(i, kw.size()) == kw) return i;
        }
        return std::string_view::npos;
    };
    if (size_t p = find_top_kw(cond, " or "); p != std::string_view::npos)
        return eval_media_feature(cond.substr(0, p), env) || eval_media_feature(cond.substr(p + 4), env);
    if (size_t p = find_top_kw(cond, " and "); p != std::string_view::npos)
        return eval_media_feature(cond.substr(0, p), env) && eval_media_feature(cond.substr(p + 5), env);
    if (cond.size() > 4 && cond.substr(0, 4) == "not ")
        return !eval_media_feature(cond.substr(4), env);

    auto parse_mq_px = [](std::string_view v, float& px) -> bool {
        v = trim_view(v);
        if (!parse_float(v, px)) return false;
        if (v.find("rem") != std::string_view::npos || v.find("em") != std::string_view::npos) px *= 16.0f;
        return true;
    };
    auto parse_ratio = [](std::string_view v, float& out) -> bool {
        v = trim_view(v);
        size_t sl = v.find('/');
        if (sl == std::string_view::npos) return parse_float(v, out) && out > 0.0f;
        float a = 0.0f, b = 0.0f;
        if (!parse_float(trim_view(v.substr(0, sl)), a) || !parse_float(trim_view(v.substr(sl + 1)), b) || b <= 0.0f)
            return false;
        out = a / b;
        return true;
    };
    auto parse_dppx = [](std::string_view v, float& out) -> bool {
        v = trim_view(v);
        float num = 0.0f;
        if (!parse_float(v, num)) return false;
        if (v.find("dpi") != std::string_view::npos) { out = num / 96.0f; return true; }
        if (v.find("dpcm") != std::string_view::npos) { out = num / 37.7952756f; return true; }
        out = num;
        return true;
    };

    size_t colon = cond.find(':');
    if (colon != std::string_view::npos) {
        std::string_view feat = trim_view(cond.substr(0, colon));
        std::string_view val = trim_view(cond.substr(colon + 1));
        float px = 0.0f;
        if (feat == "min-width" || feat == "min-inline-size" || feat == "min-device-width") return !parse_mq_px(val, px) || vw >= px;
        if (feat == "max-width" || feat == "max-inline-size" || feat == "max-device-width") return !parse_mq_px(val, px) || vw <= px;
        if (feat == "width" || feat == "inline-size" || feat == "device-width") return !parse_mq_px(val, px) || std::fabs(vw - px) < 0.5f;
        if (feat == "min-height" || feat == "min-block-size" || feat == "min-device-height") return !parse_mq_px(val, px) || vh >= px;
        if (feat == "max-height" || feat == "max-block-size" || feat == "max-device-height") return !parse_mq_px(val, px) || vh <= px;
        if (feat == "height" || feat == "block-size" || feat == "device-height") return !parse_mq_px(val, px) || std::fabs(vh - px) < 0.5f;
        if (feat == "min-aspect-ratio" || feat == "min-device-aspect-ratio") { float r = 0; return !parse_ratio(val, r) || (vw / std::max(1.0f, vh)) >= r; }
        if (feat == "max-aspect-ratio" || feat == "max-device-aspect-ratio") { float r = 0; return !parse_ratio(val, r) || (vw / std::max(1.0f, vh)) <= r; }
        if (feat == "aspect-ratio" || feat == "device-aspect-ratio") { float r = 0; return !parse_ratio(val, r) || std::fabs((vw / std::max(1.0f, vh)) - r) < 0.02f; }
        if (feat == "min-resolution" || feat == "-webkit-min-device-pixel-ratio") {
            float dp = 1.0f;
            return !parse_dppx(val, dp) || env.dpr + 1e-4f >= dp;
        }
        if (feat == "max-resolution" || feat == "-webkit-max-device-pixel-ratio") {
            float dp = 1.0f;
            return !parse_dppx(val, dp) || env.dpr - 1e-4f <= dp;
        }
        if (feat == "resolution" || feat == "-webkit-device-pixel-ratio") {
            float dp = 1.0f;
            return !parse_dppx(val, dp) || std::fabs(env.dpr - dp) < 0.05f;
        }
        if (feat == "prefers-color-scheme") return val == "light";
        if (feat == "prefers-contrast") return val != "more" && val != "high" && val != "custom";
        if (feat == "forced-colors") return val != "active";
        if (feat == "prefers-reduced-motion") return val != "reduce";
        if (feat == "hover" || feat == "any-hover") {
            if (val == "none") return env.coarse_pointer;
            if (val == "hover") return !env.coarse_pointer;
            return !env.coarse_pointer;
        }
        if (feat == "pointer" || feat == "any-pointer") {
            if (val == "coarse") return env.coarse_pointer;
            if (val == "fine") return !env.coarse_pointer;
            if (val == "none") return false;
            return true;
        }
        if (feat == "orientation") {
            bool landscape = vw >= vh;
            if (val == "portrait") return !landscape;
            if (val == "landscape") return landscape;
        }
        return true;
    }

    // Media Queries Level 4 range syntax: (width >= 768px), (768px <= width), (600px <= width < 1024px)
    struct Tok { std::string_view text; bool is_op; };
    std::vector<Tok> toks;
    size_t i = 0, n = cond.size();
    while (i < n) {
        while (i < n && is_ascii_space(cond[i])) ++i;
        if (i >= n) break;
        if (cond[i] == '<' || cond[i] == '>' || cond[i] == '=') {
            size_t s = i++;
            if (i < n && cond[i] == '=') ++i;
            toks.push_back({cond.substr(s, i - s), true});
        } else {
            size_t s = i;
            while (i < n && !is_ascii_space(cond[i]) && cond[i] != '<' && cond[i] != '>' && cond[i] != '=') ++i;
            toks.push_back({cond.substr(s, i - s), false});
        }
    }
    auto eval_cmp = [&](std::string_view lhs, std::string_view op, std::string_view rhs) -> bool {
        auto resolve_dim = [&](std::string_view t, float& out) -> bool {
            if (t == "width" || t == "inline-size" || t == "device-width") { out = vw; return true; }
            if (t == "height" || t == "block-size" || t == "device-height") { out = vh; return true; }
            if (t == "resolution") { out = env.dpr; return true; }
            if (t.find("dppx") != std::string_view::npos || t.find("dpi") != std::string_view::npos ||
                t.find("dpcm") != std::string_view::npos || (!t.empty() && t.back() == 'x'))
                return parse_dppx(t, out);
            return parse_mq_px(t, out);
        };
        float a = 0.0f, b = 0.0f;
        if (!resolve_dim(lhs, a) || !resolve_dim(rhs, b)) return true;
        if (op == "<=") return a <= b;
        if (op == ">=") return a >= b;
        if (op == "<")  return a < b;
        if (op == ">")  return a > b;
        if (op == "=")  return std::fabs(a - b) < 0.5f;
        return true;
    };
    if (toks.size() == 3 && toks[1].is_op)
        return eval_cmp(toks[0].text, toks[1].text, toks[2].text);
    if (toks.size() == 5 && toks[1].is_op && toks[3].is_op)
        return eval_cmp(toks[0].text, toks[1].text, toks[2].text) &&
               eval_cmp(toks[2].text, toks[3].text, toks[4].text);
    // Media Queries L4 boolean context: (color), (hover), (inverted-colors), (monochrome), (grid)
    if (toks.size() == 1 && !toks[0].is_op) {
        std::string_view f = toks[0].text;
        if (f == "inverted-colors" || f == "monochrome" || f == "grid" ||
            f == "forced-colors" || f == "prefers-reduced-motion" || f == "prefers-contrast")
            return false;
        if (f == "hover" || f == "any-hover") return !env.coarse_pointer;
        if (f == "color" || f == "pointer" || f == "any-pointer" ||
            f == "scripting" || f == "width" || f == "height")
            return true;
    }
    return true;
}

bool eval_media_clause(std::string_view clause, const MediaEnv& env) {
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
        if (!eval_media_feature(cond, env)) result = false;
    }
    return negate ? !result : result;
}

// CSS Conditional Rules L3: evaluate @supports accurately against supported features
bool eval_supports_condition(std::string_view cond) {
    std::string low = ascii_lower(trim_view(cond));
    if (low.empty()) return false;
    while (low.size() >= 2 && low.front() == '(' && low.back() == ')') {
        int d = 0;
        bool wraps = true;
        for (size_t i = 0; i < low.size(); ++i) {
            if (low[i] == '(') ++d;
            else if (low[i] == ')') --d;
            if (d == 0 && i + 1 < low.size()) { wraps = false; break; }
        }
        if (!wraps) break;
        low = trim(std::string_view(low).substr(1, low.size() - 2));
    }

    auto find_top_kw = [](std::string_view s, std::string_view kw) -> size_t {
        int d = 0;
        for (size_t i = 0; i + kw.size() <= s.size(); ++i) {
            if (s[i] == '(') ++d;
            else if (s[i] == ')' && d > 0) --d;
            if (d == 0 && s.substr(i, kw.size()) == kw) return i;
        }
        return std::string_view::npos;
    };
    if (size_t p = find_top_kw(low, " or "); p != std::string_view::npos)
        return eval_supports_condition(std::string_view(low).substr(0, p)) ||
               eval_supports_condition(std::string_view(low).substr(p + 4));
    if (size_t p = find_top_kw(low, " and "); p != std::string_view::npos)
        return eval_supports_condition(std::string_view(low).substr(0, p)) &&
               eval_supports_condition(std::string_view(low).substr(p + 5));
    if (low.rfind("not ", 0) == 0)
        return !eval_supports_condition(std::string_view(low).substr(4));
    if (low.rfind("selector(", 0) == 0 && low.back() == ')') {
        auto sels = parse_selector_list_cached(std::string_view(low).substr(9, low.size() - 10));
        return sels && !sels->empty();
    }

    size_t colon = low.find(':');
    if (colon == std::string_view::npos) return false;
    std::string_view prop = trim_view(std::string_view(low).substr(0, colon));
    std::string_view val = trim_view(std::string_view(low).substr(colon + 1));
    if (prop.empty() || val.empty()) return false;
    if (prop.size() >= 2 && prop[0] == '-' && prop[1] == '-') return true;
    if (prop.rfind("-webkit-", 0) == 0 || prop.rfind("-moz-", 0) == 0 || prop.rfind("-ms-", 0) == 0)
        return false;
    if (prop == "display") {
        if (val == "subgrid" || val == "masonry" || val == "ruby") return false;
        return val == "block" || val == "inline" || val == "inline-block" || val == "flex" ||
               val == "inline-flex" || val == "grid" || val == "inline-grid" || val == "table" ||
               val == "table-row" || val == "table-cell" || val == "list-item" || val == "contents" ||
               val == "none" || val == "flow-root";
    }
    if (prop == "position")
        return val == "static" || val == "relative" || val == "absolute" || val == "fixed" || val == "sticky";
    if (prop == "grid-template-columns" || prop == "grid-template-rows") {
        if (val == "subgrid" || val.rfind("subgrid ", 0) == 0) return true;
    }
    if (prop == "animation-timeline" || prop == "anchor-name" ||
        prop == "position-anchor" || prop == "container-type" || prop == "container-name" ||
        prop == "overflow-clip-margin" || prop == "text-wrap" || prop == "field-sizing")
        return false;
    if (val.find("subgrid") != std::string_view::npos || val.find("anchor(") != std::string_view::npos)
        return false;
    return true;
}

// CSS Containment L3: evaluate @container size queries against viewport dimensions
bool eval_container_query(std::string_view query, const MediaEnv& env) {
    std::string low = ascii_lower(trim_view(query));
    if (low.empty()) return true;
    size_t lp = low.find('(');
    if (lp == std::string::npos) return true;
    std::string_view prefix = trim_view(std::string_view(low).substr(0, lp));
    if (prefix.rfind("not", 0) == 0 && (prefix.size() == 3 || is_ascii_space(prefix[3])))
        return eval_media_feature(low, env);
    return eval_media_feature(std::string_view(low).substr(lp), env);
}

std::string expand_nested_selector(std::string_view parent_sel, std::string_view sub_sel) {
    auto split_top = [](std::string_view s) {
        std::vector<std::string_view> parts;
        size_t start = 0;
        int par = 0, brk = 0;
        for (size_t i = 0; i <= s.size(); ++i) {
            if (i < s.size()) {
                char c = s[i];
                if (c == '\\' && i + 1 < s.size()) { ++i; continue; }
                if (c == '(') ++par; else if (c == ')' && par > 0) --par;
                else if (c == '[') ++brk; else if (c == ']' && brk > 0) --brk;
            }
            if (i == s.size() || (s[i] == ',' && par == 0 && brk == 0)) {
                std::string_view p = trim_view(s.substr(start, i - start));
                if (!p.empty()) parts.push_back(p);
                start = i + 1;
            }
        }
        return parts;
    };
    auto parents = split_top(parent_sel);
    auto subs = split_top(sub_sel);
    std::string out;
    for (auto p : parents) {
        for (auto s : subs) {
            if (!out.empty()) out += ", ";
            if (s.find('&') != std::string_view::npos) {
                for (char c : s) {
                    if (c == '&') out.append(p);
                    else out.push_back(c);
                }
            } else {
                out.append(p);
                out.push_back(' ');
                out.append(s);
            }
        }
    }
    return out;
}

std::string normalize_layer_name(std::string_view raw) {
    raw = trim_view(raw);
    if (raw.empty()) return {};
    std::string out;
    size_t s = 0;
    while (s <= raw.size()) {
        size_t dot = raw.find('.', s);
        std::string_view seg = trim_view(dot == std::string_view::npos ? raw.substr(s) : raw.substr(s, dot - s));
        if (seg.empty()) return {};
        if (!out.empty()) out.push_back('.');
        out.append(seg);
        if (dot == std::string_view::npos) break;
        s = dot + 1;
    }
    return out;
}

// Registers a cascade layer in sheet.layer_order (CSS Cascade L5 §6.4):
// first declaration fixes a layer's order, and sub-layers ("a.b") precede their parent ("a").
void register_layer(Stylesheet& sheet, const std::string& full_name) {
    if (full_name.empty()) return;
    auto& lo = sheet.layer_order;
    if (std::find(lo.begin(), lo.end(), full_name) != lo.end()) return;
    size_t dot = full_name.rfind('.');
    if (dot != std::string::npos) {
        std::string parent = full_name.substr(0, dot);
        register_layer(sheet, parent);
        auto it = std::find(lo.begin(), lo.end(), parent);
        if (it != lo.end()) {
            lo.insert(it, full_name);
            return;
        }
    }
    lo.push_back(full_name);
}

// CSS Cascade L6 §2.5: parse `@scope [(<root>)] [to (<limit>)]` prelude
bool parse_scope_prelude(std::string_view raw, ScopeCondition& out) {
    out = {};
    std::string_view s = trim_view(raw);
    if (s.empty()) return true;

    auto extract_paren = [](std::string_view in, size_t& pos, std::string_view& inner) -> bool {
        while (pos < in.size() && is_ascii_space(in[pos])) ++pos;
        if (pos >= in.size() || in[pos] != '(') return false;
        size_t start = ++pos;
        int d = 1;
        char q = 0;
        while (pos < in.size() && d > 0) {
            char c = in[pos++];
            if (q) { if (c == '\\' && pos < in.size()) ++pos; else if (c == q) q = 0; }
            else if (c == '"' || c == '\'') q = c;
            else if (c == '(') ++d;
            else if (c == ')') --d;
        }
        if (d != 0) return false;
        inner = trim_view(in.substr(start, pos - start - 1));
        return true;
    };

    size_t pos = 0;
    if (s[0] == '(') {
        std::string_view root_sel;
        if (!extract_paren(s, pos, root_sel)) return false;
        if (!root_sel.empty()) {
            out.root = parse_selector_list(root_sel);
            if (out.root.empty()) return false;
        }
    }
    while (pos < s.size() && is_ascii_space(s[pos])) ++pos;
    if (pos < s.size()) {
        std::string_view rest = s.substr(pos);
        if (ascii_istarts_with(rest, "to") &&
            (rest.size() == 2 || is_ascii_space(rest[2]) || rest[2] == '(')) {
            pos += 2;
            std::string_view lim_sel;
            if (!extract_paren(s, pos, lim_sel)) return false;
            if (!lim_sel.empty()) {
                out.limit = parse_selector_list(lim_sel);
                if (out.limit.empty()) return false;
            }
        } else {
            return false;
        }
    }
    return true;
}

std::string normalize_scoped_selector_text(std::string_view sel_text) {
    std::string out;
    out.reserve(sel_text.size() + 16);
    size_t start = 0;
    int par = 0, brk = 0;
    char q = 0;
    for (size_t i = 0; i <= sel_text.size(); ++i) {
        if (i < sel_text.size()) {
            char c = sel_text[i];
            if (q) { if (c == '\\' && i + 1 < sel_text.size()) { ++i; continue; } else if (c == q) q = 0; }
            else if (c == '\\' && i + 1 < sel_text.size()) { ++i; continue; }
            else if (c == '"' || c == '\'') q = c;
            else if (c == '(') ++par;
            else if (c == ')' && par > 0) --par;
            else if (c == '[') ++brk;
            else if (c == ']' && brk > 0) --brk;
        }
        if (i == sel_text.size() || (sel_text[i] == ',' && par == 0 && brk == 0 && !q)) {
            std::string_view part = trim_view(sel_text.substr(start, i - start));
            if (!part.empty()) {
                if (!out.empty()) out += ", ";
                if (part[0] == '>' || part[0] == '+' || part[0] == '~') out += ":scope ";
                out.append(part);
            }
            start = i + 1;
        }
    }
    return out;
}

void parse_style_block(std::string_view sel_text, std::string_view decl_text,
                       Stylesheet& sheet, uint32_t& order, const MediaEnv& env, int depth,
                       const std::string& cur_layer, const std::vector<ScopeCondition>& cur_scopes) {
    if (depth > 8) return;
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
                    nested_rules.emplace_back(expand_nested_selector(sel_text, nsel), std::string(nbody));
                } else if (ascii_istarts_with(nsel, "@media")) {
                    if (eval_media_query(nsel.substr(6), env))
                        nested_rules.emplace_back(std::string(sel_text), std::string(nbody));
                } else if (ascii_istarts_with(nsel, "@supports")) {
                    if (eval_supports_condition(nsel.substr(9)))
                        nested_rules.emplace_back(std::string(sel_text), std::string(nbody));
                } else if (ascii_istarts_with(nsel, "@container")) {
                    if (eval_container_query(nsel.substr(10), env))
                        nested_rules.emplace_back(std::string(sel_text), std::string(nbody));
                }
            } else {
                flat_decls.append(decl_text.substr(seg_s, p - seg_s));
                flat_decls.push_back(';');
                if (p < dn) ++p;
            }
        }
    }

    StyleRule rule;
    if (!cur_scopes.empty()) {
        std::string norm_sel = normalize_scoped_selector_text(sel_text);
        rule.selectors = parse_selector_list(norm_sel);
    } else {
        rule.selectors = parse_selector_list(sel_text);
    }
    rule.declarations = parse_inline_style(flat_decls);
    rule.order = order++;
    rule.layer = cur_layer;
    rule.scopes = cur_scopes;
    if (!rule.selectors.empty() && !rule.declarations.empty())
        sheet.rules.push_back(std::move(rule));

    for (const auto& nr : nested_rules)
        parse_style_block(nr.first, nr.second, sheet, order, env, depth + 1, cur_layer, cur_scopes);
}

void parse_rules_into(std::string_view s, Stylesheet& sheet, uint32_t& order, const MediaEnv& env,
                      int depth, const std::string& cur_layer, uint32_t& anon_layer_id,
                      const std::vector<ScopeCondition>& cur_scopes) {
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
            std::string_view prelude = trim_view(s.substr(start, i - start));
            if (s[i] == ';') {
                ++i;
                // CSS Cascade L5: `@layer a, b, c;` statement declaration
                if (ascii_istarts_with(prelude, "@layer") &&
                    (prelude.size() == 6 || is_ascii_space(prelude[6]))) {
                    std::string_view list = trim_view(prelude.substr(6));
                    size_t p = 0;
                    while (p <= list.size()) {
                        size_t comma = list.find(',', p);
                        std::string nm = normalize_layer_name(
                            comma == std::string_view::npos ? list.substr(p) : list.substr(p, comma - p));
                        if (!nm.empty()) {
                            std::string full = cur_layer.empty() ? std::move(nm) : (cur_layer + "." + nm);
                            register_layer(sheet, full);
                        }
                        if (comma == std::string_view::npos) break;
                        p = comma + 1;
                    }
                }
                continue;
            }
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
                if (eval_media_query(prelude.substr(6), env))
                    parse_rules_into(body, sheet, order, env, depth + 1, cur_layer, anon_layer_id, cur_scopes);
            } else if (ascii_istarts_with(prelude, "@layer") &&
                       (prelude.size() == 6 || is_ascii_space(prelude[6]))) {
                std::string_view raw_nm = trim_view(prelude.substr(6));
                if (raw_nm.find(',') == std::string_view::npos) {
                    std::string sub_nm;
                    if (raw_nm.empty()) {
                        sub_nm = "#anon" + std::to_string(anon_layer_id++);
                    } else {
                        sub_nm = normalize_layer_name(raw_nm);
                    }
                    if (!sub_nm.empty()) {
                        std::string full = cur_layer.empty() ? std::move(sub_nm) : (cur_layer + "." + sub_nm);
                        register_layer(sheet, full);
                        parse_rules_into(body, sheet, order, env, depth + 1, full, anon_layer_id, cur_scopes);
                    }
                }
            } else if (ascii_istarts_with(prelude, "@supports")) {
                if (eval_supports_condition(prelude.substr(9)))
                    parse_rules_into(body, sheet, order, env, depth + 1, cur_layer, anon_layer_id, cur_scopes);
            } else if (ascii_istarts_with(prelude, "@container")) {
                if (eval_container_query(prelude.substr(10), env))
                    parse_rules_into(body, sheet, order, env, depth + 1, cur_layer, anon_layer_id, cur_scopes);
            } else if (ascii_istarts_with(prelude, "@scope") &&
                       (prelude.size() == 6 || is_ascii_space(prelude[6]) || prelude[6] == '(')) {
                ScopeCondition sc;
                if (parse_scope_prelude(prelude.substr(6), sc)) {
                    std::vector<ScopeCondition> next_scopes = cur_scopes;
                    next_scopes.push_back(std::move(sc));
                    parse_rules_into(body, sheet, order, env, depth + 1, cur_layer, anon_layer_id, next_scopes);
                }
            } else if (ascii_istarts_with(prelude, "@property") &&
                       (prelude.size() == 9 || is_ascii_space(prelude[9]))) {
                std::string_view pname = trim_view(prelude.substr(9));
                if (pname.size() >= 2 && pname[0] == '-' && pname[1] == '-') {
                    PropertyRule pr;
                    pr.name = std::string(pname);
                    bool has_syntax = false;
                    bool has_inherits = false;
                    bool has_initial = false;
                    for (const auto& d : parse_inline_style(body)) {
                        if (d.property == "syntax") {
                            std::string_view sv = trim_view(d.value);
                            if (sv.size() >= 2 && (sv.front() == '"' || sv.front() == '\''))
                                sv = sv.substr(1, sv.size() - 2);
                            pr.syntax = std::string(trim_view(sv));
                            has_syntax = !pr.syntax.empty();
                        } else if (d.property == "inherits") {
                            if (ascii_ieq(d.value, "true")) { pr.inherits = true; has_inherits = true; }
                            else if (ascii_ieq(d.value, "false")) { pr.inherits = false; has_inherits = true; }
                        } else if (d.property == "initial-value") {
                            pr.initial_value = std::string(trim_view(d.value));
                            has_initial = true;
                        }
                    }
                    if (has_syntax && has_inherits && (has_initial || pr.syntax == "*"))
                        sheet.properties.push_back(std::move(pr));
                }
            } else if (ascii_istarts_with(prelude, "@keyframes") || ascii_istarts_with(prelude, "@-webkit-keyframes")) {
                size_t klen = ascii_istarts_with(prelude, "@keyframes") ? 10 : 18;
                std::string kname(trim_view(prelude.substr(klen)));
                if (kname.size() >= 2 && (kname.front() == '"' || kname.front() == '\''))
                    kname = kname.substr(1, kname.size() - 2);
                if (!kname.empty()) {
                    KeyframesRule kr;
                    kr.name = std::move(kname);
                    size_t kp = 0, kn = body.size();
                    while (kp < kn) {
                        while (kp < kn && is_ascii_space(body[kp])) ++kp;
                        size_t ks = kp;
                        while (kp < kn && body[kp] != '{') ++kp;
                        if (kp >= kn) break;
                        std::string_view sel = trim_view(body.substr(ks, kp - ks));
                        ++kp;
                        size_t kb = kp;
                        int kbd = 1;
                        while (kp < kn && kbd > 0) {
                            if (body[kp] == '{') ++kbd;
                            else if (body[kp] == '}') --kbd;
                            ++kp;
                        }
                        std::string_view kdecl = body.substr(kb, (kp > kb ? kp - kb - 1 : 0));
                        auto decls = parse_inline_style(kdecl);
                        size_t sp = 0;
                        while (sp < sel.size()) {
                            size_t comma = sel.find(',', sp);
                            std::string_view part = trim_view(sel.substr(sp, comma == std::string_view::npos ? std::string_view::npos : comma - sp));
                            float off = -1.0f;
                            if (ascii_ieq(part, "from")) off = 0.0f;
                            else if (ascii_ieq(part, "to")) off = 1.0f;
                            else if (!part.empty() && part.back() == '%') {
                                float pct = 0.0f;
                                if (parse_float(part.substr(0, part.size() - 1), pct))
                                    off = std::clamp(pct * 0.01f, 0.0f, 1.0f);
                            }
                            if (off >= 0.0f) kr.stops.push_back({off, decls});
                            if (comma == std::string_view::npos) break;
                            sp = comma + 1;
                        }
                    }
                    std::sort(kr.stops.begin(), kr.stops.end(),
                              [](const KeyframeStop& a, const KeyframeStop& b) { return a.offset < b.offset; });
                    if (!kr.stops.empty()) sheet.keyframes.push_back(std::move(kr));
                }
            } else if (ascii_istarts_with(prelude, "@font-face")) {
                FontFaceRule ff;
                for (const auto& d : parse_inline_style(body)) {
                    if (d.property == "font-family") {
                        std::string_view fv = trim_view(d.value);
                        if (fv.size() >= 2 && (fv.front() == '"' || fv.front() == '\''))
                            fv = fv.substr(1, fv.size() - 2);
                        ff.family = ascii_lower(fv);
                    } else if (d.property == "font-weight") {
                        int w = 400;
                        if (ascii_ieq(d.value, "bold")) w = 700;
                        else if (parse_int(d.value, w)) {}
                        ff.weight = w;
                    } else if (d.property == "font-style") {
                        ff.italic = ascii_ieq(d.value, "italic") || ascii_ieq(d.value, "oblique");
                    } else if (d.property == "src") {
                        size_t u = d.value.find("url(");
                        while (u != std::string::npos) {
                            size_t c = d.value.find(')', u + 4);
                            if (c == std::string::npos) break;
                            std::string_view raw = trim_view(std::string_view(d.value).substr(u + 4, c - u - 4));
                            if (raw.size() >= 2 && (raw.front() == '"' || raw.front() == '\''))
                                raw = raw.substr(1, raw.size() - 2);
                            std::string low = ascii_lower(raw);
                            size_t comma = d.value.find(',', c + 1);
                            std::string tail = ascii_lower(std::string_view(d.value).substr(
                                c + 1, (comma == std::string::npos ? d.value.size() : comma) - (c + 1)));
                            // Accept and prefer WOFF2, TTF, OTF, and WOFF1 web font sources
                            bool preferred = (low.find(".woff2") != std::string::npos ||
                                              tail.find("woff2") != std::string::npos ||
                                              low.find(".ttf") != std::string::npos ||
                                              low.find(".otf") != std::string::npos ||
                                              low.find(".woff") != std::string::npos ||
                                              tail.find("truetype") != std::string::npos ||
                                              tail.find("opentype") != std::string::npos ||
                                              tail.find("woff") != std::string::npos);
                            if (ff.src_url.empty() || preferred) ff.src_url = std::string(raw);
                            if (preferred) break;
                            u = d.value.find("url(", c + 1);
                        }
                    }
                }
                if (!ff.family.empty() && !ff.src_url.empty()) sheet.font_faces.push_back(std::move(ff));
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
            if (q) { if (c == '\\' && i + 1 < n) ++i; else if (c == q) q = 0; }
            else if (c == '\\' && i < n) ++i;
            else if (c == '"' || c == '\'') q = c;
            else if (c == '{') ++bd;
            else if (c == '}') --bd;
        }
        std::string_view decl_text = s.substr(body_start, (i > body_start ? i - body_start - 1 : 0));
        parse_style_block(sel_text, decl_text, sheet, order, env, depth, cur_layer, cur_scopes);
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

bool match_simple(const Node* node, const SimpleSelector& ss, PseudoElement expected_pe = PseudoElement::None,
                  const Node* shadow_host = nullptr, std::string_view doc_hash = {},
                  const Node* slotted_node = nullptr, const Node* scope_root = nullptr) {
    if (!node || !node->is_element()) return false;
    if (ss.pseudo_element != expected_pe) return false;
    // CSS Scoping L1 §3.1: inside a shadow tree, the shadow host is featureless and only matches :host / :host(...)
    if (shadow_host && node == shadow_host) {
        bool has_host = false;
        for (const auto& p : ss.pseudos)
            if (p == "host" || p.rfind("host(", 0) == 0) { has_host = true; break; }
        if (!has_host) return false;
    }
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

    for (size_t pi = 0; pi < ss.pseudos.size(); ++pi) {
        const auto& p = ss.pseudos[pi];
        const auto& pre_sel = (pi < ss.pseudo_selectors.size()) ? ss.pseudo_selectors[pi] : SelectorListPtr{};
        if (p == "hover") { if (!node->hovered) return false; }
        else if (p == "active") { if (!node->active) return false; }
        else if (p == "focus" || p == "focus-visible") { if (!node->focused) return false; }
        else if (p == "focus-within") { if (!node->focus_within) return false; }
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
        } else if (p == "only-of-type") {
            for (const Node* s = node->prev_element_sibling(); s; s = s->prev_element_sibling())
                if (s->tag == node->tag) return false;
            for (const Node* s = node->next_element_sibling(); s; s = s->next_element_sibling())
                if (s->tag == node->tag) return false;
        } else if (p == "placeholder-shown") {
            if ((node->tag != "input" && node->tag != "textarea") ||
                !node->has_attr("placeholder") || !node->get_control_value().empty()) return false;
        } else if (p == "required") {
            if (!node->has_attr("required")) return false;
        } else if (p == "optional") {
            if (node->has_attr("required")) return false;
        } else if (p == "read-only") {
            bool editable = (node->tag == "input" || node->tag == "textarea")
                ? (!node->has_attr("readonly") && !node->has_attr("disabled"))
                : (node->has_attr("contenteditable") && !ascii_ieq(node->attr("contenteditable"), "false"));
            if (editable) return false;
        } else if (p == "read-write") {
            bool editable = (node->tag == "input" || node->tag == "textarea")
                ? (!node->has_attr("readonly") && !node->has_attr("disabled"))
                : (node->has_attr("contenteditable") && !ascii_ieq(node->attr("contenteditable"), "false"));
            if (!editable) return false;
        } else if (p == "target") {
            if (doc_hash.empty() || node->id_attr() != doc_hash) return false;
        } else if (p == "indeterminate") {
            if (!node->has_attr("indeterminate")) return false;
        } else if (p == "default") {
            if (!(node->has_attr("checked") || node->has_attr("selected"))) return false;
        } else if (p == "link" || p == "any-link") {
            if (node->tag != "a" || !node->has_attr("href")) return false;
        } else if (p == "visited") {
            return false;
        } else if (p == "checked") {
            if (!(node->is_checked() || (node->tag == "option" && node->has_attr("selected")))) return false;
        } else if (p == "disabled") {
            if (!node->has_attr("disabled")) return false;
        } else if (p == "enabled") {
            if (node->has_attr("disabled")) return false;
        } else if (p == "defined") {
            // Standard HTML elements (no hyphen in tag) are always :defined;
            // custom elements (containing '-') match :defined once registered via customElements.define().
            if (node->tag.find('-') != std::string::npos && !node->custom_defined) return false;
        } else if (p == "scope") {
            if (scope_root && node != scope_root) return false;
        } else if (p == "host") {
            if (!shadow_host || node != shadow_host) return false;
        } else if (p.rfind("host(", 0) == 0 && p.back() == ')') {
            if (!shadow_host || node != shadow_host) return false;
            auto inner = pre_sel ? pre_sel : parse_selector_list_cached(std::string_view(p).substr(5, p.size() - 6));
            if (!inner || !matches_selector_list(node, *inner)) return false;
        } else if (p.rfind("slotted(", 0) == 0 && p.back() == ')') {
            if (expected_pe != PseudoElement::Slotted) return false;
            const Node* target = slotted_node ? slotted_node : node;
            auto inner = pre_sel ? pre_sel : parse_selector_list_cached(std::string_view(p).substr(8, p.size() - 9));
            if (!inner || !matches_selector_list(target, *inner, doc_hash)) return false;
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
        } else if (p.rfind("lang(", 0) == 0 && p.back() == ')') {
            std::string target = ascii_lower(trim_view(std::string_view(p).substr(5, p.size() - 6)));
            if (!target.empty() && (target.front() == '"' || target.front() == '\'')) target = target.substr(1, target.size() - 2);
            std::string doc_lang;
            for (const Node* cur = node; cur; cur = cur->parent) {
                if (cur->is_element() && cur->has_attr("lang")) {
                    doc_lang = ascii_lower(trim_view(cur->attr("lang")));
                    break;
                }
            }
            if (doc_lang.empty()) doc_lang = "en";
            bool ok = (doc_lang == target) ||
                      (doc_lang.size() > target.size() && doc_lang.compare(0, target.size(), target) == 0 && doc_lang[target.size()] == '-');
            if (!ok) return false;
        } else if (p.rfind("has(", 0) == 0 && p.back() == ')') {
            std::string_view raw = trim_view(std::string_view(p).substr(4, p.size() - 5));
            bool found = false;
            size_t seg_s = 0;
            int par = 0, brk = 0;
            for (size_t i = 0; i <= raw.size() && !found; ++i) {
                if (i < raw.size()) {
                    char c = raw[i];
                    if (c == '(') ++par; else if (c == ')' && par > 0) --par;
                    else if (c == '[') ++brk; else if (c == ']' && brk > 0) --brk;
                }
                if (i == raw.size() || (raw[i] == ',' && par == 0 && brk == 0)) {
                    std::string_view rel = trim_view(raw.substr(seg_s, i - seg_s));
                    seg_s = i + 1;
                    if (rel.empty()) continue;
                    char lead = rel[0];
                    if (lead == '>') {
                        auto inner = parse_selector_list_cached(trim_view(rel.substr(1)));
                        if (inner && !inner->empty()) {
                            for (const auto& ch : node->children)
                                if (ch->is_element() && matches_selector_list(ch.get(), *inner)) { found = true; break; }
                        }
                    } else if (lead == '+') {
                        auto inner = parse_selector_list_cached(trim_view(rel.substr(1)));
                        if (inner && !inner->empty()) {
                            if (const Node* sib = node->next_element_sibling())
                                if (matches_selector_list(sib, *inner)) found = true;
                        }
                    } else if (lead == '~') {
                        auto inner = parse_selector_list_cached(trim_view(rel.substr(1)));
                        if (inner && !inner->empty()) {
                            for (const Node* sib = node->next_element_sibling(); sib; sib = sib->next_element_sibling())
                                if (matches_selector_list(sib, *inner)) { found = true; break; }
                        }
                    } else {
                        auto inner = parse_selector_list_cached(rel);
                        if (inner && !inner->empty()) {
                            int visited = 0;
                            std::function<bool(const Node*)> search_desc = [&](const Node* cur) -> bool {
                                for (const auto& ch : cur->children) {
                                    if (!ch->is_element()) continue;
                                    if (++visited > 256) return false;
                                    if (matches_selector_list(ch.get(), *inner)) return true;
                                    if (search_desc(ch.get())) return true;
                                }
                                return false;
                            };
                            found = search_desc(node);
                        }
                    }
                }
            }
            if (!found) return false;
        } else if (p.rfind("not(", 0) == 0 && p.back() == ')') {
            auto inner = pre_sel ? pre_sel : parse_selector_list_cached(std::string_view(p).substr(4, p.size() - 5));
            if (inner) {
                bool any_hit = false;
                for (const auto& isel : *inner) {
                    if (scope_root ? matches_selector_scoped(node, isel, scope_root, shadow_host, PseudoElement::None, doc_hash)
                                   : matches_selector(node, isel, doc_hash)) { any_hit = true; break; }
                }
                if (any_hit) return false;
            }
        } else if ((p.rfind("is(", 0) == 0 || p.rfind("where(", 0) == 0) && p.back() == ')') {
            auto inner = pre_sel;
            if (!inner) {
                size_t open = p.find('(');
                inner = parse_selector_list_cached(std::string_view(p).substr(open + 1, p.size() - open - 2));
            }
            if (!inner) return false;
            bool any_hit = false;
            for (const auto& isel : *inner) {
                if (scope_root ? matches_selector_scoped(node, isel, scope_root, shadow_host, PseudoElement::None, doc_hash)
                               : matches_selector(node, isel, doc_hash)) { any_hit = true; break; }
            }
            if (!any_hit) return false;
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

bool match_from(const Node* node, const ComplexSelector& sel, size_t idx,
                PseudoElement expected_pe = PseudoElement::None, const Node* shadow_host = nullptr,
                std::string_view doc_hash = {}, const Node* slotted_node = nullptr,
                const Node* scope_root = nullptr) {
    if (!match_simple(node, sel.parts[idx], expected_pe, shadow_host, doc_hash, slotted_node, scope_root)) return false;
    if (idx == 0) return true;

    auto shadow_parent = [shadow_host](const Node* n) -> const Node* {
        if (!n) return nullptr;
        if (shadow_host && n == shadow_host) return nullptr;
        const Node* p = n->parent;
        if (p && p->shadow_host) return p->shadow_host;
        return p;
    };

    Combinator comb = sel.combinators[idx - 1];
    switch (comb) {
    case Combinator::Child: {
        const Node* p = shadow_parent(node);
        return p && match_from(p, sel, idx - 1, PseudoElement::None, shadow_host, doc_hash, nullptr, scope_root);
    }
    case Combinator::Descendant:
        for (const Node* p = shadow_parent(node); p; p = shadow_parent(p))
            if (match_from(p, sel, idx - 1, PseudoElement::None, shadow_host, doc_hash, nullptr, scope_root)) return true;
        return false;
    case Combinator::Adjacent:
        return node->prev_element_sibling() && match_from(node->prev_element_sibling(), sel, idx - 1, PseudoElement::None, shadow_host, doc_hash, nullptr, scope_root);
    case Combinator::Sibling:
        for (const Node* s = node->prev_element_sibling(); s; s = s->prev_element_sibling())
            if (match_from(s, sel, idx - 1, PseudoElement::None, shadow_host, doc_hash, nullptr, scope_root)) return true;
        return false;
    case Combinator::None:
        return false;
    }
    return false;
}

std::vector<ComplexSelector> parse_selector_list_uncached(std::string_view input, int depth) {
    std::vector<ComplexSelector> out;
    if (depth > 16) return out;
    size_t i = 0, n = input.size(), start = 0;
    int paren = 0, brack = 0;
    char q = 0;
    while (i <= n) {
        if (i < n) {
            char c = input[i];
            if (q) { if (c == '\\' && i + 1 < n) { i += 2; continue; } else if (c == q) q = 0; }
            else if (c == '"' || c == '\'') q = c;
            else if (c == '\\' && i + 1 < n) { i += 2; continue; }
            else if (c == '(') ++paren;
            else if (c == ')' && paren > 0) --paren;
            else if (c == '[') ++brack;
            else if (c == ']' && brack > 0) --brack;
        }
        if (i == n || (input[i] == ',' && paren == 0 && brack == 0 && !q)) {
            auto cs = parse_complex_selector(input.substr(start, i - start), depth);
            if (!cs.parts.empty()) out.push_back(std::move(cs));
            start = i + 1;
        }
        ++i;
    }
    return out;
}

SelectorListPtr parse_selector_list_cached(std::string_view input, int depth) {
    if (depth > 16) return {};
    std::string_view trimmed = trim_view(input);
    if (trimmed.empty()) return {};
    if (trimmed.size() > kMaxCachedSelectorLen) {
        return std::make_shared<const std::vector<ComplexSelector>>(
            parse_selector_list_uncached(trimmed, depth));
    }
    std::string key(trimmed);
    {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lock(g_selector_cache_mu);
#endif
        if (g_selector_cache) {
            auto it = g_selector_cache->find(key);
            if (it != g_selector_cache->end()) return it->second;
        }
    }
    // Parse outside the lock so nested :is()/:not()/:where()/:has() calls cannot deadlock.
    auto parsed = std::make_shared<const std::vector<ComplexSelector>>(
        parse_selector_list_uncached(trimmed, depth));
    {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lock(g_selector_cache_mu);
#endif
        if (!g_selector_cache) {
            g_selector_cache = new SelectorCacheMap();
            g_selector_cache->reserve(256);
        } else if (g_selector_cache->size() >= kMaxSelectorCacheEntries) {
            g_selector_cache->clear();
        }
        auto res = g_selector_cache->emplace(std::move(key), parsed);
        return res.first->second;
    }
}

bool is_plain_ident(std::string_view s) {
    if (s.empty()) return false;
    for (char c : s) {
        if (!(is_ascii_alpha(c) || is_ascii_digit(c) || c == '-' || c == '_' ||
              static_cast<uint8_t>(c) >= 0x80u)) {
            return false;
        }
    }
    return true;
}

bool is_plain_ascii_tag(std::string_view s) {
    if (s.empty()) return false;
    char c0 = s[0];
    if (!(is_ascii_alpha(c0) || c0 == '_' || c0 == '-')) return false;
    for (size_t i = 1; i < s.size(); ++i) {
        char c = s[i];
        if (!(is_ascii_alpha(c) || is_ascii_digit(c) || c == '-' || c == '_')) return false;
    }
    return true;
}

std::string_view lower_into_buf(std::string_view s, char (&buf)[64], std::string& heap) {
    bool has_upper = false;
    for (char c : s) {
        if (c >= 'A' && c <= 'Z') { has_upper = true; break; }
    }
    if (!has_upper) return s;
    if (s.size() <= sizeof(buf)) {
        for (size_t i = 0; i < s.size(); ++i) buf[i] = ascii_lower_char(s[i]);
        return std::string_view(buf, s.size());
    }
    heap = ascii_lower(s);
    return heap;
}

Node* qs_id_rec(Node* n, std::string_view id) {
    if (!n) return nullptr;
    if (n->is_element() && n->id_attr() == id) return n;
    for (const auto& ch : n->children) {
        if (Node* hit = qs_id_rec(ch.get(), id)) return hit;
    }
    return nullptr;
}

void qsa_id_rec(Node* n, std::string_view id, std::vector<Node*>& out) {
    if (!n) return;
    if (n->is_element() && n->id_attr() == id) out.push_back(n);
    for (const auto& ch : n->children) qsa_id_rec(ch.get(), id, out);
}

Node* qs_class_rec(Node* n, std::string_view cls) {
    if (!n) return nullptr;
    if (n->is_element() && n->has_class(cls)) return n;
    for (const auto& ch : n->children) {
        if (Node* hit = qs_class_rec(ch.get(), cls)) return hit;
    }
    return nullptr;
}

void qsa_class_rec(Node* n, std::string_view cls, std::vector<Node*>& out) {
    if (!n) return;
    if (n->is_element() && n->has_class(cls)) out.push_back(n);
    for (const auto& ch : n->children) qsa_class_rec(ch.get(), cls, out);
}

Node* qs_tag_rec(Node* n, std::string_view tag) {
    if (!n) return nullptr;
    if (n->is_element() && n->tag == tag) return n;
    for (const auto& ch : n->children) {
        if (Node* hit = qs_tag_rec(ch.get(), tag)) return hit;
    }
    return nullptr;
}

void qsa_tag_rec(Node* n, std::string_view tag, std::vector<Node*>& out) {
    if (!n) return;
    if (n->is_element() && n->tag == tag) out.push_back(n);
    for (const auto& ch : n->children) qsa_tag_rec(ch.get(), tag, out);
}

Node* qs_attr_rec(Node* n, std::string_view attr) {
    if (!n) return nullptr;
    if (n->is_element() && n->has_attr(attr)) return n;
    for (const auto& ch : n->children) {
        if (Node* hit = qs_attr_rec(ch.get(), attr)) return hit;
    }
    return nullptr;
}

void qsa_attr_rec(Node* n, std::string_view attr, std::vector<Node*>& out) {
    if (!n) return;
    if (n->is_element() && n->has_attr(attr)) out.push_back(n);
    for (const auto& ch : n->children) qsa_attr_rec(ch.get(), attr, out);
}

Node* qs_rec(Node* n, const std::vector<ComplexSelector>& sels) {
    if (!n) return nullptr;
    if (n->is_element() && matches_selector_list(n, sels)) return n;
    for (const auto& ch : n->children) {
        if (Node* hit = qs_rec(ch.get(), sels)) return hit;
    }
    return nullptr;
}

void qsa_rec(Node* n, const std::vector<ComplexSelector>& sels, std::vector<Node*>& out) {
    if (!n) return;
    if (n->is_element() && matches_selector_list(n, sels)) out.push_back(n);
    for (const auto& ch : n->children) qsa_rec(ch.get(), sels, out);
}

} // namespace

bool eval_media_query(std::string_view mq, const MediaEnv& env) {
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
            if (eval_media_clause(mq.substr(start, i - start), env)) return true;
            start = i + 1;
        }
        ++i;
    }
    return false;
}

bool eval_media_query(std::string_view mq, float vw, float vh) {
    return eval_media_query(mq, MediaEnv{vw, vh, 1.0f, false});
}

std::vector<ComplexSelector> parse_selector_list(std::string_view input) {
    auto sels = parse_selector_list_cached(input);
    return sels ? *sels : std::vector<ComplexSelector>{};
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

Stylesheet parse_css(std::string_view css, const MediaEnv& env) {
    Stylesheet sheet;
    std::string clean = strip_comments(css);
    uint32_t order = 0;
    uint32_t anon_layer_id = 0;
    std::vector<ScopeCondition> scopes;
    parse_rules_into(clean, sheet, order, env, 0, {}, anon_layer_id, scopes);
    return sheet;
}

Stylesheet parse_css(std::string_view css, float viewport_w, float viewport_h) {
    return parse_css(css, MediaEnv{viewport_w, viewport_h, 1.0f, false});
}

bool matches_selector(const Node* node, const ComplexSelector& sel, std::string_view doc_hash) {
    if (sel.parts.empty()) return false;
    return match_from(node, sel, sel.parts.size() - 1, PseudoElement::None, nullptr, doc_hash);
}

bool matches_selector_pseudo(const Node* node, const ComplexSelector& sel, PseudoElement pe, std::string_view doc_hash) {
    if (sel.parts.empty()) return false;
    return match_from(node, sel, sel.parts.size() - 1, pe, nullptr, doc_hash);
}

bool matches_selector_in_shadow(const Node* node, const ComplexSelector& sel, const Node* shadow_host,
                                PseudoElement pe, std::string_view doc_hash) {
    if (sel.parts.empty()) return false;
    return match_from(node, sel, sel.parts.size() - 1, pe, shadow_host, doc_hash);
}

bool matches_selector_scoped(const Node* node, const ComplexSelector& sel, const Node* scope_root,
                             const Node* shadow_host, PseudoElement pe, std::string_view doc_hash) {
    if (sel.parts.empty()) return false;
    return match_from(node, sel, sel.parts.size() - 1, pe, shadow_host, doc_hash, nullptr, scope_root);
}

bool matches_rule_scopes(const Node* node, const std::vector<ScopeCondition>& scopes,
                         const Node*& out_scope_root, uint32_t& out_proximity,
                         std::string_view doc_hash) {
    out_scope_root = nullptr;
    out_proximity = UINT32_MAX;
    if (scopes.empty()) return true;
    if (!node || !node->is_element()) return false;

    std::vector<const Node*> chain;
    for (const Node* cur = node; cur; cur = cur->parent) {
        if (cur->is_element()) chain.push_back(cur);
        if (cur->shadow_host) break;
    }
    if (chain.empty()) return false;

    const Node* inner_root = nullptr;
    uint32_t inner_prox = UINT32_MAX;

    for (const auto& sc : scopes) {
        bool matched_sc = false;
        const Node* sc_root = nullptr;
        uint32_t sc_prox = UINT32_MAX;

        if (sc.root.empty()) {
            // Implicit document-root scope (or limit-only scope)
            sc_root = chain.back();
            sc_prox = static_cast<uint32_t>(chain.size() - 1);
            bool blocked = false;
            if (!sc.limit.empty()) {
                for (size_t j = 0; j < chain.size(); ++j) {
                    for (const auto& lsel : sc.limit) {
                        if (matches_selector_scoped(chain[j], lsel, sc_root, nullptr, PseudoElement::None, doc_hash)) {
                            blocked = true;
                            break;
                        }
                    }
                    if (blocked) break;
                }
            }
            matched_sc = !blocked;
        } else {
            // Find closest ancestor-or-self R matching sc.root without a sc.limit boundary between node and R
            for (size_t i = 0; i < chain.size(); ++i) {
                const Node* R = chain[i];
                if (!matches_selector_list(R, sc.root, doc_hash)) continue;
                bool blocked = false;
                if (!sc.limit.empty()) {
                    for (size_t j = 0; j < i; ++j) {
                        for (const auto& lsel : sc.limit) {
                            if (matches_selector_scoped(chain[j], lsel, R, nullptr, PseudoElement::None, doc_hash)) {
                                blocked = true;
                                break;
                            }
                        }
                        if (blocked) break;
                    }
                }
                if (!blocked) {
                    matched_sc = true;
                    sc_root = R;
                    sc_prox = static_cast<uint32_t>(i);
                    break;
                }
            }
        }
        if (!matched_sc) return false;
        inner_root = sc_root;
        inner_prox = sc_prox;
    }

    out_scope_root = inner_root;
    out_proximity = inner_prox;
    return true;
}

bool matches_slotted_selector(const Node* slotted_node, const Node* slot_node,
                              const ComplexSelector& sel, const Node* shadow_host,
                              std::string_view doc_hash) {
    if (!slotted_node || !slotted_node->is_element() || !slot_node || sel.parts.empty()) return false;
    if (sel.parts.back().pseudo_element != PseudoElement::Slotted) return false;
    return match_from(slot_node, sel, sel.parts.size() - 1, PseudoElement::Slotted, shadow_host, doc_hash, slotted_node);
}

bool matches_selector_list(const Node* node, const std::vector<ComplexSelector>& sels, std::string_view doc_hash) {
    for (const auto& s : sels)
        if (matches_selector(node, s, doc_hash)) return true;
    return false;
}

Node* query_selector(Node* root, std::string_view selector) {
    if (!root) return nullptr;
    std::string_view s = trim_view(selector);
    if (s.empty()) return nullptr;
    if (s[0] == '#' && is_plain_ident(s.substr(1))) {
        std::string_view id = s.substr(1);
        if (root->owner_doc && root == root->owner_doc->root.get()) {
            return root->owner_doc->get_element_by_id(id);
        }
        return qs_id_rec(root, id);
    }
    if (s[0] == '.' && is_plain_ident(s.substr(1))) {
        return qs_class_rec(root, s.substr(1));
    }
    if (is_plain_ascii_tag(s)) {
        char buf[64];
        std::string heap;
        return qs_tag_rec(root, lower_into_buf(s, buf, heap));
    }
    if (s.size() >= 3 && s.front() == '[' && s.back() == ']') {
        std::string_view inner = trim_view(s.substr(1, s.size() - 2));
        if (is_plain_ident(inner)) {
            char buf[64];
            std::string heap;
            return qs_attr_rec(root, lower_into_buf(inner, buf, heap));
        }
    }
    auto sels = parse_selector_list_cached(s);
    if (!sels || sels->empty()) return nullptr;
    return qs_rec(root, *sels);
}

std::vector<Node*> query_selector_all(Node* root, std::string_view selector) {
    std::vector<Node*> out;
    if (!root) return out;
    std::string_view s = trim_view(selector);
    if (s.empty()) return out;
    if (s[0] == '#' && is_plain_ident(s.substr(1))) {
        qsa_id_rec(root, s.substr(1), out);
        return out;
    }
    if (s[0] == '.' && is_plain_ident(s.substr(1))) {
        qsa_class_rec(root, s.substr(1), out);
        return out;
    }
    if (is_plain_ascii_tag(s)) {
        char buf[64];
        std::string heap;
        qsa_tag_rec(root, lower_into_buf(s, buf, heap), out);
        return out;
    }
    if (s.size() >= 3 && s.front() == '[' && s.back() == ']') {
        std::string_view inner = trim_view(s.substr(1, s.size() - 2));
        if (is_plain_ident(inner)) {
            char buf[64];
            std::string heap;
            qsa_attr_rec(root, lower_into_buf(inner, buf, heap), out);
            return out;
        }
    }
    auto sels = parse_selector_list_cached(s);
    if (sels && !sels->empty()) qsa_rec(root, *sels, out);
    return out;
}

} // namespace brwsr
