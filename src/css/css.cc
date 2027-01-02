// CSS3/4 stylesheet parser (escapes, @layer, @supports, @media L4, :is/:where/:not)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "css/css.h"
#include "css/rules.h"
#include "css/invalidation.h"
#include "css/style.h"
#include "css/svg_values.h"
#include "core/str.h"
#include "core/url.h"
#include "html/form_values.h"
#include "platform/display_geometry.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <climits>
#include <cmath>
#include <functional>
#include <limits>
#include <memory>
#include <unordered_map>
#include <utility>
#ifndef BRWSR_KRNL
#include <mutex>
#endif

namespace brwsr {

namespace {

std::atomic<uint64_t> g_next_sheet_id{1};

// Of the style sheet that is being parsed: @namespace prefix -> URL
using NamespaceMap = std::unordered_map<std::string, std::string>;

#ifndef BRWSR_KRNL
thread_local MatchMemo* g_match_memo = nullptr;
thread_local const Node* g_match_subject = nullptr;
thread_local bool g_match_shared = false; // the result is kept for other elements, too
thread_local NamespaceMap* g_namespaces = nullptr;
#else
MatchMemo* g_match_memo = nullptr;
const Node* g_match_subject = nullptr;
bool g_match_shared = false;
NamespaceMap* g_namespaces = nullptr;
#endif

bool parse_strict_an_plus_b_int(std::string_view s, int& out) {
    s = trim_view(s);
    if (s.empty()) return false;
    size_t i = 0;
    if (s[i] == '+' || s[i] == '-') ++i;
    if (i >= s.size()) return false;
    for (; i < s.size(); ++i) {
        if (!is_ascii_digit(s[i])) return false;
    }
    // Out-of-range integers clamp to the representable range (CSS Syntax L3 §4.3.13)
    const long long v = std::strtoll(std::string(s).c_str(), nullptr, 10);
    out = static_cast<int>(std::clamp<long long>(v, INT_MIN, INT_MAX));
    return true;
}

bool parse_an_plus_b_coeff(std::string_view expr, int& out_a, int& out_b) {
    std::string_view s = trim_view(expr);
    if (s.empty()) return false;
    if (ascii_ieq(s, "odd"))  { out_a = 2; out_b = 1; return true; }
    if (ascii_ieq(s, "even")) { out_a = 2; out_b = 0; return true; }
    size_t npos = std::string_view::npos;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == 'n' || s[i] == 'N') { npos = i; break; }
    }
    if (npos == std::string_view::npos) {
        int target = 0;
        if (!parse_strict_an_plus_b_int(s, target)) return false;
        out_a = 0;
        out_b = target;
        return true;
    }
    int a = 1, b = 0;
    std::string_view sa = trim_view(s.substr(0, npos));
    if (sa.empty() || sa == "+") a = 1;
    else if (sa == "-") a = -1;
    else if (!parse_strict_an_plus_b_int(sa, a)) return false;

    std::string sb;
    for (char c : s.substr(npos + 1))
        if (!is_ascii_space(c)) sb.push_back(c);
    if (!sb.empty() && !parse_strict_an_plus_b_int(sb, b)) return false;
    out_a = a;
    out_b = b;
    return true;
}

// Split CSS Selectors Level 4 `<An+B> of <selector-list>` inside :nth-child() / :nth-last-child().
void split_nth_of_selector(std::string_view inner, std::string_view& out_anb, std::string_view& out_of_sel) {
    out_anb = trim_view(inner);
    out_of_sel = {};
    int paren = 0, bracket = 0;
    char quote = 0;
    for (size_t i = 0; i + 3 < out_anb.size(); ++i) {
        char c = out_anb[i];
        if (quote) {
            if (c == '\\' && i + 1 < out_anb.size()) { ++i; continue; }
            if (c == quote) quote = 0;
            continue;
        }
        if (c == '"' || c == '\'') { quote = c; continue; }
        if (c == '(') { ++paren; continue; }
        if (c == ')' && paren > 0) { --paren; continue; }
        if (c == '[') { ++bracket; continue; }
        if (c == ']' && bracket > 0) { --bracket; continue; }
        if (paren == 0 && bracket == 0 && is_ascii_space(c) &&
            (out_anb[i + 1] == 'o' || out_anb[i + 1] == 'O') &&
            (out_anb[i + 2] == 'f' || out_anb[i + 2] == 'F') &&
            is_ascii_space(out_anb[i + 3])) {
            out_of_sel = trim_view(out_anb.substr(i + 4));
            out_anb = trim_view(out_anb.substr(0, i));
            return;
        }
    }
}

inline bool match_an_plus_b(int a, int b, int idx) {
    if (a == 0) return idx == b;
    const int64_t diff = static_cast<int64_t>(idx) - b;
    return (diff % a == 0) && (diff / a >= 0);
}

template <size_t N>
bool one_of(std::string_view s, const std::string_view (&names)[N]) {
    return std::find(std::begin(names), std::end(names), s) != std::end(names);
}

// CSS Anchor Positioning 1 5.4
bool is_position_try_property(std::string_view p) {
    static constexpr std::string_view kNames[] = {"left", "right", "top", "bottom", "width", "height", "inline-size", "block-size", "align-self", "justify-self", "place-self", "position-anchor", "position-area"};
    return p.starts_with("inset") || p.starts_with("margin") || p.starts_with("min-") || p.starts_with("max-") || one_of(p, kNames);
}

// Pseudo-classes that make a selector valid although no element is ever in that state here.
bool is_unmatched_pseudo_class(std::string_view p) {
    static constexpr std::string_view kNames[] = {
        "autofill", "-webkit-autofill",
        "picture-in-picture", "past", "future", "target-current",
        // Parts of ::-webkit-scrollbar
        "horizontal", "vertical", "increment", "decrement", "start", "end", "double-button", "single-button", "no-button", "corner-present",
        "window-inactive"};
    const size_t open = p.find('(');
    return one_of(p.substr(0, open == std::string_view::npos ? open : open + 1), kNames);
}

bool is_pseudo_element_name(std::string_view p) {
    static constexpr std::string_view kNames[] = {
        "first-line", "first-letter", "marker", "placeholder", "selection", "backdrop", "file-selector-button", "cue",
        "target-text", "spelling-error", "grammar-error", "search-text", "details-content", "checkmark", "picker-icon",
        "column", "scroll-marker", "scroll-marker-group", "view-transition", "cue(", "part(", "highlight(", "picker(",
        "scroll-button(", "view-transition-group(", "view-transition-image-pair(", "view-transition-old(",
        "view-transition-new("};
    const size_t open = p.find('(');
    return p.rfind("-webkit-", 0) == 0 || one_of(p.substr(0, open == std::string_view::npos ? open : open + 1), kNames);
}

std::string read_css_ident(std::string_view s, size_t& pos);

ParsedPseudo parse_pseudo_entry(std::string_view p) {
    ParsedPseudo pp;
    if (p.empty()) return pp;
    if (is_unmatched_pseudo_class(p)) {
        pp.kind = ParsedPseudo::Kind::Never;
        return pp;
    }
    const bool has_paren = (p.back() == ')' && p.find('(') != std::string_view::npos);
    if (!has_paren) {
        switch (p[0]) {
        case '-':
            if (p == "-webkit-any-link") pp.kind = ParsedPseudo::Kind::Link;
            else if (p == "-webkit-full-screen") pp.kind = ParsedPseudo::Kind::Fullscreen;
            else if (p == "-brwsr-no-picture") pp.kind = ParsedPseudo::Kind::NoPicture;
            break;
        case 'a':
            if (p == "active") pp.kind = ParsedPseudo::Kind::Active;
            else if (p == "any-link") pp.kind = ParsedPseudo::Kind::Link;
            else if (p == "active-view-transition") pp.kind = ParsedPseudo::Kind::ViewTransition;
            break;
        case 'c':
            if (p == "checked") pp.kind = ParsedPseudo::Kind::Checked;
            break;
        case 'd':
            if (p == "disabled") pp.kind = ParsedPseudo::Kind::Disabled;
            else if (p == "default") pp.kind = ParsedPseudo::Kind::Default;
            else if (p == "defined") pp.kind = ParsedPseudo::Kind::Defined;
            break;
        case 'e':
            if (p == "empty") pp.kind = ParsedPseudo::Kind::Empty;
            else if (p == "enabled") pp.kind = ParsedPseudo::Kind::Enabled;
            break;
        case 'f':
            if (p == "focus") pp.kind = ParsedPseudo::Kind::Focus;
            else if (p == "focus-visible") pp.kind = ParsedPseudo::Kind::FocusVisible;
            else if (p == "focus-within") pp.kind = ParsedPseudo::Kind::FocusWithin;
            else if (p == "first-child") pp.kind = ParsedPseudo::Kind::FirstChild;
            else if (p == "first-of-type") pp.kind = ParsedPseudo::Kind::FirstOfType;
            else if (p == "fullscreen") pp.kind = ParsedPseudo::Kind::Fullscreen;
            break;
        case 'h':
            if (p == "hover") pp.kind = ParsedPseudo::Kind::Hover;
            else if (p == "host") pp.kind = ParsedPseudo::Kind::Host;
            break;
        case 'i':
            if (p == "indeterminate") pp.kind = ParsedPseudo::Kind::Indeterminate;
            else if (p == "invalid") pp.kind = ParsedPseudo::Kind::Invalid;
            else if (p == "in-range") pp.kind = ParsedPseudo::Kind::InRange;
            break;
        case 'l':
            if (p == "last-child") pp.kind = ParsedPseudo::Kind::LastChild;
            else if (p == "last-of-type") pp.kind = ParsedPseudo::Kind::LastOfType;
            else if (p == "link") pp.kind = ParsedPseudo::Kind::Link;
            break;
        case 'o':
            if (p == "open") pp.kind = ParsedPseudo::Kind::Open;
            else if (p == "only-child") pp.kind = ParsedPseudo::Kind::OnlyChild;
            else if (p == "only-of-type") pp.kind = ParsedPseudo::Kind::OnlyOfType;
            else if (p == "optional") pp.kind = ParsedPseudo::Kind::Optional;
            else if (p == "out-of-range") pp.kind = ParsedPseudo::Kind::OutOfRange;
            break;
        case 'p':
            if (p == "placeholder-shown") pp.kind = ParsedPseudo::Kind::PlaceholderShown;
            else if (p == "popover-open") pp.kind = ParsedPseudo::Kind::PopoverOpen;
            break;
        case 'm':
            if (p == "modal") pp.kind = ParsedPseudo::Kind::Modal;
            break;
        case 'r':
            if (p == "root") pp.kind = ParsedPseudo::Kind::Root;
            else if (p == "required") pp.kind = ParsedPseudo::Kind::Required;
            else if (p == "read-only") pp.kind = ParsedPseudo::Kind::ReadOnly;
            else if (p == "read-write") pp.kind = ParsedPseudo::Kind::ReadWrite;
            break;
        case 's':
            if (p == "scope") pp.kind = ParsedPseudo::Kind::Scope;
            break;
        case 't':
            if (p == "target") pp.kind = ParsedPseudo::Kind::Target;
            break;
        case 'v':
            if (p == "visited") pp.kind = ParsedPseudo::Kind::Visited;
            else if (p == "valid") pp.kind = ParsedPseudo::Kind::Valid;
            break;
        case 'u':
            if (p == "user-valid") pp.kind = ParsedPseudo::Kind::UserValid;
            else if (p == "user-invalid") pp.kind = ParsedPseudo::Kind::UserInvalid;
            break;
        default:
            break;
        }
        return pp;
    }

    if (p.rfind("not(", 0) == 0) {
        pp.kind = ParsedPseudo::Kind::Not;
    } else if (p.rfind("is(", 0) == 0 || p.rfind("where(", 0) == 0) {
        pp.kind = ParsedPseudo::Kind::IsOrWhere;
    } else if (p.rfind("has(", 0) == 0) {
        pp.kind = ParsedPseudo::Kind::Has;
    } else if (p.rfind("host(", 0) == 0) {
        pp.kind = ParsedPseudo::Kind::HostFn;
    } else if (p.rfind("host-context(", 0) == 0) {
        pp.kind = ParsedPseudo::Kind::HostContextFn;
    } else if (p.rfind("slotted(", 0) == 0) {
        pp.kind = ParsedPseudo::Kind::SlottedFn;
    } else if (p.rfind("nth-child(", 0) == 0) {
        pp.kind = ParsedPseudo::Kind::NthChild;
        std::string_view anb, of_sel;
        split_nth_of_selector(p.substr(10, p.size() - 11), anb, of_sel);
        pp.nth_valid = parse_an_plus_b_coeff(anb, pp.nth_a, pp.nth_b);
        if (!of_sel.empty()) pp.arg.assign(of_sel);
    } else if (p.rfind("nth-last-child(", 0) == 0) {
        pp.kind = ParsedPseudo::Kind::NthLastChild;
        std::string_view anb, of_sel;
        split_nth_of_selector(p.substr(15, p.size() - 16), anb, of_sel);
        pp.nth_valid = parse_an_plus_b_coeff(anb, pp.nth_a, pp.nth_b);
        if (!of_sel.empty()) pp.arg.assign(of_sel);
    } else if (p.rfind("nth-of-type(", 0) == 0) {
        pp.kind = ParsedPseudo::Kind::NthOfType;
        pp.nth_valid = parse_an_plus_b_coeff(p.substr(12, p.size() - 13), pp.nth_a, pp.nth_b);
    } else if (p.rfind("nth-last-of-type(", 0) == 0) {
        pp.kind = ParsedPseudo::Kind::NthLastOfType;
        pp.nth_valid = parse_an_plus_b_coeff(p.substr(17, p.size() - 18), pp.nth_a, pp.nth_b);
    } else if (p.rfind("dir(", 0) == 0) {
        std::string_view d = trim_view(p.substr(4, p.size() - 5));
        if (ascii_ieq(d, "rtl")) pp.kind = ParsedPseudo::Kind::DirRtl;
        else if (ascii_ieq(d, "ltr")) pp.kind = ParsedPseudo::Kind::DirLtr;
        else if (!d.empty()) pp.kind = ParsedPseudo::Kind::Never;
    } else if (p.rfind("state(", 0) == 0) {
        const std::string_view name = trim_view(p.substr(6, p.size() - 7));
        size_t end = 0;
        pp.arg = read_css_ident(name, end);
        if (!pp.arg.empty() && end == name.size()) pp.kind = ParsedPseudo::Kind::State;
    } else if (p.starts_with("active-view-transition-type(")) {
        const std::string_view list = p.substr(p.find('(') + 1);
        bool ok = true;
        for (size_t at = 0; ok;) {
            while (at < list.size() && is_ascii_space(list[at])) ++at;
            const size_t from = at;
            pp.types.push_back(read_css_ident(list, at));
            ok = at > from;
            while (at < list.size() && is_ascii_space(list[at])) ++at;
            if (at >= list.size() || list[at] != ',') {
                ok &= at + 1 == list.size();
                break;
            }
            ++at;
        }
        if (ok) pp.kind = ParsedPseudo::Kind::ViewTransition;
    } else if (p.rfind("lang(", 0) == 0) {
        std::string_view raw_t = trim_view(p.substr(5, p.size() - 6));
        if (!raw_t.empty()) pp.kind = ParsedPseudo::Kind::Lang;
        if (raw_t.size() >= 2 && (raw_t.front() == '"' || raw_t.front() == '\''))
            raw_t = raw_t.substr(1, raw_t.size() - 2);
        pp.arg = ascii_lower(raw_t);
    }
    return pp;
}

using SelectorListPtr = std::shared_ptr<const std::vector<ComplexSelector>>;
using SelectorCacheMap = std::unordered_map<std::string, SelectorListPtr>;

#ifndef BRWSR_KRNL
std::mutex g_selector_cache_mu;
#endif
SelectorCacheMap* g_selector_cache = nullptr;
constexpr size_t kMaxSelectorCacheEntries = 1024;
constexpr size_t kMaxCachedSelectorLen = 2048;

// `nest` is the selector list of the enclosing style rule, which `&` stands for (CSS Nesting L1).
// An invalid selector makes the whole list invalid (empty); a forgiving list only drops that selector.
SelectorListPtr parse_selector_list_cached(std::string_view input, int depth = 0, const SelectorListPtr* nest = nullptr,
                                           bool forgiving = false);
bool has_nest_selector(std::string_view s);
std::vector<ComplexSelector> parse_selector_list_uncached(std::string_view input, int depth = 0,
                                                          const SelectorListPtr* nest = nullptr, bool forgiving = false);
ComplexSelector parse_complex_selector(std::string_view raw, int depth = 0, const SelectorListPtr* nest = nullptr);

// A comment parts two tokens, as in 1px/**/2px; in selectors a space would be a combinator
enum class CommentGap : uint8_t { None, InValues, Everywhere };
std::string strip_comments(std::string_view css, CommentGap gap = CommentGap::None) {
    bool spaced = gap == CommentGap::Everywhere;
    std::string out;
    out.reserve(css.size());
    size_t i = 0, n = css.size();
    while (i < n) {
        if (css[i] == '\\' || css[i] == '"' || css[i] == '\'' || css[i] == '(') {
            const size_t end = css_token_end(css, i);
            out.append(css.substr(i, end - i));
            i = end;
            continue;
        }
        if (i + 1 < n && css[i] == '/' && css[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(css[i] == '*' && css[i + 1] == '/')) ++i;
            i = (i + 1 < n) ? (i + 2) : n;
            if (spaced) out.push_back(' ');
            continue;
        }
        if (gap == CommentGap::InValues) spaced = css[i] == ':' || (spaced && css[i] != ';' && css[i] != '{' && css[i] != '}');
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
                append_utf8(out, cp == 0 || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu) ? 0xFFFDu : cp);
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

// As read_css_ident(), but false where the CSS syntax starts no identifier: `1a`, `-`, `-1`.
bool read_ident_token(std::string_view s, size_t& pos, std::string& out) {
    auto starts_name = [&](size_t i) {
        return i < s.size() && (is_ascii_alpha(s[i]) || s[i] == '_' || static_cast<uint8_t>(s[i]) >= 0x80u ||
                                (s[i] == '\\' && i + 1 < s.size()));
    };
    const bool dash = pos < s.size() && s[pos] == '-';
    if (!starts_name(pos + dash) && !(dash && pos + 1 < s.size() && s[pos + 1] == '-')) return false;
    out = read_css_ident(s, pos);
    return !out.empty();
}

// ::view-transition and the four that take a name, classes or both
bool parse_transition_part(std::string_view p, SimpleSelector& out) {
    auto part = std::make_shared<TransitionPart>();
    const size_t open = p.find('(');
    part->tag = "::" + std::string(p.substr(0, open));
    const bool named = part->tag == "::view-transition-group" || part->tag == "::view-transition-image-pair" || part->tag == "::view-transition-old" || part->tag == "::view-transition-new";
    if (named != (open != std::string_view::npos) || (!named && part->tag != "::view-transition")) return false;
    if (named) {
        const std::string_view arg = trim_view(p.substr(open + 1, p.size() - open - 2));
        size_t at = 0;
        if (arg.starts_with('*')) part->name = "*", at = 1;
        else if (!arg.starts_with('.') && !read_ident_token(arg, at, part->name)) return false;
        while (at < arg.size())
            if (arg[at] != '.' || !read_ident_token(arg, ++at, part->classes.emplace_back())) return false;
        if (part->name.empty() && part->classes.empty()) return false;
    }
    out.pseudo_element = PseudoElement::ViewTransition;
    out.transition = std::move(part);
    return true;
}

// `prefix|` before a type or attribute name: 0 = none, 1 = any, 2 = none allowed, 3 = that of `url`, -1 = not declared.
int read_namespace_prefix(std::string_view s, size_t& pos, std::string& url) {
    size_t p = pos;
    std::string name;
    const bool any = p < s.size() && s[p] == '*';
    if (any) ++p;
    else read_ident_token(s, p, name);
    if (p >= s.size() || s[p] != '|' || (p + 1 < s.size() && (s[p + 1] == '=' || s[p + 1] == '|'))) return 0;
    pos = p + 1;
    if (name.empty()) return any ? 1 : 2;
    const auto it = g_namespaces ? g_namespaces->find(name) : NamespaceMap::iterator{};
    if (!g_namespaces || it == g_namespaces->end()) return -1;
    url = it->second;
    return 3;
}

// The parser puts elements in their namespace by the tag
std::string_view element_namespace(const Node* node) {
    for (const Node* n = node; n; n = n->parent) {
        if (n->tag == "svg") return "http://www.w3.org/2000/svg";
        if (n->tag == "math") return "http://www.w3.org/1998/Math/MathML";
        if (n != node && n->tag == "foreignobject") break;
    }
    return "http://www.w3.org/1999/xhtml";
}

constexpr std::string_view kNestPseudo = "is(&)";

// False for an invalid compound selector.
bool parse_simple_selector(std::string_view s, size_t& pos, SimpleSelector& out, bool nested) {
    size_t n = s.size();
    bool any = false;

    auto never = [&out] {
        out.parsed_pseudos.emplace_back().kind = ParsedPseudo::Kind::Never;
        out.pseudos.emplace_back();
    };
    std::string name, url;
    int ns = read_namespace_prefix(s, pos, url);
    if (ns < 0) return false;
    if (ns == 0 && g_namespaces && pos < n && (s[pos] == '*' || !nested)) // the default one, also of a compound without a type
        if (const auto it = g_namespaces->find(std::string()); it != g_namespaces->end()) url = it->second;
    if (ns == 2) never();
    if (!url.empty()) {
        out.parsed_pseudos.emplace_back().kind = ParsedPseudo::Kind::Namespace;
        out.parsed_pseudos.back().arg = url;
        out.pseudos.emplace_back();
    }
    if (pos < n && s[pos] == '*') {
        out.tag = "*";
        ++pos;
        any = true;
    } else if (read_ident_token(s, pos, name)) {
        out.tag = ascii_lower(name);
        any = true;
    } else if (ns != 0) {
        return false;
    }

    while (pos < n) {
        char c = s[pos];
        // Only pseudo-classes and further pseudo-elements may follow a pseudo-element
        if (out.pseudo_element != PseudoElement::None && (c == '&' || c == '#' || c == '.' || c == '[')) return false;
        if (c == '&') {
            ++pos;
            any = true;
            // Repeated `&` match the same list; only their specificity adds up.
            if (out.nest_refs++ > 0) continue;
            const std::string_view name = nested ? kNestPseudo : std::string_view("scope");
            if (!nested) out.has_scope_pseudo = true;
            out.parsed_pseudos.push_back(parse_pseudo_entry(name));
            out.pseudos.emplace_back(name);
        } else if (c == '#') {
            if (!read_ident_token(s, ++pos, name)) return false;
            out.id = std::move(name);
            any = true;
        } else if (c == '.') {
            if (!read_ident_token(s, ++pos, name)) return false;
            out.classes.push_back(std::move(name));
            any = true;
        } else if (c == '[') {
            ++pos;
            while (pos < n && is_ascii_space(s[pos])) ++pos;
            AttrMatcher am;
            const int attr_ns = read_namespace_prefix(s, pos, url);
            if (attr_ns < 0) return false;
            if (attr_ns == 3) never(); // such attributes have their prefix in the name
            if (!read_ident_token(s, pos, name)) return false;
            am.name = ascii_lower(name);
            while (pos < n && is_ascii_space(s[pos])) ++pos;
            if (pos < n && s[pos] != ']') {
                if (s[pos] == '=') { am.op = AttrMatcher::Op::Equals; ++pos; }
                else if (pos + 1 < n && s[pos + 1] == '=') {
                    if (s[pos] == '~') am.op = AttrMatcher::Op::Includes;
                    else if (s[pos] == '^') am.op = AttrMatcher::Op::Prefix;
                    else if (s[pos] == '$') am.op = AttrMatcher::Op::Suffix;
                    else if (s[pos] == '*') am.op = AttrMatcher::Op::Substring;
                    else if (s[pos] == '|') am.op = AttrMatcher::Op::DashMatch;
                    else return false;
                    pos += 2;
                } else {
                    return false;
                }
                while (pos < n && is_ascii_space(s[pos])) ++pos;
                if (pos < n && (s[pos] == '"' || s[pos] == '\'')) {
                    char q = s[pos++];
                    while (pos < n && s[pos] != q) {
                        if (s[pos] == '\\' && pos + 1 < n) ++pos;
                        am.value.push_back(s[pos++]);
                    }
                    if (pos < n) ++pos;
                } else if (!read_ident_token(s, pos, am.value)) {
                    return false;
                }
                while (pos < n && is_ascii_space(s[pos])) ++pos;
                if (pos < n && (s[pos] == 'i' || s[pos] == 'I')) { am.case_insensitive = true; ++pos; }
                else if (pos < n && (s[pos] == 's' || s[pos] == 'S')) ++pos;
                while (pos < n && is_ascii_space(s[pos])) ++pos;
            }
            if (pos < n && s[pos++] != ']') return false;
            out.attrs.push_back(std::move(am));
            any = true;
        } else if (c == ':') {
            if (any && ascii_istarts_with(s.substr(pos), "::part(")) break; // the next compound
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
                    if (ch == '\\' && pos < n) ++pos;
                    else if (q) { if (ch == q) q = 0; }
                    else if (ch == '"' || ch == '\'') q = ch;
                    else if (ch == '(') ++depth;
                    else if (ch == ')') --depth;
                }
                pname.append(s.substr(open, pos - open));
                if (depth > 0) pname.push_back(')'); // closed by the end of the input
                if (!dbl && pname.rfind("-webkit-any(", 0) == 0) pname.replace(0, 11, "is");
            }
            if (pname == "before") {
                out.pseudo_element = PseudoElement::Before;
            } else if (pname == "after") {
                out.pseudo_element = PseudoElement::After;
            } else if (dbl && (pname == "placeholder" || pname == "-webkit-input-placeholder")) {
                out.pseudo_element = PseudoElement::Placeholder;
            } else if (pname == "first-letter") {
                out.pseudo_element = PseudoElement::FirstLetter;
            } else if (dbl && pname == "marker") {
                out.pseudo_element = PseudoElement::Marker;
            } else if (dbl && pname == "backdrop") {
                out.pseudo_element = PseudoElement::Backdrop;
            } else if (dbl && (pname == "file-selector-button" || pname == "-webkit-file-upload-button")) {
                out.pseudo_element = PseudoElement::FileButton;
            } else if (dbl && pname == "-webkit-scrollbar") {
                out.pseudo_element = PseudoElement::Scrollbar;
            } else if (dbl && pname.rfind("slotted(", 0) == 0) {
                out.pseudo_element = PseudoElement::Slotted;
                ParsedPseudo pp = parse_pseudo_entry(pname);
                out.parsed_pseudos.push_back(std::move(pp));
                out.pseudos.push_back(std::move(pname));
            } else if (dbl && pname.rfind("part(", 0) == 0) {
                const std::string_view names = std::string_view(pname).substr(5, pname.size() - 6);
                for (size_t at = 0;;) {
                    while (at < names.size() && is_ascii_space(names[at])) ++at;
                    if (at >= names.size()) break;
                    if (!read_ident_token(names, at, out.part_names.emplace_back())) return false;
                }
                if (out.part_names.empty()) return false;
            } else if (dbl && pname.starts_with("view-transition")) {
                if (out.pseudo_element != PseudoElement::None || !parse_transition_part(pname, out)) return false;
            } else if (out.transition && pname == "only-child") { // of it, not of its element
                out.transition->only_child = true;
            } else if (dbl || pname == "first-line") {
                if (!is_pseudo_element_name(pname)) return false;
                out.pseudo_element = PseudoElement::Other;
            } else {
                ParsedPseudo pp = parse_pseudo_entry(pname);
                if (pp.kind == ParsedPseudo::Kind::Unknown || pp.kind == ParsedPseudo::Kind::SlottedFn) return false;
                if (pp.kind >= ParsedPseudo::Kind::NthChild && pp.kind <= ParsedPseudo::Kind::NthLastOfType && !pp.nth_valid)
                    return false;
                if (pp.kind == ParsedPseudo::Kind::Scope) out.has_scope_pseudo = true;
                else if (pp.kind == ParsedPseudo::Kind::Host || pp.kind == ParsedPseudo::Kind::HostFn || pp.kind == ParsedPseudo::Kind::HostContextFn)
                    out.has_host_pseudo = out.host_only = true;
                else if (pp.kind == ParsedPseudo::Kind::FirstOfType ||
                         pp.kind == ParsedPseudo::Kind::LastOfType ||
                         pp.kind == ParsedPseudo::Kind::OnlyOfType ||
                         pp.kind == ParsedPseudo::Kind::NthOfType ||
                         pp.kind == ParsedPseudo::Kind::NthLastOfType) {
                    out.has_nth_of_type = true;
                }
                out.parsed_pseudos.push_back(std::move(pp));
                out.pseudos.push_back(std::move(pname));
            }
            any = true;
        } else {
            break;
        }
    }
    return any;
}

// Bits demanded by every alternative of each :is()/:where()/`&` list in a compound.
uint64_t is_lists_bloom(const SimpleSelector& ss) {
    uint64_t bits = 0;
    for (size_t pi = 0; pi < ss.pseudo_selectors.size(); ++pi) {
        if (ss.parsed_pseudos[pi].kind != ParsedPseudo::Kind::IsOrWhere) continue;
        const auto& list = ss.pseudo_selectors[pi];
        if (!list || list->empty()) continue;
        uint64_t common = ~0ull;
        for (const auto& alt : *list) common &= alt.subject_bloom;
        bits |= common;
    }
    return bits;
}

uint64_t compound_bloom(const SimpleSelector& ss) {
    uint64_t bits = is_lists_bloom(ss);
    if (!ss.tag.empty() && ss.tag != "*") bits |= selector_bloom_bits('t', ss.tag);
    if (!ss.id.empty()) bits |= selector_bloom_bits('#', ss.id);
    for (const auto& cls : ss.classes) bits |= selector_bloom_bits('.', cls);
    return bits;
}

// What every alternative of each :is()/:where()/`&` list demands
void add_common_keys(SelectorKeys& out, const SimpleSelector& ss, SelectorKeys ComplexSelector::* of) {
    for (size_t pi = 0; pi < ss.pseudo_selectors.size(); ++pi) {
        if (ss.parsed_pseudos[pi].kind != ParsedPseudo::Kind::IsOrWhere) continue;
        const auto& list = ss.pseudo_selectors[pi];
        if (!list || list->empty()) continue;
        SelectorKeys common = list->front().*of;
        for (const auto& alt : *list) common.keep_common(alt.*of);
        for (const uint16_t k : common.keys)
            if (k) out.add(k);
    }
}

void add_names(SelectorKeys& out, const SimpleSelector& ss) {
    if (!ss.id.empty()) out.add(AncestorFilter::key(selector_hash('#', ss.id)));
    for (const auto& cls : ss.classes) out.add(AncestorFilter::key(selector_hash('.', cls)));
}

void add_tag(SelectorKeys& out, const SimpleSelector& ss) {
    if (!ss.tag.empty() && ss.tag != "*") out.add(AncestorFilter::key(selector_hash('t', ss.tag)));
}

// Compounds per selector; matching recurses once per compound. Longer selectors are invalid.
constexpr size_t kMaxCompounds = 1024;

// `:has(> x)` as a complete selector: the anchor element, the leading combinator and the rest.
ComplexSelector make_anchored_selector(Combinator lead, const ComplexSelector& rel) {
    ComplexSelector out;
    SimpleSelector anchor;
    anchor.has_host_pseudo = true; // a shadow host can be the anchor
    anchor.pseudos.emplace_back("has-anchor");
    anchor.parsed_pseudos.emplace_back().kind = ParsedPseudo::Kind::HasAnchor;
    anchor.pseudo_selectors.resize(1);
    out.parts.push_back(std::move(anchor));
    out.parts.insert(out.parts.end(), rel.parts.begin(), rel.parts.end());
    out.combinators.push_back(lead);
    out.combinators.insert(out.combinators.end(), rel.combinators.begin(), rel.combinators.end());
    return out;
}

// Nested lists that nest further lists multiply the matching cost per level unless results are cached.
void note_inner_list(ComplexSelector& cs, ParsedPseudo& pp, const std::vector<ComplexSelector>& list) {
    cs.has_inner_list = true;
    for (const auto& isel : list) {
        cs.has_nest_ref |= isel.has_nest_ref;
        pp.memoize |= isel.has_nest_ref || (isel.has_inner_list && isel.parts.size() > 1);
    }
}

// Whether a compound with :is(), :where() or `&` may match the shadow host, and whether nothing else
void note_host(SimpleSelector& ss, const std::vector<ComplexSelector>& list) {
    bool any = false, all = !list.empty();
    for (const auto& isel : list) {
        any |= isel.parts.back().has_host_pseudo;
        all &= isel.parts.back().host_only;
    }
    ss.has_host_pseudo |= any;
    ss.host_only |= all;
}

// Calls f with each trimmed part between top-level commas until it returns false; returns whether all passed.
template <class F>
bool split_selector_list(std::string_view input, F&& f) {
    int paren = 0, brack = 0;
    char q = 0;
    size_t start = 0;
    for (size_t i = 0; i < input.size(); ++i) {
        const char c = input[i];
        if (c == '\\') ++i;
        else if (q) { if (c == q) q = 0; }
        else if (c == '"' || c == '\'') q = c;
        else if (c == '(') ++paren;
        else if (c == ')' && paren > 0) --paren;
        else if (c == '[') ++brack;
        else if (c == ']' && brack > 0) --brack;
        else if (c == ',' && paren == 0 && brack == 0) {
            if (!f(trim_view(input.substr(start, i - start)))) return false;
            start = i + 1;
        }
    }
    return f(trim_view(input.substr(start)));
}

Specificity max_specificity(const std::vector<ComplexSelector>& list) {
    Specificity best{};
    for (const auto& sel : list)
        if (sel.specificity.packed() > best.packed()) best = sel.specificity;
    return best;
}

bool one_of_kinds(ParsedPseudo::Kind kind, std::initializer_list<ParsedPseudo::Kind> kinds) {
    return std::find(kinds.begin(), kinds.end(), kind) != kinds.end();
}

// What may stand behind ::part(): nothing that tells of the tree around the element
bool fits_part(const SimpleSelector& ss) {
    using K = ParsedPseudo::Kind;
    if (!ss.tag.empty() || !ss.id.empty() || !ss.classes.empty() || !ss.attrs.empty() || ss.nest_refs) return false;
    for (size_t i = 0; i < ss.parsed_pseudos.size(); ++i) {
        const K kind = ss.parsed_pseudos[i].kind;
        if (one_of_kinds(kind, {K::Root, K::FirstChild, K::LastChild, K::OnlyChild, K::Empty, K::FirstOfType, K::LastOfType, K::OnlyOfType, K::NthChild,
                                K::NthLastChild, K::NthOfType, K::NthLastOfType, K::Has, K::Host, K::HostFn, K::HostContextFn, K::Scope, K::SlottedFn})) return false;
        if (kind != K::Not && kind != K::IsOrWhere) continue;
        if (!ss.pseudo_selectors[i]) return false;
        for (const ComplexSelector& inner : *ss.pseudo_selectors[i])
            if (inner.parts.size() != 1 || !fits_part(inner.parts.front())) return false;
    }
    return true;
}

ComplexSelector parse_complex_selector(std::string_view raw, int depth, const SelectorListPtr* nest) {
    ComplexSelector cs;
    if (depth > 16) return cs;
    std::string_view s = trim_view(raw);
    size_t pos = 0, n = s.size();
    while (pos < n) {
        SimpleSelector ss;
        const bool part = ascii_istarts_with(s.substr(pos), "::part(");
        if (part && (cs.combinators.empty() || cs.combinators.back() != Combinator::Part)) { // of any host
            cs.parts.emplace_back();
            cs.combinators.push_back(Combinator::Part);
        }
        if (!parse_simple_selector(s, pos, ss, nest != nullptr) || cs.parts.size() >= kMaxCompounds) return {};
        // Lists in a selector take no pseudo-elements, and nothing is below or beside one
        if (ss.pseudo_element != PseudoElement::None && depth > 0) return {};
        if (!cs.parts.empty() && (cs.parts.back().pseudo_element != PseudoElement::None || !cs.parts.back().part_names.empty())) return {};
        if (part && depth > 0) return {};
        Specificity spec;
        if (!ss.id.empty()) spec.a = 1;
        if (!ss.tag.empty() && ss.tag != "*") spec.c = 1;
        spec.b = Specificity::add(static_cast<unsigned>(std::min<size_t>(ss.classes.size(), 1023)),
                                  static_cast<unsigned>(std::min<size_t>(ss.attrs.size(), 1023)));
        if (ss.nest_refs > 0) cs.has_nest_ref = true;
        ss.pseudo_selectors.resize(ss.pseudos.size());
        for (size_t pi = 0; pi < ss.pseudos.size(); ++pi) {
            const auto& p = ss.pseudos[pi];
            if (ss.parsed_pseudos[pi].kind == ParsedPseudo::Kind::Namespace) continue; // weighs nothing
            if (nest && p == kNestPseudo) {
                ss.pseudo_selectors[pi] = *nest;
                const Specificity best = max_specificity(**nest);
                note_inner_list(cs, ss.parsed_pseudos[pi], **nest);
                note_host(ss, **nest);
                for (int k = std::clamp<int>(ss.nest_refs, 1, 1023); k-- > 0;) spec.add(best);
                cs.has_nest_ref = true;
                continue;
            }
            if (p.rfind("where(", 0) == 0 && p.back() == ')') {
                // :where() has zero specificity; still pre-parse inner selector list once
                ss.pseudo_selectors[pi] = parse_selector_list_cached(std::string_view(p).substr(6, p.size() - 7), depth + 1, nest, true);
                if (ss.pseudo_selectors[pi]) {
                    note_inner_list(cs, ss.parsed_pseudos[pi], *ss.pseudo_selectors[pi]);
                    note_host(ss, *ss.pseudo_selectors[pi]);
                }
                continue;
            }
            if ((p.rfind("not(", 0) == 0 || p.rfind("is(", 0) == 0) && p.back() == ')') {
                const size_t open = p.find('(');
                const bool forgiving = p[0] == 'i';
                auto inner = parse_selector_list_cached(std::string_view(p).substr(open + 1, p.size() - open - 2), depth + 1, nest, forgiving);
                if (!forgiving && (!inner || inner->empty())) return {};
                if (inner) {
                    ss.pseudo_selectors[pi] = inner;
                    spec.add(max_specificity(*inner));
                    note_inner_list(cs, ss.parsed_pseudos[pi], *inner);
                    SimpleSelector of_not;
                    note_host(forgiving ? ss : of_not, *inner);
                    ss.has_host_pseudo |= of_not.has_host_pseudo; // :not(:host(.x)) matches one without the class
                }
                continue;
            }
            if (p.rfind("slotted(", 0) == 0 && p.back() == ')') {
                // CSS Scoping L1 §3.2: ::slotted(S) has specificity of pseudo-element (0,0,1) + S
                auto inner = parse_selector_list_cached(std::string_view(p).substr(8, p.size() - 9), depth + 1, nest);
                if (!inner || inner->size() != 1 || inner->front().parts.size() != 1) return {};
                spec.add(inner->front().specificity);
                ss.pseudo_selectors[pi] = std::move(inner);
                spec.add({0, 0, 1});
                continue;
            }
            if ((p.rfind("host(", 0) == 0 || p.rfind("host-context(", 0) == 0) && p.back() == ')') {
                // CSS Scoping L1 §3.1: :host(S) has specificity of pseudo-class (0,1,0) + S
                const size_t open = p.find('(');
                auto inner = parse_selector_list_cached(std::string_view(p).substr(open + 1, p.size() - open - 2), depth + 1, nest);
                if (!inner || inner->size() != 1 || inner->front().parts.size() != 1) return {};
                spec.add(inner->front().specificity);
                ss.pseudo_selectors[pi] = std::move(inner);
                spec.add({0, 1, 0});
                continue;
            }
            if (p.rfind("has(", 0) == 0 && p.back() == ')') {
                std::vector<HasBranch> branches;
                const bool valid = split_selector_list(std::string_view(p).substr(4, p.size() - 5), [&](std::string_view rel) {
                    Combinator lead = Combinator::Descendant;
                    if (rel.empty()) return false;
                    if (rel[0] == '>') lead = Combinator::Child;
                    else if (rel[0] == '+') lead = Combinator::Adjacent;
                    else if (rel[0] == '~') lead = Combinator::Sibling;
                    auto inner = parse_selector_list_cached(rel.substr(lead != Combinator::Descendant), depth + 1, nest);
                    if (!inner || inner->empty()) return false;
                    HasBranch br{lead, inner, {}};
                    for (const auto& rel_sel : *inner) br.anchored.push_back(make_anchored_selector(lead, rel_sel));
                    branches.push_back(std::move(br));
                    return true;
                });
                if (!valid) return {};
                if (ss.pseudo_has_branches.size() <= pi) ss.pseudo_has_branches.resize(ss.pseudos.size());
                // Selectors L4 §17: :has() weighs as much as its most specific argument
                Specificity best{};
                for (const auto& br : branches) {
                    const Specificity sp = max_specificity(*br.selectors);
                    if (sp.packed() > best.packed()) best = sp;
                }
                spec.add(best);
                ss.pseudo_has_branches[pi] = std::move(branches);
                continue;
            }
            if (const auto& pp = ss.parsed_pseudos[pi]; (pp.kind == ParsedPseudo::Kind::NthChild ||
                                                         pp.kind == ParsedPseudo::Kind::NthLastChild) && !pp.arg.empty()) {
                ss.pseudo_selectors[pi] = parse_selector_list_cached(pp.arg, depth + 1, nest);
                if (!ss.pseudo_selectors[pi] || ss.pseudo_selectors[pi]->empty()) return {};
                spec.add(max_specificity(*ss.pseudo_selectors[pi]));
            }
            spec.add({0, 1, 0});
        }
        if (part || (ss.transition && (ss.transition->name != "*" || !ss.transition->classes.empty()))) spec.add({0, 0, 1});
        if (part && !fits_part(ss)) return {};
        cs.specificity.add(spec);
        cs.parts.push_back(std::move(ss));

        bool saw_ws = false;
        while (pos < n && is_ascii_space(s[pos])) { saw_ws = true; ++pos; }
        if (pos >= n) break;
        Combinator comb = Combinator::None;
        if (s[pos] == '>') { comb = Combinator::Child; ++pos; }
        else if (s[pos] == '+') { comb = Combinator::Adjacent; ++pos; }
        else if (s[pos] == '~') { comb = Combinator::Sibling; ++pos; }
        else if (saw_ws) comb = Combinator::Descendant;
        else if (ascii_istarts_with(s.substr(pos), "::part(")) comb = Combinator::Part;
        else return {};
        while (pos < n && is_ascii_space(s[pos])) ++pos;
        cs.combinators.push_back(comb);
    }
    if (cs.combinators.size() + 1 != cs.parts.size()) return {};
    // What strict ancestors must have; ids and classes first, as they rule out more than tags.
    // Every compound `parts[i]` followed by Child ('>') or Descendant (' ') MUST match
    // a strict ancestor of the subject `parts.back()` (even if siblings follow later).
    const auto each_ancestor = [&](auto&& use) {
        for (size_t i = cs.combinators.size(); i-- > 0;)
            if (cs.combinators[i] == Combinator::Descendant || cs.combinators[i] == Combinator::Child) use(cs.parts[i]);
    };
    each_ancestor([&](const SimpleSelector& ss) {
        add_names(cs.ancestor_keys, ss);
        add_common_keys(cs.ancestor_keys, ss, &ComplexSelector::subject_keys);
    });
    // Siblings share their ancestors, so what `:is()`/`&` demands above any compound holds for the subject.
    for (const auto& part : cs.parts) add_common_keys(cs.ancestor_keys, part, &ComplexSelector::ancestor_keys);
    each_ancestor([&](const SimpleSelector& ss) { add_tag(cs.ancestor_keys, ss); });
    add_names(cs.subject_keys, cs.parts.back());
    add_common_keys(cs.subject_keys, cs.parts.back(), &ComplexSelector::subject_keys);
    add_tag(cs.subject_keys, cs.parts.back());
    for (auto& part : cs.parts) part.bloom = compound_bloom(part);
    cs.subject_bloom = cs.parts.back().bloom;
    return cs;
}

// Nesting budget for parenthesised @media/@supports/@container conditions; deeper ones are invalid.
constexpr int kMaxConditionDepth = 64;

// Linear-time evaluator of the CSS Conditional Rules L3 / Media Queries L4 grammar:
// `not X`, `X and X ...` or `X or X ...`, where X is `(condition)`, `(feature)` or `function(...)`.
// Media Queries L4 §3.1: Unknown is the value of a feature that this browser does not know
enum class Condition : uint8_t { False, True, Unknown, Invalid };
template <class Leaf>
struct ConditionParser {
    using Value = Condition;

    std::string_view s; // lowercase
    const Leaf& leaf;
    size_t pos = 0;

    void skip() { while (pos < s.size() && is_ascii_space(s[pos])) ++pos; }
    bool done() { skip(); return pos >= s.size(); }
    bool keyword(std::string_view kw) {
        skip();
        if (s.substr(pos, kw.size()) != kw) return false;
        const size_t end = pos + kw.size();
        if (end < s.size() && !is_ascii_space(s[end]) && s[end] != '(') return false;
        pos = end;
        return true;
    }
    static Value make(bool b) { return b ? Value::True : Value::False; }
    static Value make(Value v) { return v; }
    static Value either(Value a, Value b, Value wins) {
        return a == wins || b == wins ? wins : a == Value::Unknown || b == Value::Unknown ? Value::Unknown : a;
    }

    // Consumes up to the parenthesis matching the already consumed '('.
    bool skip_block() {
        int d = 1;
        char q = 0;
        while (pos < s.size()) {
            const char c = s[pos++];
            if (q) { if (c == '\\' && pos < s.size()) ++pos; else if (c == q) q = 0; }
            else if (c == '"' || c == '\'') q = c;
            else if (c == '(') ++d;
            else if (c == ')' && --d == 0) return true;
        }
        return false;
    }

    Value operand(int depth) {
        skip();
        const size_t start = pos;
        while (pos < s.size() && (is_ascii_alpha(s[pos]) || is_ascii_digit(s[pos]) || s[pos] == '-')) ++pos;
        const bool is_fn = pos > start;
        if (pos >= s.size() || s[pos] != '(') return Value::Invalid;
        ++pos;
        if (is_fn) {
            if (!skip_block()) return Value::Invalid;
            return make(leaf(s.substr(start, pos - start)));
        }
        skip();
        const std::string_view rest = s.substr(pos);
        if (!rest.empty() && (rest[0] == '(' || rest.rfind("not ", 0) == 0 || rest.rfind("not(", 0) == 0 ||
                              rest.rfind("selector(", 0) == 0 || rest.rfind("style(", 0) == 0)) {
            if (depth >= kMaxConditionDepth) return Value::Invalid;
            const Value v = condition(depth + 1);
            skip();
            if (v == Value::Invalid || pos >= s.size() || s[pos] != ')') return Value::Invalid;
            ++pos;
            return v;
        }
        const size_t body = pos;
        if (!skip_block()) return Value::Invalid;
        return make(leaf(trim_view(s.substr(body, pos - body - 1))));
    }

    Value condition(int depth = 0, bool allow_or = true) {
        if (keyword("not")) {
            const Value v = operand(depth);
            return v == Value::Invalid || v == Value::Unknown ? v : make(v == Value::False);
        }
        Value acc = operand(depth);
        bool has_and = false, has_or = false;
        while (acc != Value::Invalid) {
            const bool is_and = !has_or && keyword("and");
            if (!is_and && (has_and || !allow_or || !keyword("or"))) break;
            (is_and ? has_and : has_or) = true;
            const Value rhs = operand(depth);
            if (rhs == Value::Invalid) return rhs;
            acc = either(acc, rhs, is_and ? Value::False : Value::True);
        }
        return acc;
    }
};

constexpr float kMediaPxEps = 1.0f / 64.0f;

Condition eval_media_feature(std::string_view cond, const MediaEnv& env) {
    const float vw = env.vw, vh = env.vh;
    // Only the legacy device features use the screen. Ordinary media queries
    // and viewport units still measure the document's own viewport.
    const auto device = [&] {
        return (env.coarse_pointer || env.virtual_screen) ? DisplayGeometry{} : display_geometry();
    };
    const auto device_width = [&] { const auto g = device(); return g.width > 0 ? float(g.width) : vw; };
    const auto device_height = [&] { const auto g = device(); return g.height > 0 ? float(g.height) : vh; };
    if (cond.empty()) return Condition::Unknown;
    auto is = [](bool b) { return b ? Condition::True : Condition::False; };

    auto parse_mq_px = [&env](std::string_view v, float& px) -> bool {
        return media_length(trim_view(v), env, px);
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
        // Range features, with min- or max- in front
        int side = 0;
        const bool webkit = feat.rfind("-webkit-", 0) == 0;
        std::string_view name = webkit ? feat.substr(8) : feat;
        if (name.rfind("min-", 0) == 0) side = 1;
        else if (name.rfind("max-", 0) == 0) side = -1;
        if (side) name.remove_prefix(4);
        // eps is what rounding may add: (max-width: 1279.98px) ends below 1280px
        auto range = [&](bool valid, float have, const float& want, float eps) {
            if (!valid) return Condition::Unknown;
            return is(side > 0 ? have >= want - eps : side < 0 ? have <= want + eps : std::fabs(have - want) <= eps);
        };
        float want = 0.0f;
        if (webkit) {
            if (name == "device-pixel-ratio") return range(parse_dppx(val, want), env.dpr, want, 0.005f);
            return feat == "-webkit-transform-3d" ? is(val != "0") : Condition::Unknown;
        }
        if (name == "width" || name == "inline-size") return range(parse_mq_px(val, want), vw, want, kMediaPxEps);
        if (name == "device-width") return range(parse_mq_px(val, want), device_width(), want, kMediaPxEps);
        if (name == "height" || name == "block-size") return range(parse_mq_px(val, want), vh, want, kMediaPxEps);
        if (name == "device-height") return range(parse_mq_px(val, want), device_height(), want, kMediaPxEps);
        if (name == "device-aspect-ratio") {
            const auto g = device();
            const float ratio = g.height > 0 ? float(g.width) / g.height : vw / std::max(1.0f, vh);
            return range(parse_ratio(val, want), ratio, want, 1e-5f);
        }
        if (name == "aspect-ratio") return range(parse_ratio(val, want), vw / std::max(1.0f, vh), want, 1e-5f);
        if (name == "resolution") return range(parse_dppx(val, want), env.dpr, want, 0.005f);
        if (name == "color") return range(parse_float(val, want), 8.0f, want, 0.0f);
        if (name == "monochrome" || name == "color-index") return range(parse_float(val, want), 0.0f, want, 0.0f);
        if (name == "horizontal-viewport-segments" || name == "vertical-viewport-segments") return range(parse_float(val, want), 1.0f, want, 0.0f);
        if (side) return Condition::Unknown;

        const bool touch = env.coarse_pointer;
        // Each value that a feature may have, the current one first
        static constexpr std::string_view features[][8] = {
            {"prefers-color-scheme", "light", "dark"}, {"prefers-contrast", "no-preference", "more", "less", "custom"},
            {"prefers-reduced-motion", "no-preference", "reduce"}, {"prefers-reduced-transparency", "no-preference", "reduce"},
            {"forced-colors", "none", "active"}, {"inverted-colors", "none", "inverted"}, {"scripting", "enabled", "initial-only", "none"},
            {"update", "fast", "slow", "none"}, {"overflow-block", "scroll", "none", "paged"}, {"overflow-inline", "scroll", "none"},
            {"color-gamut", "srgb", "p3", "rec2020"}, {"dynamic-range", "standard", "high"}, {"video-dynamic-range", "standard", "high"},
            {"display-mode", "browser", "standalone", "fullscreen", "minimal-ui", "picture-in-picture", "window-controls-overlay"},
            {"grid", "0", "1"}, {"scan", "progressive", "interlace"}};
        if (feat == "hover" || feat == "any-hover") return val == "none" ? is(touch) : val == "hover" ? is(!touch) : Condition::Unknown;
        if (feat == "pointer" || feat == "any-pointer")
            return val == "coarse" ? is(touch) : val == "fine" ? is(!touch) : val == "none" ? Condition::False : Condition::Unknown;
        if (feat == "orientation") return val == "portrait" ? is(vw < vh) : val == "landscape" ? is(vw >= vh) : Condition::Unknown;
        for (const auto& known : features) {
            if (feat != known[0]) continue;
            for (size_t v = 1; v < std::size(known); ++v) if (!known[v].empty() && val == known[v]) return is(v == 1);
            return Condition::Unknown;
        }
        return Condition::Unknown;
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
    auto eval_cmp = [&](std::string_view lhs, std::string_view op, std::string_view rhs) -> Condition {
        auto resolve_dim = [&](std::string_view t, float& out) -> bool {
            if (t == "width" || t == "inline-size") { out = vw; return true; }
            if (t == "device-width") { out = device_width(); return true; }
            if (t == "height" || t == "block-size") { out = vh; return true; }
            if (t == "device-height") { out = device_height(); return true; }
            if (t == "resolution") { out = env.dpr; return true; }
            if (t.find("dppx") != std::string_view::npos || t.find("dpi") != std::string_view::npos ||
                t.find("dpcm") != std::string_view::npos || (!t.empty() && t.back() == 'x'))
                return parse_dppx(t, out);
            return parse_mq_px(t, out);
        };
        float a = 0.0f, b = 0.0f;
        if (!resolve_dim(lhs, a) || !resolve_dim(rhs, b)) return Condition::Unknown;
        if (op == "<=") return is(a <= b);
        if (op == ">=") return is(a >= b);
        if (op == "<")  return is(a < b);
        if (op == ">")  return is(a > b);
        if (op == "=")  return is(std::fabs(a - b) <= kMediaPxEps);
        return Condition::Unknown;
    };
    if (toks.size() == 3 && toks[1].is_op)
        return eval_cmp(toks[0].text, toks[1].text, toks[2].text);
    if (toks.size() == 5 && toks[1].is_op && toks[3].is_op) {
        const Condition low = eval_cmp(toks[0].text, toks[1].text, toks[2].text), high = eval_cmp(toks[2].text, toks[3].text, toks[4].text);
        if (low == Condition::Unknown || high == Condition::Unknown) return Condition::Unknown;
        return is(low == Condition::True && high == Condition::True);
    }
    // Boolean context: whether the feature has another value than none or 0
    if (toks.size() == 1 && !toks[0].is_op) {
        const std::string_view f = toks[0].text;
        for (const std::string_view off : {"inverted-colors", "monochrome", "color-index", "grid", "forced-colors", "prefers-reduced-motion",
                                           "prefers-reduced-transparency", "prefers-contrast"}) if (f == off) return Condition::False;
        if (f == "hover" || f == "any-hover") return is(!env.coarse_pointer);
        for (const std::string_view on : {"color", "pointer", "any-pointer", "scripting", "width", "height", "device-width", "device-height", "inline-size",
                                          "block-size", "aspect-ratio", "device-aspect-ratio", "orientation", "resolution", "update", "overflow-block",
                                          "overflow-inline", "color-gamut", "dynamic-range", "video-dynamic-range", "display-mode",
                                          "prefers-color-scheme", "scan", "horizontal-viewport-segments", "vertical-viewport-segments", "-webkit-transform-3d", "-webkit-device-pixel-ratio"}) if (f == on) return Condition::True;
    }
    return Condition::Unknown;
}

bool eval_media_clause(std::string_view clause, const MediaEnv& env) {
    const std::string low = ascii_lower(trim_view(clause));
    if (low.empty() || low == "all" || low == "screen") return true;
    auto leaf = [&env](std::string_view f) { return eval_media_feature(f, env); };
    using Parser = ConditionParser<decltype(leaf)>;
    Parser p{low, leaf};

    const bool negate = p.keyword("not");
    if (!negate) p.keyword("only");
    p.skip();
    if (p.pos < low.size() && low[p.pos] == '(') {
        p.pos = 0;
        return p.condition() == Parser::Value::True && p.done();
    }
    const size_t start = p.pos;
    while (p.pos < low.size() && (is_ascii_alpha(low[p.pos]) || low[p.pos] == '-')) ++p.pos;
    const std::string_view type = std::string_view(low).substr(start, p.pos - start);
    if (type.empty() || type == "and" || type == "or" || type == "not" || type == "only") return false;
    bool result = (type == "all" || type == "screen");
    if (!p.done()) {
        if (!p.keyword("and")) return false;
        const auto v = p.condition(0, /*allow_or=*/false);
        if (v == Parser::Value::Invalid || !p.done()) return false;
        if (v == Parser::Value::Unknown && result) return false; // also with `not`
        result = result && v == Parser::Value::True;
    }
    return result != negate;
}

// CSS Conditional Rules L3: evaluate @supports accurately against supported features
bool eval_supports_feature(std::string_view low) {
    if (low.rfind("selector(", 0) == 0 && low.back() == ')') {
        auto sels = parse_selector_list_cached(low.substr(9, low.size() - 10));
        return sels && !sels->empty();
    }

    const size_t colon = low.find(':');
    return colon != std::string_view::npos && supports_declaration(trim_view(low.substr(0, colon)), trim_view(low.substr(colon + 1)));
}

bool eval_supports(std::string_view cond) {
    const std::string low = ascii_lower(trim_view(cond));
    auto leaf = [](std::string_view f) { return eval_supports_feature(f); };
    ConditionParser<decltype(leaf)> p{low, leaf};
    return p.condition() == decltype(p)::Value::True && p.done();
}

std::shared_ptr<const ContainerCondition> parse_container_condition(std::string_view prelude) {
    ContainerCondition c;
    prelude = trim_view(prelude);
    size_t end = 0;
    while (end < prelude.size() && prelude[end] != '(' && !is_ascii_space(prelude[end])) ++end;
    if ((end == prelude.size() || prelude[end] != '(') && !ascii_ieq(prelude.substr(0, end), "not")) {
        c.name = std::string(prelude.substr(0, end));
        prelude = trim_view(prelude.substr(end));
    }
    c.query = std::string(prelude);
    std::string low = ascii_lower(prelude);
    for (size_t at = 0; (at = low.find("style(", at)) != std::string::npos;) { // names of custom properties do not count
        int depth = 0;
        do {
            depth += low[at] == '(' ? 1 : low[at] == ')' ? -1 : 0;
            if (low[at] == ')' && depth == 0) break;
            low[at++] = ' ';
        } while (at < low.size());
    }
    const auto asks = [&](std::initializer_list<std::string_view> names) {
        return std::any_of(names.begin(), names.end(), [&](std::string_view n) { return std::string_view(low).find(n) != std::string::npos; });
    };
    c.needs_inline = asks({"width", "inline-size", "aspect-ratio", "orientation"});
    c.needs_block = asks({"height", "block-size", "aspect-ratio", "orientation"});
    return std::make_shared<const ContainerCondition>(std::move(c));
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

// Depth budget for dotted and nested @layer names; every level registers its own full name.
constexpr size_t kMaxLayerDepth = 64;

// Full name of a (sub)layer, or empty when it is nested deeper than kMaxLayerDepth.
std::string join_layer_name(const std::string& outer, std::string_view name) {
    std::string full = outer.empty() ? std::string(name) : outer + "." + std::string(name);
    const auto dots = static_cast<size_t>(std::count(full.begin(), full.end(), '.'));
    return dots < kMaxLayerDepth ? full : std::string{};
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

// True when a selector uses `&` outside of strings and attribute brackets.
bool has_nest_selector(std::string_view s) {
    int brk = 0;
    char q = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '\\') { ++i; continue; }
        if (q) { if (c == q) q = 0; }
        else if (c == '"' || c == '\'') q = c;
        else if (c == '[') ++brk;
        else if (c == ']' && brk > 0) --brk;
        else if (c == '&' && brk == 0) return true;
    }
    return false;
}

// Makes the relative selectors of a comma list explicit by prefixing `anchor` (`:scope` or `&`).
// With `descend`, selectors that do not mention `&` get the anchor as an ancestor, too.
std::string anchor_relative_selectors(std::string_view sel_text, std::string_view anchor, bool descend) {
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
                if (part[0] == '>' || part[0] == '+' || part[0] == '~' || (descend && !has_nest_selector(part))) {
                    out += anchor;
                    out += ' ';
                }
                out.append(part);
            }
            start = i + 1;
        }
    }
    return out;
}

// `sel_text` is empty for conditional group rules nested in a style rule: they keep the parent's selectors.
std::string resolve_css_ref(std::string_view raw, const Url& base) {
    raw = trim_view(raw);
    if (raw.empty() || !base.valid || raw[0] == '#') return std::string(raw);
    if (ascii_istarts_with(raw, "data:") || ascii_istarts_with(raw, "about:") ||
        ascii_istarts_with(raw, "javascript:") || ascii_istarts_with(raw, "blob:")) {
        return std::string(raw);
    }
    Url resolved = Url::resolve(base, raw);
    return resolved.valid ? resolved.str() : std::string(raw);
}

size_t find_url_fn_ci(std::string_view s, size_t from) {
    const size_t n = s.size();
    char q = 0;
    for (size_t i = from; i + 4 <= n; ++i) {
        char c = s[i];
        if (q) {
            if (c == '\\' && i + 1 < n) { ++i; continue; }
            if (c == q) q = 0;
            continue;
        }
        if (c == '"' || c == '\'') { q = c; continue; }
        if ((c == 'u' || c == 'U') &&
            (s[i + 1] == 'r' || s[i + 1] == 'R') &&
            (s[i + 2] == 'l' || s[i + 2] == 'L') &&
            s[i + 3] == '(') {
            if (i > 0) {
                char prev = s[i - 1];
                if (is_ascii_alpha(prev) || is_ascii_digit(prev) || prev == '-' || prev == '_')
                    continue;
            }
            return i;
        }
    }
    return std::string_view::npos;
}

// Splits a descriptor at a separator outside of quotes and brackets.
std::vector<std::string_view> split_descriptor(std::string_view v, char sep) {
    std::vector<std::string_view> out;
    size_t start = 0;
    int depth = 0;
    char quote = 0;
    for (size_t i = 0; i <= v.size(); ++i) {
        const char c = i < v.size() ? v[i] : sep;
        if (i < v.size()) {
            if (c == '\\') { i += i + 1 < v.size(); continue; }
            if (quote) { if (c == quote) quote = 0; continue; }
            if (c == '"' || c == '\'') { quote = c; continue; }
            if (c == '(') ++depth;
            else if (c == ')' && --depth == 0 && sep == ' ') { // functions need no space after them
                out.push_back(trim_view(v.substr(start, i + 1 - start)));
                start = i + 1;
                continue;
            }
            if (depth > 0) continue;
        }
        const bool cut = sep == ' ' ? c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' : c == sep;
        if (!cut) continue;
        if (const auto item = trim_view(v.substr(start, i - start)); !item.empty()) out.push_back(item);
        start = i + 1;
    }
    return out;
}

// One range of unicode-range: U+26, U+0-7F, U+4??
bool parse_unicode_range(std::string_view v, std::pair<uint32_t, uint32_t>& out) {
    if (v.size() < 3 || (v[0] != 'U' && v[0] != 'u') || v[1] != '+') return false;
    v.remove_prefix(2);
    uint32_t lo = 0, hi = 0;
    size_t digits = 0, i = 0;
    bool wild = false;
    auto digit = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
    for (; i < v.size() && v[i] != '-'; ++i, ++digits) {
        const int d = digit(v[i]);
        if (digits == 6 || (v[i] != '?' && (d < 0 || wild))) return false;
        wild |= v[i] == '?';
        lo = lo << 4 | static_cast<uint32_t>(wild ? 0 : d);
        hi = hi << 4 | static_cast<uint32_t>(wild ? 15 : d);
    }
    if (!digits) return false;
    if (i < v.size()) {
        if (wild || ++i == v.size() || v.size() - i > 6) return false;
        for (hi = 0; i < v.size(); ++i) {
            const int d = digit(v[i]);
            if (d < 0) return false;
            hi = hi << 4 | static_cast<uint32_t>(d);
        }
    }
    out = {lo, std::min(hi, 0x10FFFFu)};
    return lo <= out.second;
}

// The url() of one item of `src`, empty if the format cannot be used
std::string font_source(std::string_view item, const Url& base) {
    std::string url;
    for (const std::string_view part : split_descriptor(item, ' ')) {
        const size_t open = part.find('(');
        if (open == std::string_view::npos || part.back() != ')') return {};
        const std::string name = ascii_lower(part.substr(0, open));
        std::string_view arg = trim_view(part.substr(open + 1, part.size() - open - 2));
        if (arg.size() >= 2 && (arg.front() == '"' || arg.front() == '\'') && arg.back() == arg.front()) arg = arg.substr(1, arg.size() - 2);
        if (name == "local") return kLocalFont + normalize_font_family_name(arg);
        if (name == "url") {
            url = resolve_css_ref(arg, base);
        } else if (name == "format") {
            std::string f = ascii_lower(arg);
            if (const size_t v = f.rfind("-variations"); v != std::string::npos) f.resize(v);
            if (f != "woff2" && f != "woff" && f != "truetype" && f != "opentype" && f != "collection") return {};
            return url;
        } else if (name != "tech") {
            return {};
        }
    }
    // Without a format the name shows the types that are not supported
    const std::string path = ascii_lower(std::string_view(url).substr(0, url.find_first_of("?#")));
    const auto ends = [&](std::string_view e) { return path.size() >= e.size() && path.compare(path.size() - e.size(), e.size(), e) == 0; };
    return ends(".eot") || ends(".svg") ? std::string() : url;
}

} // namespace

FontFaceRule font_face_rule(std::vector<Declaration> descriptors, const Url& base) {
    FontFaceRule ff;
    for (const auto& d : descriptors) {
        const auto parts = split_descriptor(d.value, ' ');
        if (parts.empty()) { ff.valid = false; continue; }
        // One or two values, the second one is the end of a range
        auto range = [&](size_t from, auto&& value, float& lo, float& hi) {
            float a = 0.0f, b = 0.0f;
            if (parts.size() <= from || parts.size() > from + 2 || !value(parts[from], a) || !value(parts.back(), b)) {
                ff.valid = ff.valid && parts.size() == 1 && ascii_ieq(parts[0], "auto");
                return;
            }
            lo = std::min(a, b);
            hi = std::max(a, b);
        };
        if (d.property == "font-family") {
            ff.family = font_face_family(d.value);
        } else if (d.property == "font-weight") {
            ff.auto_weight = ascii_ieq(d.value, "auto");
            range(0, [](std::string_view v, float& out) {
                if (ascii_ieq(v, "normal")) out = 400.0f;
                else if (ascii_ieq(v, "bold")) out = 700.0f;
                else return parse_float(v, out) && out >= 1.0f && out <= 1000.0f;
                return true;
            }, ff.weight_min, ff.weight_max);
        } else if (d.property == "font-stretch" || d.property == "font-width") {
            ff.auto_stretch = ascii_ieq(d.value, "auto");
            range(0, [](std::string_view v, float& out) { return parse_font_stretch(v, out); }, ff.stretch_min, ff.stretch_max);
        } else if (d.property == "font-style") {
            ff.auto_style = ascii_ieq(d.value, "auto");
            ff.italic = ascii_ieq(parts[0], "italic") || ascii_ieq(parts[0], "oblique");
            ff.valid = ff.valid && (ff.italic || ascii_ieq(parts[0], "normal") || ascii_ieq(parts[0], "auto"));
            float lo = 14.0f, hi = 14.0f;
            if (parts.size() > 1) range(1, [](std::string_view v, float& out) {
                return v.size() > 3 && ascii_ieq(v.substr(v.size() - 3), "deg") && parse_float(v.substr(0, v.size() - 3), out);
            }, lo, hi);
            ff.upright = !ff.italic || (lo <= 0.0f && hi >= 0.0f);
            if (lo == 0.0f && hi == 0.0f) ff.italic = false;
        } else if (d.property == "size-adjust" || d.property == "ascent-override" || d.property == "descent-override" || d.property == "line-gap-override") {
            float& to = d.property[0] == 's' ? ff.size : d.property[0] == 'a' ? ff.ascent : d.property[0] == 'd' ? ff.descent : ff.line_gap;
            const std::string_view v = parts[0];
            float percent = 0.0f;
            if (parts.size() == 1 && v.back() == '%' && parse_float(v.substr(0, v.size() - 1), percent) && percent >= 0.0f) to = percent / 100.0f;
            else if (parts.size() == 1 && &to != &ff.size && ascii_ieq(v, "normal")) to = -1.0f;
            else ff.valid = false;
        } else if (d.property == "unicode-range") {
            std::vector<std::pair<uint32_t, uint32_t>> ranges;
            std::pair<uint32_t, uint32_t> r;
            bool ok = true;
            for (const auto item : split_descriptor(d.value, ',')) {
                ok = ok && parse_unicode_range(item, r);
                ranges.push_back(r);
            }
            if (ok) ff.ranges = std::move(ranges);
            ff.valid = ff.valid && ok;
        } else if (d.property == "src") {
            std::vector<std::string> srcs;
            for (const auto item : split_descriptor(d.value, ','))
                if (std::string u = font_source(item, base); !u.empty()) srcs.push_back(std::move(u));
            if (!srcs.empty()) ff.srcs = std::move(srcs);
        }
    }
    if (!ff.srcs.empty()) ff.src_url = ff.srcs.front();
    std::erase_if(descriptors, [](const Declaration& d) { return d.property == "src"; });
    ff.descriptors = std::make_shared<const std::vector<Declaration>>(std::move(descriptors));
    return ff;
}

namespace {

void rewrite_css_urls(std::string& val, const Url& base) {
    if (!base.valid || val.size() < 5) return;
    size_t u = find_url_fn_ci(val, 0);
    if (u == std::string_view::npos) return;

    std::string out;
    out.reserve(val.size() + 32);
    size_t pos = 0;
    const size_t n = val.size();
    while (u != std::string_view::npos) {
        out.append(val, pos, u - pos);
        size_t s = u + 4;
        while (s < n && is_ascii_space(val[s])) ++s;
        std::string raw_url;
        size_t close = std::string::npos;
        const bool quoted = s < n && (val[s] == '"' || val[s] == '\'');
        const char stop = quoted ? val[s++] : ')';
        size_t e = find_unescaped(val, stop, s);
        const std::string_view inner = std::string_view(val).substr(s, e - s);
        raw_url = unescape_css_string(quoted ? inner : trim_view(inner));
        if (quoted) for (e += e < n; e < n && is_ascii_space(val[e]); ++e) {}
        if (e < n && val[e] == ')') close = e;
        if (close == std::string::npos) {
            out.append(val, u, n - u);
            pos = n;
            break;
        }
        std::string resolved = resolve_css_ref(raw_url, base);
        out.append("url(\"");
        for (char c : resolved) {
            if (c == '"' || c == '\\') out.push_back('\\');
            out.push_back(c);
        }
        out.append("\")");
        pos = close + 1;
        u = find_url_fn_ci(val, pos);
    }
    if (pos < n) out.append(val, pos, n - pos);
    val = std::move(out);
}

// FNV-1a of a text that follows others
uint64_t fingerprint(uint64_t h, std::string_view text) {
    for (const unsigned char c : text) h = (h ^ c) * 1099511628211ULL;
    return (h ^ 0x1ffu) * 1099511628211ULL;
}
constexpr uint64_t kNoText = 14695981039346656037ULL;

// The blocks around a rule that count with each element
struct RuleConditions {
    ContainerConditions containers;
    bool starting = false; // @starting-style
};

void parse_style_block(std::string_view sel_text, const SelectorListPtr& nest, std::string_view decl_text,
                       Stylesheet& sheet, uint32_t& order, const MediaEnv& env, int depth,
                       const std::string& cur_layer, const std::vector<ScopeCondition>& cur_scopes,
                       const RuleConditions& cur_conditions, const Url& base, uint64_t around) {
    if (depth > 8) return;
    around = fingerprint(around, sel_text);
    std::string sel_clean_buf;
    if (sel_text.find("/*") != std::string_view::npos) {
        sel_clean_buf = strip_comments(sel_text);
        sel_text = sel_clean_buf;
    }
    std::string decl_clean_buf;
    if (decl_text.find("/*") != std::string_view::npos) {
        decl_clean_buf = strip_comments(decl_text, CommentGap::InValues);
        decl_text = decl_clean_buf;
    }
    SelectorListPtr selectors = nest;
    std::shared_ptr<std::vector<ComplexSelector>> own;
    if (!sel_text.empty()) {
        std::string anchored;
        if (nest) anchored = anchor_relative_selectors(sel_text, "&", true);
        else if (!cur_scopes.empty()) anchored = anchor_relative_selectors(sel_text, ":scope", false);
        own = std::make_shared<std::vector<ComplexSelector>>(
            parse_selector_list_uncached(anchored.empty() ? sel_text : anchored, 0, nest ? &nest : nullptr));
        selectors = own;
    }
    if (!selectors || selectors->empty()) return;

    std::string flat_decls_buf;
    std::string_view flat_decls_view = decl_text;
    struct NestedRule { std::string_view selectors, body; std::shared_ptr<const ContainerCondition> container = nullptr; bool starting = false; };
    std::vector<NestedRule> nested_rules;
    if (decl_text.find('{') != std::string_view::npos) {
        size_t p = 0, dn = decl_text.size();
        while (p < dn) {
            while (p < dn && (is_ascii_space(decl_text[p]) || decl_text[p] == ';')) ++p;
            if (p >= dn) break;
            size_t seg_s = p;
            bool bad = false;
            for (int par = 0; p < dn; p = css_token_end(decl_text, p, &bad)) {
                const char c = decl_text[p];
                if (par == 0 && (c == ';' || c == '{')) break;
                if (c == '(') ++par;
                else if (c == ')' && par > 0) --par;
            }
            if (p < dn && decl_text[p] == '{') {
                std::string_view nsel = trim_view(decl_text.substr(seg_s, p - seg_s));
                const size_t nb_s = p + 1;
                bool closed = false;
                p = css_block_end(decl_text, p, &closed);
                std::string_view nbody = decl_text.substr(nb_s, p - nb_s - closed);
                if (bad && !nsel.starts_with("@")) continue;
                if (!nsel.empty() && nsel[0] != '@') {
                    nested_rules.push_back({nsel, nbody});
                } else if (ascii_istarts_with(nsel, "@media")) {
                    if (eval_media_query(nsel.substr(6), env))
                        nested_rules.push_back({{}, nbody});
                } else if (ascii_istarts_with(nsel, "@supports")) {
                    if (eval_supports(nsel.substr(9)))
                        nested_rules.push_back({{}, nbody});
                } else if (ascii_istarts_with(nsel, "@container")) {
                    nested_rules.push_back({{}, nbody, parse_container_condition(nsel.substr(10))});
                } else if (ascii_ieq(nsel, "@starting-style")) {
                    nested_rules.push_back({{}, nbody, nullptr, true});
                }
            } else {
                flat_decls_buf.append(decl_text.substr(seg_s, p - seg_s));
                flat_decls_buf.push_back(';');
                if (p < dn) ++p;
            }
        }
        flat_decls_view = flat_decls_buf;
    }

    StyleRule rule;
    if (own && nested_rules.empty()) rule.selectors = std::move(*own);
    else rule.selectors = *selectors;
    rule.declarations = parse_declarations(flat_decls_view, /*drop_unknown=*/true);
    if (base.valid) {
        for (auto& d : rule.declarations) {
            if (d.prop_id == PropId::Background || d.prop_id == PropId::BackgroundImage ||
                d.prop_id == PropId::Content || d.prop_id == PropId::ListStyle || d.prop_id == PropId::ListStyleImage ||
                d.prop_id == PropId::SvgStyle || d.prop_id == PropId::Custom) {
                rewrite_css_urls(d.value, base);
            }
        }
    }
    rule.order = order++;
    rule.layer = cur_layer;
    rule.scopes = cur_scopes;
    rule.containers = cur_conditions.containers;
    rule.starting = cur_conditions.starting;
    rule.source = fingerprint(around, flat_decls_view);
    if (!rule.declarations.empty())
        sheet.rules.edit().push_back(std::move(rule));

    for (const auto& nr : nested_rules) {
        RuleConditions within = cur_conditions;
        if (nr.container) within.containers.push_back(nr.container);
        within.starting |= nr.starting;
        const uint64_t inside = nr.container ? fingerprint(fingerprint(around, nr.container->name), nr.container->query) : nr.starting ? fingerprint(around, "@starting-style") : around;
        parse_style_block(nr.selectors, selectors, nr.body, sheet, order, env, depth + 1, cur_layer, cur_scopes, within, base, inside);
    }
}

// A string or url() at the start of `rest`; where it ends, or npos
size_t read_css_url(std::string_view rest, std::string& raw_url) {
    size_t after = std::string_view::npos;
    if (!rest.empty() && (rest[0] == '"' || rest[0] == '\'')) {
        char q = rest[0];
        size_t p = 1;
        while (p < rest.size() && rest[p] != q) {
            if (rest[p] == '\\' && p + 1 < rest.size()) ++p;
            raw_url.push_back(rest[p++]);
        }
        if (p < rest.size()) after = p + 1;
    } else if (ascii_istarts_with(rest, "url(")) {
        size_t p = 4;
        while (p < rest.size() && is_ascii_space(rest[p])) ++p;
        if (p < rest.size() && (rest[p] == '"' || rest[p] == '\'')) {
            char q = rest[p++];
            while (p < rest.size() && rest[p] != q) {
                if (rest[p] == '\\' && p + 1 < rest.size()) ++p;
                raw_url.push_back(rest[p++]);
            }
            if (p < rest.size()) ++p;
            while (p < rest.size() && is_ascii_space(rest[p])) ++p;
            if (p < rest.size() && rest[p] == ')') after = p + 1;
        } else {
            size_t close = rest.find(')', p);
            if (close != std::string_view::npos) {
                raw_url.assign(trim_view(rest.substr(p, close - p)));
                after = close + 1;
            }
        }
    }
    return after;
}

void parse_rules_into(std::string_view s, Stylesheet& sheet, uint32_t& order, const MediaEnv& env,
                      int depth, const std::string& cur_layer, uint32_t& anon_layer_id,
                      const std::vector<ScopeCondition>& cur_scopes, const RuleConditions& cur_conditions, const Url& base, uint64_t around) {
    if (depth > 8) return;
    size_t i = 0, n = s.size();
    // CSS Cascade 5 2: what may still come: @layer statements before @import, then @import alone, @namespace, other rules
    enum class Head : uint8_t { Layers, Imports, Namespaces, Rules } head = depth == 0 ? Head::Layers : Head::Rules;
    while (i < n) {
        while (i < n) {
            if (is_ascii_space(s[i])) { ++i; continue; }
            if (depth == 0 && s[i] == '<' && s.substr(i, 4) == "<!--") { i += 4; continue; } // CSS Syntax 3 5.4.1
            if (depth == 0 && s[i] == '-' && s.substr(i, 3) == "-->") { i += 3; continue; }
            if (i + 1 < n && s[i] == '/' && s[i + 1] == '*') {
                i += 2;
                while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) ++i;
                i = (i + 1 < n) ? (i + 2) : n;
                continue;
            }
            break;
        }
        if (i >= n) break;

        if (s[i] == '@') {
            size_t start = i;
            while (i < n && s[i] != '{' && s[i] != ';') i = s[i] == '(' || s[i] == '[' ? css_block_end(s, i) : css_token_end(s, i);
            std::string prelude_clean_buf;
            std::string_view prelude = trim_view(s.substr(start, i - start));
            if (prelude.find("/*") != std::string_view::npos) {
                prelude_clean_buf = strip_comments(prelude, prelude[0] == '@' ? CommentGap::Everywhere : CommentGap::None);
                prelude = trim_view(prelude_clean_buf);
            }
            if (i >= n || s[i] == ';') { // the end of the sheet closes it, too
                ++i;
                if (head != Head::Rules && g_namespaces && ascii_istarts_with(prelude, "@namespace")) {
                    sheet.other_rules = fingerprint(sheet.other_rules, prelude);
                    head = Head::Namespaces;
                    std::string_view rest = trim_view(prelude.substr(10));
                    std::string prefix, url;
                    size_t p = 0;
                    if (!ascii_istarts_with(rest, "url(") && read_ident_token(rest, p, prefix)) rest = trim_view(rest.substr(p));
                    if (read_css_url(rest, url) != std::string_view::npos) g_namespaces->insert_or_assign(prefix, url);
                    continue;
                }
                // CSS Cascade L5: `@import "url" [supports(...)] [media];` (valid before style rules)
                if (head <= Head::Imports &&
                    ascii_istarts_with(prelude, "@import") &&
                    (prelude.size() > 7 && (is_ascii_space(prelude[7]) || prelude[7] == '"' ||
                                            prelude[7] == '\'' || prelude[7] == '('))) {
                    head = Head::Imports;
                    std::string_view rest = trim_view(prelude.substr(7));
                    std::string raw_url;
                    const size_t after = read_css_url(rest, raw_url);
                    if (!raw_url.empty() && after != std::string_view::npos) {
                        std::string_view tail = trim_view(rest.substr(after));
                        bool cond_ok = true;
                        // Optional `layer` / `layer(name)`
                        SheetImport import;
                        import.layers_before = sheet.layer_order.size();
                        if (ascii_istarts_with(tail, "layer")) {
                            if (tail.size() == 5 || is_ascii_space(tail[5])) {
                                import.layered = true;
                                tail = trim_view(tail.substr(5));
                            } else if (tail[5] == '(') {
                                size_t close = tail.find(')', 6);
                                if (close != std::string_view::npos) {
                                    import.layer = normalize_layer_name(tail.substr(6, close - 6));
                                    import.layered = !import.layer.empty();
                                    tail = trim_view(tail.substr(close + 1));
                                }
                            }
                        }
                        // Optional `supports(...)`
                        if (ascii_istarts_with(tail, "supports(")) {
                            int pd = 1;
                            size_t p = 9;
                            while (p < tail.size() && pd > 0) {
                                if (tail[p] == '(') ++pd;
                                else if (tail[p] == ')') --pd;
                                ++p;
                            }
                            if (pd == 0) {
                                std::string_view sup = trim_view(tail.substr(9, p - 10));
                                std::string wrapped;
                                if (!sup.empty() && sup[0] != '(' && !ascii_istarts_with(sup, "not")) {
                                    wrapped = "(" + std::string(sup) + ")";
                                    sup = wrapped;
                                }
                                cond_ok = eval_supports(sup);
                                tail = trim_view(tail.substr(p));
                            }
                        }
                        if (cond_ok && (tail.empty() || eval_media_query(tail, env))) {
                            std::string resolved = resolve_css_ref(raw_url, base);
                            if (!resolved.empty()) {
                                import.url = std::move(resolved);
                                sheet.imports.push_back(std::move(import));
                                sheet.other_rules = fingerprint(sheet.other_rules, prelude);
                            }
                        }
                    }
                    continue;
                }
                // CSS Cascade L5: `@layer a, b, c;` statement declaration
                if (ascii_istarts_with(prelude, "@layer") &&
                    (prelude.size() == 6 || is_ascii_space(prelude[6]))) {
                    if (head == Head::Imports) head = Head::Rules;
                    std::string_view list = trim_view(prelude.substr(6));
                    size_t p = 0;
                    while (p <= list.size()) {
                        size_t comma = list.find(',', p);
                        std::string nm = normalize_layer_name(
                            comma == std::string_view::npos ? list.substr(p) : list.substr(p, comma - p));
                        if (!nm.empty()) {
                            register_layer(sheet, join_layer_name(cur_layer, nm));
                        }
                        if (comma == std::string_view::npos) break;
                        p = comma + 1;
                    }
                }
                continue;
            }
            const size_t body_start = i + 1;
            bool closed = false;
            i = css_block_end(s, i, &closed);
            std::string_view body = s.substr(body_start, i - body_start - closed); // the end of the sheet closes it, too
            if (head != Head::Rules) {
                static constexpr std::string_view kBlocks[] = {"@media", "@supports", "@layer", "@font-face", "@keyframes", "@-webkit-keyframes", "@container", "@scope", "@property", "@page",
                                                               "@counter-style", "@font-feature-values", "@font-palette-values", "@starting-style", "@view-transition", "@position-try", "@function"};
                const std::string_view name = prelude.substr(0, std::min(prelude.find_first_of(" \t\r\n\f(\"'"), prelude.size()));
                if (std::any_of(std::begin(kBlocks), std::end(kBlocks), [&](std::string_view known) { return ascii_ieq(known, name); })) head = Head::Rules;
            }
            const auto note_other = [&] { sheet.other_rules = fingerprint(fingerprint(fingerprint(sheet.other_rules, cur_layer), prelude), body); };
            if (ascii_istarts_with(prelude, "@media")) {
                if (eval_media_query(prelude.substr(6), env))
                    parse_rules_into(body, sheet, order, env, depth + 1, cur_layer, anon_layer_id, cur_scopes, cur_conditions, base, around);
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
                    std::string full = sub_nm.empty() ? std::string{} : join_layer_name(cur_layer, sub_nm);
                    if (!full.empty()) {
                        register_layer(sheet, full);
                        parse_rules_into(body, sheet, order, env, depth + 1, full, anon_layer_id, cur_scopes, cur_conditions, base, around);
                    }
                }
            } else if (ascii_istarts_with(prelude, "@supports")) {
                if (eval_supports(prelude.substr(9)))
                    parse_rules_into(body, sheet, order, env, depth + 1, cur_layer, anon_layer_id, cur_scopes, cur_conditions, base, around);
            } else if (ascii_istarts_with(prelude, "@container")) {
                RuleConditions within = cur_conditions;
                within.containers.push_back(parse_container_condition(prelude.substr(10)));
                parse_rules_into(body, sheet, order, env, depth + 1, cur_layer, anon_layer_id, cur_scopes, within, base, fingerprint(around, prelude));
            } else if (ascii_ieq(prelude, "@starting-style")) {
                RuleConditions within = cur_conditions;
                within.starting = true;
                parse_rules_into(body, sheet, order, env, depth + 1, cur_layer, anon_layer_id, cur_scopes, within, base, fingerprint(around, prelude));
            } else if (ascii_istarts_with(prelude, "@scope") &&
                       (prelude.size() == 6 || is_ascii_space(prelude[6]) || prelude[6] == '(')) {
                ScopeCondition sc;
                if (parse_scope_prelude(prelude.substr(6), sc)) {
                    std::vector<ScopeCondition> next_scopes = cur_scopes;
                    next_scopes.push_back(std::move(sc));
                    parse_rules_into(body, sheet, order, env, depth + 1, cur_layer, anon_layer_id, next_scopes, cur_conditions, base, fingerprint(around, prelude));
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
                    for (const auto& d : parse_declarations(body, false)) {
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
                        sheet.properties.push_back(std::move(pr)), note_other();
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
                        std::string_view kdecl = body.substr(kb, kbd > 0 ? kn - kb : kp - kb - 1);
                        auto decls = parse_declarations(kdecl, /*drop_unknown=*/true);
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
                    if (!kr.stops.empty()) sheet.keyframes.push_back(std::move(kr)), note_other();
                }
            } else if (ascii_istarts_with(prelude, "@font-face")) {
                FontFaceRule ff = font_face_rule(parse_inline_style(body), base);
                if (!ff.family.empty() && !ff.src_url.empty()) sheet.font_faces.push_back(std::move(ff)), note_other();
            } else if (ascii_istarts_with(prelude, "@position-try")) {
                const std::string_view name = trim_view(prelude.substr(13));
                if (name.size() < 3 || !name.starts_with("--")) continue;
                PositionTryRule rule{std::string(name), parse_declarations(body, /*drop_unknown=*/true)};
                std::erase_if(rule.declarations, [](const Declaration& d) { return d.important || !is_position_try_property(d.property); });
                sheet.position_tries.push_back(std::move(rule)), note_other();
            }
            continue;
        }

        size_t sel_start = i;
        bool bad = false;
        // CSS Syntax 3 5.5.3: everything up to the block, also a stray brace or semicolon, which makes it invalid
        while (i < n && s[i] != '{') i = s[i] == '(' || s[i] == '[' ? css_block_end(s, i, nullptr, &bad) : css_token_end(s, i, &bad);
        if (i >= n) break;
        std::string_view sel_text = s.substr(sel_start, i - sel_start);
        const size_t body_start = i + 1;
        bool closed = false;
        i = css_block_end(s, i, &closed);
        std::string_view decl_text = s.substr(body_start, i - body_start - closed);
        if (bad) continue;
        if (head != Head::Rules && is_valid_selector(sel_text)) head = Head::Rules;
        parse_style_block(sel_text, nullptr, decl_text, sheet, order, env, depth, cur_layer, cur_scopes, cur_conditions, base, around);
    }
}

// Outcome of matching a selector from some compound leftwards. Failures say how far they reach, so that the
// combinator loops further right do not retry what must fail again (as in WebKit and Blink).
enum class Match : uint8_t {
    Yes,
    FailsLocally,     // this element does not match
    FailsAllSiblings, // no sibling further left can match either
    FailsCompletely,  // no ancestor can match either
};

struct MatchCtx {
    const Node* shadow_host = nullptr;
    std::string_view doc_hash;
    const Node* scope_root = nullptr;
    const Node* slotted_node = nullptr;
    const Node* has_anchor = nullptr; // set inside :has()
    const Node* part_host = nullptr;  // for ::part()
};

struct MatchKey {
    const Node* node = nullptr;
    const void* what = nullptr; // selector, compound or list the result belongs to
    const Node* scope_root = nullptr;
    const Node* shadow_host = nullptr; // equal selector texts share one list between page and shadow sheets
    MatchKey(const Node* n, const void* w, const MatchCtx& ctx)
        : node(n), what(w), scope_root(ctx.scope_root), shadow_host(ctx.shadow_host) {}
    bool operator==(const MatchKey&) const = default;
};

struct MatchKeyHash {
    size_t operator()(const MatchKey& k) const noexcept {
        size_t h = reinterpret_cast<uintptr_t>(k.node);
        h ^= reinterpret_cast<uintptr_t>(k.what) * 11400714819323198485ull;
        h ^= reinterpret_cast<uintptr_t>(k.scope_root) * 14029467366897019727ull;
        h ^= reinterpret_cast<uintptr_t>(k.shadow_host) * 1609587929392839161ull;
        return h ^ (h >> 27);
    }
};

// Elements of one tree in preorder; `inner` gives the positions of each node's strict descendants.
struct TreeOrder {
    const Node* root = nullptr;
    std::vector<const Node*> elems;
    std::unordered_map<const Node*, std::pair<uint32_t, uint32_t>> inner;
};

} // namespace

size_t has_direct_visits = 4096;

struct MatchMemo {
    std::unordered_map<MatchKey, int, MatchKeyHash> results; // Match, bool or index, depending on the key
    std::unordered_map<const Node*, SiblingInfo> siblings;
    std::unordered_map<const void*, size_t> has_visits;      // per :has() selector
    std::unordered_map<MatchKey, std::vector<uint32_t>, MatchKeyHash> has_hits; // matches as TreeOrder positions
    std::unordered_map<const Node*, std::unique_ptr<TreeOrder>> orders; // by root
    const TreeOrder* last_order = nullptr;
};

namespace {

Match match_from(const Node* node, const ComplexSelector& sel, size_t idx, PseudoElement expected_pe,
                 const MatchCtx& ctx, const SiblingInfo* sib = nullptr);

bool matches_any(const Node* node, const std::vector<ComplexSelector>& sels, const MatchCtx& ctx,
                 const SiblingInfo* sib = nullptr) {
    for (const auto& sel : sels) {
        if (!sel.parts.empty() &&
            match_from(node, sel, sel.parts.size() - 1, PseudoElement::None, ctx, sib) == Match::Yes) return true;
    }
    return false;
}

// A rule depends on where the element is among its siblings
void note_place(const Node* node) {
    if (!g_match_subject) return;
    if (node == g_match_subject || g_match_shared) node->place_matters = true;
    if (node != g_match_subject || g_match_shared) node->place_matters_below = true;
}

// Numbers all element siblings of `node`.
template <class F>
void number_siblings(const Node* node, F&& put) {
    std::unordered_map<std::string_view, int> types;
    std::vector<SiblingInfo> all;
    const Node* first = node;
    while (const Node* p = first->prev_element_sibling()) first = p;
    for (const Node* s = first; s; s = s->next_element_sibling())
        all.push_back({s, static_cast<int>(all.size()) + 1, 0, ++types[s->tag], 0});
    for (auto& si : all) {
        si.total_elems = static_cast<int>(all.size());
        si.total_of_type = types[si.node->tag];
        put(si);
    }
}

SiblingInfo sibling_info(const Node* node, const SiblingInfo* given, bool of_type) {
    if (given && given->node == node && given->elem_index > 0 && (!of_type || given->of_type_index > 0)) return *given;
    SiblingInfo out;
    if (g_match_memo) {
        auto it = g_match_memo->siblings.find(node);
        if (it != g_match_memo->siblings.end()) return it->second;
    }
    number_siblings(node, [&](const SiblingInfo& si) {
        if (si.node == node) out = si;
        if (g_match_memo) g_match_memo->siblings.emplace(si.node, si);
    });
    return out;
}

// Position of `node` among the siblings that match `sels`, counted from the start or the end; 0 = no match.
int nth_of_index(const Node* node, const std::vector<ComplexSelector>& sels, bool from_end, const void* key,
                 const MatchCtx& ctx) {
    auto step = [&](const Node* n, bool back) { return back ? n->prev_element_sibling() : n->next_element_sibling(); };
    if (!g_match_memo || ctx.has_anchor) {
        if (!matches_any(node, sels, ctx)) return 0;
        int idx = 1;
        for (const Node* s = step(node, !from_end); s; s = step(s, !from_end)) idx += matches_any(s, sels, ctx);
        return idx;
    }
    auto& memo = g_match_memo->results;
    if (auto it = memo.find({node, key, ctx}); it != memo.end()) return it->second;
    const Node* first = node;
    while (const Node* p = step(first, !from_end)) first = p;
    int count = 0, out = 0;
    for (const Node* s = first; s; s = step(s, from_end)) {
        const int idx = matches_any(s, sels, ctx) ? ++count : 0;
        memo.emplace(MatchKey{s, key, ctx}, idx);
        if (s == node) out = idx;
    }
    return out;
}

// Tests `first` and the siblings after (or before) it until `test` returns more than a local failure.
// The result holds for every sibling passed on the way, so some of them are marked: repeated scans over a long
// sibling list are linear in total.
template <class F>
Match scan_siblings(const Node* first, bool forward, const void* key, const MatchCtx& ctx, F&& test) {
    constexpr size_t kStride = 8;
    auto step = [&](const Node* n) { return forward ? n->next_element_sibling() : n->prev_element_sibling(); };
    MatchMemo* memo = ctx.has_anchor ? nullptr : g_match_memo;
    Match res = Match::FailsAllSiblings;
    size_t steps = 0;
    for (const Node* s = first; s; s = step(s), ++steps) {
        if (memo && steps >= kStride) {
            if (auto it = memo->results.find({s, key, ctx}); it != memo->results.end()) {
                res = static_cast<Match>(it->second);
                break;
            }
        }
        if (const Match m = test(s); m != Match::FailsLocally) {
            res = m;
            break;
        }
    }
    if (memo && steps >= kStride) {
        const Node* s = first;
        for (size_t i = 0; i < steps; ++i, s = step(s))
            if (i % kStride == 0) memo->results.emplace(MatchKey{s, key, ctx}, static_cast<int>(res));
    }
    return res;
}

// Index of the tree `node` belongs to; null when it is not reachable from the root through elements.
const TreeOrder* tree_order(MatchMemo& memo, const Node* node) {
    auto holds = [&](const TreeOrder* o) { return o->inner.find(node) != o->inner.end(); };
    if (memo.last_order && holds(memo.last_order)) return memo.last_order;
    const Node* root = node;
    while (root->parent) root = root->parent;
    auto& order = memo.orders[root];
    if (order) return holds(order.get()) ? memo.last_order = order.get() : nullptr;
    order = std::make_unique<TreeOrder>();
    order->root = root;
    std::vector<std::pair<const Node*, size_t>> work{{order->root, 0}};
    order->inner[order->root].first = 0;
    while (!work.empty()) {
        const Node* n = work.back().first;
        if (work.back().second == n->children.size()) {
            order->inner[n].second = static_cast<uint32_t>(order->elems.size());
            work.pop_back();
            continue;
        }
        const Node* ch = n->children[work.back().second++].get();
        if (!ch->is_element()) continue;
        order->elems.push_back(ch);
        order->inner[ch].first = static_cast<uint32_t>(order->elems.size());
        work.emplace_back(ch, 0);
    }
    return holds(order.get()) ? memo.last_order = order.get() : nullptr;
}

bool has_matches(const Node* anchor, const HasBranch& br, size_t i, const MatchCtx& outer) {
    const ComplexSelector& rel = (*br.selectors)[i];
    const ComplexSelector& sel = br.anchored[i];
    const bool compound = rel.parts.size() == 1;
    const bool from_siblings = br.lead == Combinator::Adjacent || br.lead == Combinator::Sibling;
    MatchCtx plain = outer, anchored = outer;
    plain.slotted_node = anchored.slotted_node = nullptr;
    plain.has_anchor = nullptr;
    anchored.has_anchor = anchor;
    // `rel` alone is a necessary condition, `sel` ties it to the anchor
    auto match_rel = [&](const Node* n) {
        return match_from(n, rel, rel.parts.size() - 1, PseudoElement::None, plain) == Match::Yes;
    };
    auto match_full = [&](const Node* n) {
        return match_from(n, sel, sel.parts.size() - 1, PseudoElement::None, anchored) == Match::Yes;
    };

    // The shadow tree is what :host:has() looks into
    const Node* top = anchor == outer.shadow_host && anchor->shadow_root ? anchor->shadow_root.get() : anchor;
    if (compound && br.lead == Combinator::Child) {
        for (const auto& ch : top->children)
            if (ch->is_element() && match_rel(ch.get())) return true;
        return false;
    }
    const Node* next = from_siblings ? anchor->next_element_sibling() : nullptr;
    if (from_siblings && !next) return false;
    if (compound && br.lead == Combinator::Adjacent) return match_rel(next);
    bool deep = !from_siblings;
    for (Combinator c : rel.combinators) deep |= c == Combinator::Child || c == Combinator::Descendant;
    if (!deep) {
        const Match any = scan_siblings(next, true, &rel, plain, [&](const Node* n) {
            return match_rel(n) ? Match::Yes : Match::FailsLocally;
        });
        if (any != Match::Yes || compound) return any == Match::Yes;
        for (const Node* s = next; s; s = s->next_element_sibling())
            if (match_full(s)) return true;
        return false;
    }

    const bool any_descendant = compound && br.lead == Combinator::Descendant;
    enum class Walk : uint8_t { None, Found, Stopped };
    // Visits the elements in range one by one; stops when `visits` passes `limit`.
    auto walk = [&](size_t& visits, size_t limit) {
        std::vector<const Node*> work;
        auto push_children = [&](const Node* n) {
            for (size_t k = n->children.size(); k-- > 0;)
                if (n->children[k]->is_element()) work.push_back(n->children[k].get());
        };
        for (const Node* s = next; s; s = s->next_element_sibling(), ++visits) push_children(s);
        if (!from_siblings) push_children(top);
        while (!work.empty()) {
            if (visits > limit) return Walk::Stopped;
            const Node* n = work.back();
            work.pop_back();
            ++visits;
            if (any_descendant ? match_rel(n) : match_full(n)) return Walk::Found;
            push_children(n);
        }
        return Walk::None;
    };
    MatchMemo* memo = g_match_memo;
    size_t uncounted = 0;
    if (!memo) return walk(uncounted, SIZE_MAX) == Walk::Found;
    size_t& visits = memo->has_visits[&sel];
    if (visits <= has_direct_visits)
        if (const Walk res = walk(visits, has_direct_visits); res != Walk::Stopped) return res == Walk::Found;

    // Siblings of a shadow host are in its own tree, not in the shadow tree
    const Node* base = from_siblings ? anchor : top;
    const TreeOrder* order = tree_order(*memo, base);
    if (!order) return walk(uncounted, SIZE_MAX) == Walk::Found;
    auto [it, fresh] = memo->has_hits.emplace(MatchKey{order->root, &sel, outer}, std::vector<uint32_t>{});
    std::vector<uint32_t>& hits = it->second;
    if (fresh) {
        for (uint32_t k = 0; k < order->elems.size(); ++k)
            if (match_rel(order->elems[k])) hits.push_back(k);
    }
    // The index holds `base`, hence also its parent
    auto [lo, hi] = order->inner.find(base)->second;
    if (from_siblings) {
        lo = hi;
        hi = order->inner.find(anchor->parent)->second.second;
    }
    for (auto h = std::lower_bound(hits.begin(), hits.end(), lo); h != hits.end() && *h < hi; ++h)
        if (any_descendant || match_full(order->elems[*h])) return true;
    return false;
}

bool match_simple(const Node* node, const SimpleSelector& ss, PseudoElement expected_pe, const MatchCtx& ctx,
                  const SiblingInfo* sib = nullptr) {
    const Node* const shadow_host = ctx.shadow_host;
    const std::string_view doc_hash = ctx.doc_hash;
    if (!node || !node->is_element()) return false;
    if (ss.pseudo_element != expected_pe) return false;
    // CSS Scoping L1 §3.1: inside a shadow tree, the shadow host is featureless and only matches :host / :host(...)
    if (shadow_host && node == shadow_host) {
        if (!ss.has_host_pseudo) return false;
    }
    if (ss.bloom & ~node_bloom_bits(node)) return false;
    if (!ss.tag.empty() && ss.tag != "*" && node->tag != ss.tag) return false;
    if (!ss.id.empty() && node->id_attr() != ss.id) return false;
    for (const auto& cls : ss.classes)
        if (!node->has_class(cls)) return false;

    for (const auto& am : ss.attrs) {
        const std::string* aval = node->find_attr_lower(am.name);
        if (!aval) return false;
        if (am.op == AttrMatcher::Op::Exists) continue;
        std::string_view val = *aval;
        std::string lv, la;
        std::string_view v = val, a = am.value;
        if (am.case_insensitive) {
            if (am.op == AttrMatcher::Op::Equals) {
                if (!ascii_ieq(val, am.value)) return false;
                continue;
            }
            if (am.op == AttrMatcher::Op::Prefix) {
                if (am.value.empty() || !ascii_istarts_with(val, am.value)) return false;
                continue;
            }
            if (am.op == AttrMatcher::Op::Suffix) {
                if (am.value.empty() || val.size() < am.value.size() ||
                    !ascii_ieq(val.substr(val.size() - am.value.size()), am.value)) return false;
                continue;
            }
            lv = ascii_lower(val);
            la = ascii_lower(am.value);
            v = lv;
            a = la;
        }
        switch (am.op) {
        case AttrMatcher::Op::Exists: break;
        case AttrMatcher::Op::Equals:
            if (v != a) return false;
            break;
        case AttrMatcher::Op::Includes: {
            bool found = false;
            if (!a.empty()) {
                size_t wi = 0, wn = v.size();
                while (wi < wn) {
                    while (wi < wn && is_ascii_space(v[wi])) ++wi;
                    size_t ws = wi;
                    while (wi < wn && !is_ascii_space(v[wi])) ++wi;
                    if (wi - ws == a.size() && v.substr(ws, a.size()) == a) {
                        found = true;
                        break;
                    }
                }
            }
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

    if (ss.pseudos.empty()) return true;

    const bool has_sib_idx = (sib && sib->node == node && sib->elem_index > 0);

    for (size_t pi = 0; pi < ss.pseudos.size(); ++pi) {
        const std::vector<ComplexSelector>* inner = ss.pseudo_selectors[pi].get();
        const ParsedPseudo& pp = ss.parsed_pseudos[pi];
        // Result of a nested selector list for this node, cached where nesting would multiply the cost
        auto matches_inner = [&] {
            if (!inner) return false;
            if (!pp.memoize || !g_match_memo) return matches_any(node, *inner, ctx, sib);
            const MatchKey key{node, inner, ctx};
            if (auto it = g_match_memo->results.find(key); it != g_match_memo->results.end()) return it->second != 0;
            const bool outer = std::exchange(g_match_shared, true);
            const bool hit = matches_any(node, *inner, ctx, sib);
            g_match_shared = outer;
            g_match_memo->results.emplace(key, hit);
            return hit;
        };

        switch (pp.kind) {
        case ParsedPseudo::Kind::Hover:
            if (!node->hovered) return false;
            break;
        case ParsedPseudo::Kind::Active:
            if (!node->active) return false;
            break;
        case ParsedPseudo::Kind::Focus:
            if (!node->focused) return false;
            break;
        case ParsedPseudo::Kind::FocusVisible:
            if (!node->focused || !node->focus_visible) return false;
            break;
        case ParsedPseudo::Kind::Modal:
            if (!node->top_layer || node->tag != "dialog") return false;
            break;
        case ParsedPseudo::Kind::Open:
            if ((node->tag != "dialog" && node->tag != "details") || !node->has_attr("open")) return false;
            break;
        case ParsedPseudo::Kind::PopoverOpen:
            if (!node->top_layer || node->fullscreen || !node->has_attr("popover")) return false;
            break;
        case ParsedPseudo::Kind::Fullscreen:
            if (!node->fullscreen) return false;
            break;
        case ParsedPseudo::Kind::ViewTransition: {
            const std::vector<std::string>* const now = node->is_document_element() && node->owner_doc ? node->owner_doc->transition_types.get() : nullptr;
            if (!now || (!pp.types.empty() && std::none_of(pp.types.begin(), pp.types.end(), [&](const std::string& t) { return std::find(now->begin(), now->end(), t) != now->end(); }))) return false;
            break;
        }
        case ParsedPseudo::Kind::FocusWithin:
            if (!node->focus_within) return false;
            break;
        case ParsedPseudo::Kind::Root:
            if (!node->is_document_element()) return false;
            break;
        case ParsedPseudo::Kind::FirstChild:
            note_place(node);
            if (has_sib_idx) { if (sib->elem_index != 1) return false; }
            else if (node->prev_element_sibling() != nullptr) return false;
            break;
        case ParsedPseudo::Kind::LastChild:
            note_place(node);
            if (has_sib_idx) { if (sib->elem_index != sib->total_elems) return false; }
            else if (node->next_element_sibling() != nullptr) return false;
            break;
        case ParsedPseudo::Kind::OnlyChild:
            note_place(node);
            if (has_sib_idx) { if (sib->total_elems != 1) return false; }
            else if (node->prev_element_sibling() || node->next_element_sibling()) return false;
            break;
        case ParsedPseudo::Kind::Empty: {
            bool emp = true;
            for (const auto& ch : node->children)
                if (ch->is_element() || (ch->is_text() && !ch->text.empty())) { emp = false; break; }
            if (!emp) return false;
            break;
        }
        case ParsedPseudo::Kind::FirstOfType:
            note_place(node);
            if (sibling_info(node, sib, true).of_type_index != 1) return false;
            break;
        case ParsedPseudo::Kind::LastOfType: {
            note_place(node);
            const SiblingInfo si = sibling_info(node, sib, true);
            if (si.of_type_index != si.total_of_type) return false;
            break;
        }
        case ParsedPseudo::Kind::OnlyOfType:
            note_place(node);
            if (sibling_info(node, sib, true).total_of_type != 1) return false;
            break;
        case ParsedPseudo::Kind::PlaceholderShown:
            if ((node->tag != "input" && node->tag != "textarea") ||
                !node->has_attr_lower("placeholder") || !node->get_control_value().empty()) return false;
            break;
        case ParsedPseudo::Kind::Valid:
        case ParsedPseudo::Kind::Invalid: {
            const bool owner = node->tag == "form" || node->tag == "fieldset";
            if (!owner && !will_validate(*node)) return false;
            if (is_invalid(*node) != (pp.kind == ParsedPseudo::Kind::Invalid)) return false;
            break;
        }
        case ParsedPseudo::Kind::UserValid:
        case ParsedPseudo::Kind::UserInvalid:
            if (!node->_form_state || !node->_form_state->user_interacted || node->tag == "button" || !will_validate(*node)) return false;
            if (is_invalid(*node) != (pp.kind == ParsedPseudo::Kind::UserInvalid)) return false;
            break;
        case ParsedPseudo::Kind::InRange:
        case ParsedPseudo::Kind::OutOfRange:
            if (!has_range(*node)) return false;
            if (!(validity(*node) & (kRangeUnderflow | kRangeOverflow)) != (pp.kind == ParsedPseudo::Kind::InRange)) return false;
            break;
        case ParsedPseudo::Kind::Required:
            if (!can_be_required(*node) || !node->has_attr_lower("required")) return false;
            break;
        case ParsedPseudo::Kind::Optional:
            if (!can_be_required(*node) || node->has_attr_lower("required")) return false;
            break;
        case ParsedPseudo::Kind::ReadOnly:
        case ParsedPseudo::Kind::ReadWrite:
            if (namespace_of(node) != Node::Ns::Html || can_be_edited(*node) != (pp.kind == ParsedPseudo::Kind::ReadWrite)) return false;
            break;
        case ParsedPseudo::Kind::Target:
            if (doc_hash.empty() || node->id_attr() != doc_hash) return false;
            break;
        case ParsedPseudo::Kind::Indeterminate:
            if (!node->matches_indeterminate()) return false;
            break;
        case ParsedPseudo::Kind::Default:
            if (!is_default(*node)) return false;
            break;
        case ParsedPseudo::Kind::Link:
            if ((node->tag != "a" && node->tag != "area") || !(node->has_attr_lower("href") || (node->tag == "a" && node->has_attr("xlink:href")))) return false;
            break;
        case ParsedPseudo::Kind::Visited:
            return false;
        case ParsedPseudo::Kind::Checked:
            if (!(node->is_checked() || node->option_selected())) return false;
            break;
        case ParsedPseudo::Kind::Disabled:
            if (!node->is_disabled()) return false;
            break;
        case ParsedPseudo::Kind::Enabled:
            if (!node->can_be_disabled() || node->is_disabled()) return false;
            break;
        case ParsedPseudo::Kind::Defined:
            if (node->tag.find('-') != std::string::npos && !node->custom_defined) return false;
            break;
        case ParsedPseudo::Kind::NoPicture:
            if (!node->lacks_picture()) return false;
            break;
        case ParsedPseudo::Kind::State:
            if (!node->custom || std::find(node->custom->states.begin(), node->custom->states.end(), pp.arg) == node->custom->states.end()) return false;
            break;
        case ParsedPseudo::Kind::Scope:
            if (ctx.scope_root ? node != ctx.scope_root : !node->is_document_element()) return false;
            break;
        case ParsedPseudo::Kind::HasAnchor:
            if (node != ctx.has_anchor) return false;
            break;
        case ParsedPseudo::Kind::Host:
            if (!shadow_host || node != shadow_host) return false;
            break;
        case ParsedPseudo::Kind::HostFn: {
            if (!shadow_host || node != shadow_host) return false;
            if (!inner || !matches_selector_list(node, *inner, doc_hash)) return false;
            break;
        }
        case ParsedPseudo::Kind::HostContextFn: {
            if (!shadow_host || node != shadow_host || !inner) return false;
            const Node* a = node;
            while (a && !(a->is_element() && matches_selector_list(a, *inner, doc_hash))) a = flat_parent(a);
            if (!a) return false;
            break;
        }
        case ParsedPseudo::Kind::SlottedFn: {
            if (expected_pe != PseudoElement::Slotted) return false;
            const Node* target = ctx.slotted_node ? ctx.slotted_node : node;
            if (!inner || !matches_selector_list(target, *inner, doc_hash)) return false;
            break;
        }
        case ParsedPseudo::Kind::DirRtl:
        case ParsedPseudo::Kind::DirLtr: {
            if (right_to_left(node) != (pp.kind == ParsedPseudo::Kind::DirRtl)) return false;
            break;
        }
        case ParsedPseudo::Kind::Lang: {
            const std::string_view doc_lang = language_of(node);
            const std::string_view target = pp.arg;
            bool ok = ascii_ieq(doc_lang, target) ||
                      (doc_lang.size() > target.size() &&
                       ascii_ieq(doc_lang.substr(0, target.size()), target) &&
                       doc_lang[target.size()] == '-');
            if (!ok) return false;
            break;
        }
        case ParsedPseudo::Kind::Has: {
            if (pi >= ss.pseudo_has_branches.size()) return false;
            const auto& branches = ss.pseudo_has_branches[pi];
            if (std::any_of(branches.begin(), branches.end(), [](const HasBranch& b) { return b.lead == Combinator::Adjacent || b.lead == Combinator::Sibling; })) note_place(node);
            const MatchKey key{node, branches.data(), ctx};
            if (g_match_memo) {
                if (auto it = g_match_memo->results.find(key); it != g_match_memo->results.end()) {
                    if (!it->second) return false;
                    break;
                }
            }
            bool found = false;
            for (const auto& br : branches)
                for (size_t i = 0; i < br.anchored.size() && !found; ++i) found = has_matches(node, br, i, ctx);
            if (g_match_memo) g_match_memo->results.emplace(key, found);
            if (!found) return false;
            break;
        }
        case ParsedPseudo::Kind::Not:
            if (matches_inner()) return false;
            break;
        case ParsedPseudo::Kind::IsOrWhere:
            if (!matches_inner()) return false;
            break;
        case ParsedPseudo::Kind::NthChild:
        case ParsedPseudo::Kind::NthLastChild: {
            if (!pp.nth_valid) return false;
            note_place(node);
            const bool from_end = pp.kind == ParsedPseudo::Kind::NthLastChild;
            int idx = 0;
            if (!pp.arg.empty()) {
                if (!inner || (idx = nth_of_index(node, *inner, from_end, &pp, ctx)) == 0) return false;
            } else {
                const SiblingInfo si = sibling_info(node, sib, false);
                idx = from_end ? si.total_elems - si.elem_index + 1 : si.elem_index;
            }
            if (!match_an_plus_b(pp.nth_a, pp.nth_b, idx)) return false;
            break;
        }
        case ParsedPseudo::Kind::NthOfType:
        case ParsedPseudo::Kind::NthLastOfType: {
            if (!pp.nth_valid) return false;
            note_place(node);
            const SiblingInfo si = sibling_info(node, sib, true);
            const int idx = pp.kind == ParsedPseudo::Kind::NthLastOfType ? si.total_of_type - si.of_type_index + 1
                                                                        : si.of_type_index;
            if (!match_an_plus_b(pp.nth_a, pp.nth_b, idx)) return false;
            break;
        }
        case ParsedPseudo::Kind::Namespace:
            if (element_namespace(node) != pp.arg) return false;
            break;
        case ParsedPseudo::Kind::Never:
        case ParsedPseudo::Kind::Unknown:
            return false;
        }
    }
    return true;
}

Match match_from(const Node* node, const ComplexSelector& sel, size_t idx, PseudoElement expected_pe,
                 const MatchCtx& ctx, const SiblingInfo* sib) {
    if (!match_simple(node, sel.parts[idx], expected_pe, ctx, sib)) return Match::FailsLocally;
    if (idx == 0) return Match::Yes;

    auto parent_of = [&ctx](const Node* n) -> const Node* {
        if (ctx.shadow_host && n == ctx.shadow_host) return nullptr;
        const Node* p = n->parent;
        return p && p->shadow_host && p != ctx.scope_root ? p->shadow_host : p;
    };
    auto match_left = [&](const Node* n) { return match_from(n, sel, idx - 1, PseudoElement::None, ctx); };

    switch (sel.combinators[idx - 1]) {
    case Combinator::Child: {
        const Node* p = parent_of(node);
        if (!p) return Match::FailsCompletely;
        const Match m = match_left(p);
        return m == Match::Yes || m == Match::FailsCompletely ? m : Match::FailsAllSiblings;
    }
    case Combinator::Descendant:
        for (const Node* p = parent_of(node); p; p = parent_of(p)) {
            const Match m = match_left(p);
            if (m == Match::Yes || m == Match::FailsCompletely) return m;
        }
        return Match::FailsCompletely;
    case Combinator::Adjacent: {
        note_place(node);
        const Node* s = node->prev_element_sibling();
        return s ? match_left(s) : Match::FailsAllSiblings;
    }
    case Combinator::Sibling:
        note_place(node);
        return scan_siblings(node->prev_element_sibling(), false, &sel.parts[idx], ctx, match_left);
    case Combinator::Part:
        return ctx.part_host ? match_left(ctx.part_host) : Match::FailsCompletely;
    case Combinator::None:
        break;
    }
    return Match::FailsCompletely;
}

std::vector<ComplexSelector> parse_selector_list_uncached(std::string_view input, int depth, const SelectorListPtr* nest,
                                                          bool forgiving) {
    std::vector<ComplexSelector> out;
    if (depth > 16) return out;
    const bool valid = split_selector_list(input, [&](std::string_view part) {
        auto cs = parse_complex_selector(part, depth, nest);
        if (cs.parts.empty()) return forgiving;
        out.push_back(std::move(cs));
        return true;
    });
    if (!valid) out.clear();
    return out;
}

SelectorListPtr parse_selector_list_cached(std::string_view input, int depth, const SelectorListPtr* nest, bool forgiving) {
    if (depth > 16) return {};
    std::string_view trimmed = trim_view(input);
    if (trimmed.empty()) return {};
    if (trimmed.find("/*") != std::string_view::npos)
        if (const std::string clean = strip_comments(trimmed); clean.size() < trimmed.size()) return parse_selector_list_cached(clean, depth, nest, forgiving);
    const bool uses_nest = nest && has_nest_selector(trimmed);
    if (uses_nest || trimmed.size() > kMaxCachedSelectorLen || (g_namespaces && !g_namespaces->empty())) {
        return std::make_shared<const std::vector<ComplexSelector>>(
            parse_selector_list_uncached(trimmed, depth, nest, forgiving));
    }
    // Nested lists follow other rules: pseudo-elements are invalid there
    std::string key(1, static_cast<char>('0' + (depth > 0 ? 2 : 0) + (forgiving ? 1 : 0)));
    key.append(trimmed);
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
        parse_selector_list_uncached(trimmed, depth, nullptr, forgiving));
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

// First element of an inclusive subtree, in document order, that satisfies `pred`.
template <class F>
Node* find_in_tree(Node* root, F&& pred) {
    return find_in_tree(root, false, [&](Node* n) { return n->is_element() && pred(n); });
}

template <class F>
void collect_in_tree(Node* root, std::vector<Node*>& out, F&& pred) {
    walk_nodes(root, false, [&](Node* n) {
        if (n->is_element() && pred(n)) out.push_back(n);
    });
}

} // namespace

ScopedMatchMemo::ScopedMatchMemo() : memo(std::make_unique<MatchMemo>()), prev(g_match_memo) {
    g_match_memo = memo.get();
}

ScopedMatchMemo::~ScopedMatchMemo() {
    g_match_memo = prev;
}

bool eval_supports_condition(std::string_view cond) { return eval_supports(cond); }

bool eval_container_condition(const ContainerCondition& c, const MediaEnv& size, const std::function<const std::string*(std::string_view)>& custom) {
    if (c.query.empty()) return !c.name.empty();
    const std::string low = ascii_lower(c.query);
    auto leaf = [&](std::string_view f) {
        if (f.rfind("style(", 0) != 0) {
            for (std::string_view feature : {"width", "height", "inline-size", "block-size", "aspect-ratio", "orientation"})
                if (f.find(feature) != std::string_view::npos) return f.rfind("device-", 0) == 0 ? Condition::Unknown : eval_media_feature(f, size);
            return Condition::Unknown;
        }
        std::string_view text = trim_view(std::string_view(c.query).substr(static_cast<size_t>(f.data() - low.data()) + 6, f.size() - 7)); // names of custom properties keep their case
        const size_t colon = text.find(':');
        const std::string_view name = trim_view(text.substr(0, colon));
        if (!name.starts_with("--")) return Condition::Unknown;
        const std::string* have = custom(name);
        if (colon == std::string_view::npos) return have ? Condition::True : Condition::False;
        return have && trim_view(*have) == trim_view(text.substr(colon + 1)) ? Condition::True : Condition::False;
    };
    ConditionParser<decltype(leaf)> p{low, leaf};
    return p.condition() == Condition::True && p.done();
}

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

bool is_valid_selector(std::string_view input, bool nested) {
    const std::string anchored = nested ? anchor_relative_selectors(input, "&", true) : std::string();
    const std::string_view s = trim_view(nested ? anchored : input);
    if (s.empty()) return false;
    // `a`, `.a` and `#a` need no parser
    size_t pos = s[0] == '.' || s[0] == '#';
    std::string name;
    if (read_ident_token(s, pos, name) && pos == s.size()) return true;
    const auto sels = parse_selector_list_cached(s);
    return sels && !sels->empty();
}

std::vector<ComplexSelector> parse_selector_list(std::string_view input) {
    auto sels = parse_selector_list_cached(input);
    return sels ? *sels : std::vector<ComplexSelector>{};
}

static bool is_mask_property(std::string_view p) {
    static constexpr std::string_view kNames[] = {
        "mask", "mask-image", "mask-size", "mask-repeat", "mask-position",
        "mask-origin", "mask-clip", "mask-composite", "mask-mode"};
    return std::find(std::begin(kNames), std::end(kNames), p) != std::end(kNames);
}

// Groups of properties that had a name with -webkit- before the later ones came
static bool has_webkit_group(std::string_view p) {
    return (p.starts_with("animation") && !p.starts_with("animation-range") && p != "animation-composition" && p != "animation-timeline") ||
           (p.starts_with("transition") && p != "transition-behavior") || (is_mask_property(p) && p != "mask-mode");
}

static PropId lookup_box_prop_id(std::string_view p);

// Compatibility Standard 3 and CSS Cascade 2.1: old names of properties of today
static constexpr std::pair<std::string_view, std::string_view> kRenamed[] = {
    {"word-wrap", "overflow-wrap"}, {"grid-gap", "gap"}, {"grid-row-gap", "row-gap"}, {"grid-column-gap", "column-gap"},
    {"page-break-after", "break-after"}, {"page-break-before", "break-before"}, {"page-break-inside", "break-inside"},
    {"mask-position-x", "-webkit-mask-position-x"}, {"mask-position-y", "-webkit-mask-position-y"}}; // no standard has these
static constexpr std::pair<std::string_view, std::string_view> kWebkit[] = {
    {"border-after", "border-block-end"}, {"border-after-color", "border-block-end-color"}, {"border-after-style", "border-block-end-style"}, {"border-after-width", "border-block-end-width"},
    {"border-before", "border-block-start"}, {"border-before-color", "border-block-start-color"}, {"border-before-style", "border-block-start-style"}, {"border-before-width", "border-block-start-width"},
    {"border-end", "border-inline-end"}, {"border-end-color", "border-inline-end-color"}, {"border-end-style", "border-inline-end-style"}, {"border-end-width", "border-inline-end-width"},
    {"border-start", "border-inline-start"}, {"border-start-color", "border-inline-start-color"}, {"border-start-style", "border-inline-start-style"}, {"border-start-width", "border-inline-start-width"},
    {"column-break-after", "break-after"}, {"column-break-before", "break-before"}, {"column-break-inside", "break-inside"},
    {"logical-height", "block-size"}, {"logical-width", "inline-size"}, {"max-logical-height", "max-block-size"}, {"max-logical-width", "max-inline-size"},
    {"min-logical-height", "min-block-size"}, {"min-logical-width", "min-inline-size"},
    {"margin-after", "margin-block-end"}, {"margin-before", "margin-block-start"}, {"margin-end", "margin-inline-end"}, {"margin-start", "margin-inline-start"},
    {"padding-after", "padding-block-end"}, {"padding-before", "padding-block-start"}, {"padding-end", "padding-inline-end"}, {"padding-start", "padding-inline-start"}};
static constexpr std::string_view kSame[] = {
    "align-content", "align-items", "align-self", "app-region", "appearance", "backface-visibility", "background-clip", "background-origin", "background-size",
    "border-bottom-left-radius", "border-bottom-right-radius", "border-image", "border-radius", "border-top-left-radius", "border-top-right-radius", "box-decoration-break", "box-shadow", "box-sizing", "clip-path",
    "column-count", "column-gap", "column-rule", "column-rule-color", "column-rule-style", "column-rule-width", "column-span", "column-width", "columns", "filter",
    "flex", "flex-basis", "flex-direction", "flex-flow", "flex-grow", "flex-shrink", "flex-wrap", "font-feature-settings", "hyphenate-character", "justify-content",
    "opacity", "order", "perspective", "perspective-origin", "print-color-adjust", "shape-image-threshold", "shape-margin", "shape-outside",
    "text-emphasis", "text-emphasis-color", "text-emphasis-position", "text-emphasis-style", "text-size-adjust", "transform", "transform-origin", "transform-style", "user-select"};

std::string_view standard_name(std::string_view p) {
    if (p.size() < 8 || (p[0] != '-' && p[0] != 'g' && p[0] != 'p' && p[0] != 'w' && !p.starts_with("mask-position-"))) return p;
    const auto renamed = [&](const auto& names, std::string_view name) {
        const auto it = std::find_if(std::begin(names), std::end(names), [&](const auto& n) { return n.first == name; });
        return it == std::end(names) ? p : it->second;
    };
    if (p[0] != '-') return renamed(kRenamed, p);
    if (p.starts_with("-epub-")) {
        const std::string_view name = p.substr(6);
        return name == "caption-side" || name == "text-transform" || name == "word-break" || name.starts_with("text-emphasis") ? name : p;
    }
    if (!p.starts_with("-webkit-")) return p;
    const std::string_view name = p.substr(8);
    if (has_webkit_group(name) || std::find(std::begin(kSame), std::end(kSame), name) != std::end(kSame)) return name;
    return renamed(kWebkit, name);
}

// CSS Fragmentation 3 3.4
std::string_view standard_value(std::string_view old_prop, std::string_view val) {
    if (!ascii_ieq(val, "always")) return val;
    if (old_prop == "page-break-before" || old_prop == "page-break-after") return "page";
    return old_prop == "-webkit-column-break-before" || old_prop == "-webkit-column-break-after" ? "column" : val;
}

static std::atomic<bool> g_zoom_seen{false};
bool zoom_seen() { return g_zoom_seen.load(std::memory_order_relaxed); }

PropId lookup_prop_id(std::string_view p) {
    if (p.size() >= 2 && p[0] == '-' && p[1] == '-') return PropId::Custom;
    p = standard_name(p);
    if (p.empty()) return PropId::Unknown;
    const PropId id = lookup_box_prop_id(p);
    if (id == PropId::Zoom) g_zoom_seen.store(true, std::memory_order_relaxed);
    return id == PropId::Unknown && is_svg_property(p) ? PropId::SvgStyle : id;
}

static constexpr std::pair<std::string_view, PropId> kPropNames[] = {
    {"-moz-tab-size", PropId::TabSize}, {"-webkit-line-clamp", PropId::WebkitLineClamp}, {"-webkit-mask-position-x", PropId::SvgStyle}, {"-webkit-mask-position-y", PropId::SvgStyle}, {"-webkit-text-fill-color", PropId::WebkitTextFillColor},
    {"-webkit-text-stroke", PropId::WebkitTextStroke}, {"-webkit-text-stroke-color", PropId::WebkitTextStrokeColor},
    {"-webkit-text-stroke-width", PropId::WebkitTextStrokeWidth}, {"align-content", PropId::AlignContent}, {"align-items", PropId::AlignItems},
    {"align-self", PropId::AlignSelf}, {"all", PropId::All}, {"anchor-name", PropId::AnchorName}, {"anchor-scope", PropId::AnchorScope}, {"animation", PropId::Animation},
    {"animation-composition", PropId::AnimationComposition}, {"animation-delay", PropId::AnimationDelay}, {"animation-direction", PropId::AnimationDirection},
    {"animation-duration", PropId::AnimationDuration}, {"animation-fill-mode", PropId::AnimationFillMode}, {"animation-iteration-count", PropId::AnimationIterationCount},
    {"animation-name", PropId::AnimationName}, {"animation-play-state", PropId::AnimationPlayState}, {"animation-range", PropId::AnimationRange},
    {"animation-range-end", PropId::AnimationRangeEnd}, {"animation-range-start", PropId::AnimationRangeStart}, {"animation-timeline", PropId::AnimationTimeline},
    {"animation-timing-function", PropId::AnimationTimingFunction}, {"appearance", PropId::Appearance}, {"aspect-ratio", PropId::AspectRatio},
    {"backdrop-filter", PropId::BackdropFilter}, {"backface-visibility", PropId::BackfaceVisibility}, {"background", PropId::Background},
    {"background-attachment", PropId::BackgroundAttachment}, {"background-blend-mode", PropId::BackgroundBlendMode}, {"background-clip", PropId::BackgroundClip},
    {"background-color", PropId::BackgroundColor}, {"background-image", PropId::BackgroundImage}, {"background-origin", PropId::BackgroundOrigin},
    {"background-position", PropId::BackgroundPosition}, {"background-position-x", PropId::BackgroundPositionX}, {"background-position-y", PropId::BackgroundPositionY},
    {"background-repeat", PropId::BackgroundRepeat}, {"background-size", PropId::BackgroundSize}, {"block-size", PropId::BlockSize}, {"border", PropId::Border},
    {"border-block", PropId::BorderBlock}, {"border-block-color", PropId::BorderBlockColor}, {"border-block-end", PropId::BorderBlockEnd},
    {"border-block-end-color", PropId::BorderBlockEndColor}, {"border-block-end-style", PropId::BorderBlockEndStyle},
    {"border-block-end-width", PropId::BorderBlockEndWidth}, {"border-block-start", PropId::BorderBlockStart},
    {"border-block-start-color", PropId::BorderBlockStartColor}, {"border-block-start-style", PropId::BorderBlockStartStyle},
    {"border-block-start-width", PropId::BorderBlockStartWidth}, {"border-block-style", PropId::BorderBlockStyle}, {"border-block-width", PropId::BorderBlockWidth},
    {"border-bottom", PropId::BorderBottom}, {"border-bottom-color", PropId::BorderBottomColor}, {"border-bottom-left-radius", PropId::BorderBottomLeftRadius},
    {"border-bottom-right-radius", PropId::BorderBottomRightRadius}, {"border-bottom-style", PropId::BorderBottomStyle},
    {"border-bottom-width", PropId::BorderBottomWidth}, {"border-collapse", PropId::BorderCollapse}, {"border-color", PropId::BorderColor},
    {"border-end-end-radius", PropId::BorderEndEndRadius}, {"border-end-start-radius", PropId::BorderEndStartRadius}, {"border-image", PropId::BorderImage},
    {"border-image-outset", PropId::BorderImageOutset}, {"border-image-repeat", PropId::BorderImageRepeat}, {"border-image-slice", PropId::BorderImageSlice},
    {"border-image-source", PropId::BorderImageSource}, {"border-image-width", PropId::BorderImageWidth}, {"border-inline", PropId::BorderInline},
    {"border-inline-color", PropId::BorderInlineColor}, {"border-inline-end", PropId::BorderInlineEnd}, {"border-inline-end-color", PropId::BorderInlineEndColor},
    {"border-inline-end-style", PropId::BorderInlineEndStyle}, {"border-inline-end-width", PropId::BorderInlineEndWidth},
    {"border-inline-start", PropId::BorderInlineStart}, {"border-inline-start-color", PropId::BorderInlineStartColor},
    {"border-inline-start-style", PropId::BorderInlineStartStyle}, {"border-inline-start-width", PropId::BorderInlineStartWidth},
    {"border-inline-style", PropId::BorderInlineStyle}, {"border-inline-width", PropId::BorderInlineWidth}, {"border-left", PropId::BorderLeft},
    {"border-left-color", PropId::BorderLeftColor}, {"border-left-style", PropId::BorderLeftStyle}, {"border-left-width", PropId::BorderLeftWidth},
    {"border-radius", PropId::BorderRadius}, {"border-right", PropId::BorderRight}, {"border-right-color", PropId::BorderRightColor},
    {"border-right-style", PropId::BorderRightStyle}, {"border-right-width", PropId::BorderRightWidth}, {"border-spacing", PropId::BorderSpacing},
    {"border-start-end-radius", PropId::BorderStartEndRadius}, {"border-start-start-radius", PropId::BorderStartStartRadius}, {"border-style", PropId::BorderStyle},
    {"border-top", PropId::BorderTop}, {"border-top-color", PropId::BorderTopColor}, {"border-top-left-radius", PropId::BorderTopLeftRadius},
    {"border-top-right-radius", PropId::BorderTopRightRadius}, {"border-top-style", PropId::BorderTopStyle}, {"border-top-width", PropId::BorderTopWidth},
    {"border-width", PropId::BorderWidth}, {"bottom", PropId::Bottom}, {"box-shadow", PropId::BoxShadow}, {"box-sizing", PropId::BoxSizing},
    {"break-inside", PropId::BreakInside}, {"caption-side", PropId::CaptionSide}, {"clear", PropId::Clear}, {"clip", PropId::Clip}, {"clip-path", PropId::ClipPath},
    {"color", PropId::Color}, {"color-scheme", PropId::ColorScheme}, {"column-count", PropId::ColumnCount}, {"column-gap", PropId::ColumnGap},
    {"column-rule", PropId::ColumnRule}, {"column-rule-color", PropId::ColumnRuleColor}, {"column-rule-style", PropId::ColumnRuleStyle},
    {"column-rule-width", PropId::ColumnRuleWidth}, {"column-span", PropId::ColumnSpan}, {"column-width", PropId::ColumnWidth}, {"columns", PropId::Columns},
    {"contain", PropId::Contain}, {"contain-intrinsic-block-size", PropId::ContainIntrinsicHeight}, {"contain-intrinsic-height", PropId::ContainIntrinsicHeight},
    {"contain-intrinsic-inline-size", PropId::ContainIntrinsicWidth}, {"contain-intrinsic-size", PropId::ContainIntrinsicSize},
    {"contain-intrinsic-width", PropId::ContainIntrinsicWidth}, {"container", PropId::ContainerShorthand}, {"container-name", PropId::ContainerName},
    {"container-type", PropId::ContainerType}, {"content", PropId::Content}, {"content-visibility", PropId::ContentVisibility},
    {"counter-increment", PropId::CounterIncrement}, {"counter-reset", PropId::CounterReset}, {"counter-set", PropId::CounterSet}, {"direction", PropId::Direction},
    {"display", PropId::Display}, {"empty-cells", PropId::EmptyCells}, {"field-sizing", PropId::FieldSizing}, {"fill", PropId::Fill}, {"filter", PropId::Filter},
    {"flex", PropId::Flex}, {"flex-basis", PropId::FlexBasis}, {"flex-direction", PropId::FlexDirection}, {"flex-flow", PropId::FlexFlow},
    {"flex-grow", PropId::FlexGrow}, {"flex-shrink", PropId::FlexShrink}, {"flex-wrap", PropId::FlexWrap}, {"float", PropId::Float}, {"font", PropId::Font},
    {"font-family", PropId::FontFamily}, {"font-feature-settings", PropId::FontFeatureSettings}, {"font-kerning", PropId::FontKerning},
    {"font-optical-sizing", PropId::FontOpticalSizing}, {"font-size", PropId::FontSize}, {"font-stretch", PropId::FontStretch}, {"font-style", PropId::FontStyle},
    {"font-synthesis", PropId::FontSynthesis}, {"font-synthesis-small-caps", PropId::FontSynthesisSmallCaps}, {"font-synthesis-style", PropId::FontSynthesisStyle},
    {"font-synthesis-weight", PropId::FontSynthesisWeight}, {"font-variant", PropId::FontVariant}, {"font-variant-ligatures", PropId::FontVariantLigatures},
    {"font-variant-numeric", PropId::FontVariantNumeric}, {"font-variant-caps", PropId::FontVariantCaps}, {"font-variant-east-asian", PropId::FontVariantEastAsian}, {"font-variation-settings", PropId::FontVariationSettings}, {"font-weight", PropId::FontWeight},
    {"gap", PropId::Gap}, {"grid", PropId::Grid}, {"grid-area", PropId::GridArea}, {"grid-auto-columns", PropId::GridAutoColumns},
    {"grid-auto-flow", PropId::GridAutoFlow}, {"grid-auto-rows", PropId::GridAutoRows}, {"grid-column", PropId::GridColumn}, {"grid-column-end", PropId::GridColumnEnd},
    {"grid-column-start", PropId::GridColumnStart}, {"grid-row", PropId::GridRow}, {"grid-row-end", PropId::GridRowEnd}, {"grid-row-start", PropId::GridRowStart},
    {"grid-template", PropId::GridTemplate}, {"grid-template-areas", PropId::GridTemplateAreas}, {"grid-template-columns", PropId::GridTemplateColumns},
    {"grid-template-rows", PropId::GridTemplateRows}, {"height", PropId::Height}, {"hyphenate-character", PropId::HyphenateCharacter}, {"hyphens", PropId::Hyphens},
    {"inline-size", PropId::InlineSize}, {"inset", PropId::Inset}, {"inset-block", PropId::InsetBlock}, {"inset-block-end", PropId::InsetBlockEnd},
    {"inset-block-start", PropId::InsetBlockStart}, {"inset-inline", PropId::InsetInline}, {"inset-inline-end", PropId::InsetInlineEnd},
    {"inset-inline-start", PropId::InsetInlineStart}, {"isolation", PropId::Isolation}, {"justify-content", PropId::JustifyContent},
    {"justify-items", PropId::JustifyItems}, {"justify-self", PropId::JustifySelf}, {"left", PropId::Left}, {"letter-spacing", PropId::LetterSpacing},
    {"line-clamp", PropId::LineClamp}, {"line-height", PropId::LineHeight}, {"list-style", PropId::ListStyle}, {"list-style-image", PropId::ListStyleImage},
    {"list-style-position", PropId::ListStylePosition}, {"list-style-type", PropId::ListStyleType}, {"margin", PropId::Margin}, {"margin-block", PropId::MarginBlock},
    {"margin-block-end", PropId::MarginBlockEnd}, {"margin-block-start", PropId::MarginBlockStart}, {"margin-bottom", PropId::MarginBottom},
    {"margin-inline", PropId::MarginInline}, {"margin-inline-end", PropId::MarginInlineEnd}, {"margin-inline-start", PropId::MarginInlineStart},
    {"margin-left", PropId::MarginLeft}, {"margin-right", PropId::MarginRight}, {"margin-top", PropId::MarginTop}, {"marker", PropId::SvgStyle},
    {"marker-end", PropId::SvgStyle}, {"marker-mid", PropId::SvgStyle}, {"marker-start", PropId::SvgStyle}, {"mask", PropId::SvgStyle}, {"mask-clip", PropId::SvgStyle},
    {"mask-composite", PropId::SvgStyle}, {"mask-image", PropId::SvgStyle}, {"mask-mode", PropId::SvgStyle}, {"mask-origin", PropId::SvgStyle},
    {"mask-position", PropId::SvgStyle}, {"mask-repeat", PropId::SvgStyle},
    {"mask-size", PropId::SvgStyle}, {"mask-type", PropId::SvgStyle}, {"max-block-size", PropId::MaxBlockSize}, {"max-height", PropId::MaxHeight},
    {"max-inline-size", PropId::MaxInlineSize}, {"max-width", PropId::MaxWidth}, {"min-block-size", PropId::MinBlockSize}, {"min-height", PropId::MinHeight},
    {"min-inline-size", PropId::MinInlineSize}, {"min-width", PropId::MinWidth}, {"mix-blend-mode", PropId::MixBlendMode}, {"object-fit", PropId::ObjectFit},
    {"object-position", PropId::ObjectPosition}, {"opacity", PropId::Opacity}, {"order", PropId::Order}, {"outline", PropId::Outline},
    {"outline-color", PropId::OutlineColor}, {"outline-offset", PropId::OutlineOffset}, {"outline-style", PropId::OutlineStyle}, {"outline-width", PropId::OutlineWidth},
    {"overflow", PropId::Overflow}, {"overflow-wrap", PropId::OverflowWrap}, {"overflow-x", PropId::OverflowX}, {"overflow-y", PropId::OverflowY},
    {"overscroll-behavior", PropId::OverscrollBehavior}, {"overscroll-behavior-block", PropId::OverscrollBehaviorY},
    {"overscroll-behavior-inline", PropId::OverscrollBehaviorX}, {"overscroll-behavior-x", PropId::OverscrollBehaviorX},
    {"overscroll-behavior-y", PropId::OverscrollBehaviorY}, {"padding", PropId::Padding}, {"padding-block", PropId::PaddingBlock},
    {"padding-block-end", PropId::PaddingBlockEnd}, {"padding-block-start", PropId::PaddingBlockStart}, {"padding-bottom", PropId::PaddingBottom},
    {"padding-inline", PropId::PaddingInline}, {"padding-inline-end", PropId::PaddingInlineEnd}, {"padding-inline-start", PropId::PaddingInlineStart},
    {"padding-left", PropId::PaddingLeft}, {"padding-right", PropId::PaddingRight}, {"padding-top", PropId::PaddingTop}, {"perspective", PropId::Perspective},
    {"perspective-origin", PropId::PerspectiveOrigin}, {"place-content", PropId::PlaceContent}, {"place-items", PropId::PlaceItems}, {"place-self", PropId::PlaceSelf},
    {"pointer-events", PropId::PointerEvents}, {"position", PropId::Position}, {"position-anchor", PropId::PositionAnchor}, {"position-area", PropId::PositionArea},
    {"position-try", PropId::PositionTry}, {"position-try-fallbacks", PropId::PositionTryFallbacks}, {"position-try-order", PropId::PositionTryOrder},
    {"quotes", PropId::Quotes}, {"resize", PropId::Resize}, {"right", PropId::Right}, {"rotate", PropId::Rotate}, {"row-gap", PropId::RowGap}, {"scale", PropId::Scale},
    {"scroll-behavior", PropId::ScrollBehavior}, {"scroll-margin", PropId::ScrollMargin}, {"scroll-margin-block", PropId::ScrollMarginBlock},
    {"scroll-margin-block-end", PropId::ScrollMarginBottom}, {"scroll-margin-block-start", PropId::ScrollMarginTop}, {"scroll-margin-bottom", PropId::ScrollMarginBottom},
    {"scroll-margin-inline", PropId::ScrollMarginInline}, {"scroll-margin-inline-end", PropId::ScrollMarginRight},
    {"scroll-margin-inline-start", PropId::ScrollMarginLeft}, {"scroll-margin-left", PropId::ScrollMarginLeft}, {"scroll-margin-right", PropId::ScrollMarginRight},
    {"scroll-margin-top", PropId::ScrollMarginTop}, {"scroll-padding", PropId::ScrollPadding}, {"scroll-padding-block", PropId::ScrollPaddingBlock},
    {"scroll-padding-block-end", PropId::ScrollPaddingBottom}, {"scroll-padding-block-start", PropId::ScrollPaddingTop},
    {"scroll-padding-bottom", PropId::ScrollPaddingBottom}, {"scroll-padding-inline", PropId::ScrollPaddingInline},
    {"scroll-padding-inline-end", PropId::ScrollPaddingRight}, {"scroll-padding-inline-start", PropId::ScrollPaddingLeft},
    {"scroll-padding-left", PropId::ScrollPaddingLeft}, {"scroll-padding-right", PropId::ScrollPaddingRight}, {"scroll-padding-top", PropId::ScrollPaddingTop},
    {"scroll-snap-align", PropId::ScrollSnapAlign}, {"scroll-snap-stop", PropId::ScrollSnapStop}, {"scroll-snap-type", PropId::ScrollSnapType},
    {"scroll-timeline", PropId::ScrollTimeline}, {"scroll-timeline-axis", PropId::ScrollTimelineAxis}, {"scroll-timeline-name", PropId::ScrollTimelineName},
    {"scrollbar-color", PropId::ScrollbarColor}, {"scrollbar-gutter", PropId::ScrollbarGutter}, {"scrollbar-width", PropId::ScrollbarWidth},
    {"tab-size", PropId::TabSize}, {"table-layout", PropId::TableLayout}, {"text-align", PropId::TextAlign}, {"text-align-last", PropId::TextAlignLast},
    {"text-box", PropId::TextBox}, {"text-box-edge", PropId::TextBoxEdge}, {"text-box-trim", PropId::TextBoxTrim}, {"text-decoration", PropId::TextDecoration},
    {"text-decoration-color", PropId::TextDecorationColor}, {"text-decoration-line", PropId::TextDecorationLine},
    {"text-decoration-skip-ink", PropId::TextDecorationSkipInk}, {"text-decoration-style", PropId::TextDecorationStyle},
    {"text-decoration-thickness", PropId::TextDecorationThickness}, {"text-indent", PropId::TextIndent}, {"text-overflow", PropId::TextOverflow},
    {"text-shadow", PropId::TextShadow}, {"text-transform", PropId::TextTransform}, {"text-underline-offset", PropId::TextUnderlineOffset},
    {"text-wrap", PropId::TextWrap}, {"text-wrap-mode", PropId::TextWrapMode}, {"text-wrap-style", PropId::TextWrapStyle}, {"timeline-scope", PropId::TimelineScope},
    {"top", PropId::Top}, {"transform", PropId::Transform}, {"transform-origin", PropId::TransformOrigin}, {"transform-style", PropId::TransformStyle},
    {"transition", PropId::Transition}, {"transition-behavior", PropId::TransitionBehavior}, {"transition-delay", PropId::TransitionDelay}, {"transition-duration", PropId::TransitionDuration},
    {"transition-property", PropId::TransitionProperty}, {"transition-timing-function", PropId::TransitionTimingFunction}, {"translate", PropId::Translate},
    {"unicode-bidi", PropId::UnicodeBidi}, {"vertical-align", PropId::VerticalAlign}, {"view-timeline", PropId::ViewTimeline},
    {"view-timeline-axis", PropId::ViewTimelineAxis}, {"view-timeline-inset", PropId::ViewTimelineInset}, {"view-timeline-name", PropId::ViewTimelineName},
    {"view-transition-class", PropId::ViewTransitionClass}, {"view-transition-name", PropId::ViewTransitionName},
    {"visibility", PropId::Visibility}, {"white-space", PropId::WhiteSpace}, {"white-space-collapse", PropId::WhiteSpaceCollapse}, {"width", PropId::Width},
    {"will-change", PropId::WillChange}, {"word-break", PropId::WordBreak}, {"word-spacing", PropId::WordSpacing}, {"writing-mode", PropId::WritingMode},
    {"z-index", PropId::ZIndex}, {"zoom", PropId::Zoom},
};

static constexpr uint32_t name_hash(std::string_view name) {
    uint32_t h = 2166136261u;
    for (const char c : name) h = (h ^ static_cast<unsigned char>(c)) * 16777619u;
    return h ^ h >> 15;
}

// Places in kPropNames + 1 by hash, the next free one is taken
static constexpr auto kPropPlaces = [] {
    std::array<uint16_t, std::bit_ceil(std::size(kPropNames) * 2)> places{};
    for (size_t i = 0; i < std::size(kPropNames); ++i) {
        size_t at = name_hash(kPropNames[i].first) % places.size();
        while (places[at]) at = (at + 1) % places.size();
        places[at] = static_cast<uint16_t>(i + 1);
    }
    return places;
}();

static PropId lookup_box_prop_id(std::string_view p) {
    for (size_t at = name_hash(p) % kPropPlaces.size(); kPropPlaces[at]; at = (at + 1) % kPropPlaces.size()) {
        const auto& [name, id] = kPropNames[kPropPlaces[at] - 1];
        if (name == p) return id;
    }
    return PropId::Unknown;
}

std::vector<std::string> property_names() {
    std::vector<std::string_view> known;
    for (const auto& [name, id] : kPropNames)
        if (!name.starts_with("-moz-")) known.push_back(name);
    add_text_properties(known);
    std::vector<std::string> names(known.begin(), known.end());
    for (const auto& [old, name] : kRenamed) names.emplace_back(old);
    for (const auto& [old, name] : kWebkit) names.push_back("-webkit-" + std::string(old));
    for (const std::string_view name : kSame) names.push_back("-webkit-" + std::string(name));
    for (const std::string_view name : known)
        if (has_webkit_group(name)) names.push_back("-webkit-" + std::string(name));
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    std::erase_if(names, [](const std::string& name) {
        const std::string_view now = standard_name(name);
        return name.starts_with("-brwsr-") || (lookup_box_prop_id(now) == PropId::Unknown && !is_svg_property(now));
    });
    return names;
}

std::string_view close_blocks(std::string_view s, std::string& buf) {
    std::string open;
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        const bool quoted = !open.empty() && (open.back() == '"' || open.back() == '\'');
        if (c == '\\') {
            if (++i == s.size()) s.remove_suffix(1);
        } else if (!open.empty() && (c == open.back() || (quoted && (c == '\n' || c == '\f')))) {
            open.pop_back();
        } else if (!quoted && (c == '"' || c == '\'')) {
            open.push_back(c);
        } else if (!quoted && c == '(') {
            open.push_back(')');
        }
    }
    if (open.empty()) return s;
    std::string closed(s);
    while (!open.empty()) {
        closed.push_back(open.back());
        open.pop_back();
    }
    buf = std::move(closed);
    return buf;
}

// CSS Syntax 3: a token may begin right after another one, as in url(a)no-repeat, 20px"Arial" or solid#fff
std::string_view separate_tokens(std::string_view s, std::string& buf) {
    if (s.find_first_of(")\"'%#[]") == std::string_view::npos) return s;
    const auto word = [](char c) { return is_ascii_alpha(c) || is_ascii_digit(c) || c == '_' || c == '\\' || static_cast<unsigned char>(c) >= 0x80; };
    std::string out;
    size_t from = 0; // copied up to here
    int depth = 0;
    enum class End : uint8_t { Other, Word, Closed, Percent } end = End::Other; // of the character before
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        const char next = i + 1 < s.size() ? s[i + 1] : 0;
        const bool quote = c == '"' || c == '\'';
        const bool number = is_ascii_digit(c) || (c == '.' && is_ascii_digit(next));
        const bool minus = (c == '-' || c == '+') && depth == 0 && (is_ascii_digit(next) || next == '.');
        if (((quote || c == '#' || c == '[') && end != End::Other) || ((end == End::Closed || end == End::Percent) && (word(c) || number || minus || (c == '-' && word(next) && !is_ascii_digit(next))))) {
            out.append(s.substr(from, i - from)).append(" ");
            from = i;
        }
        end = End::Other;
        if (quote) {
            for (++i; i < s.size() && s[i] != c; ++i) if (s[i] == '\\') ++i;
            end = End::Closed;
        } else if (c == '(') {
            ++depth;
            if (i < 3 || !ascii_ieq(s.substr(i - 3, 3), "url")) continue;
            size_t k = i + 1;
            while (k < s.size() && is_ascii_space(s[k])) ++k;
            if (k < s.size() && (s[k] == '"' || s[k] == '\'')) continue;
            while (k < s.size() && s[k] != ')') k += s[k] == '\\' ? 2 : 1;
            i = k - 1;
        } else if (c == ')' || c == ']') {
            depth -= c == ')';
            end = End::Closed;
        } else if (c == '%') {
            end = End::Percent;
        } else if (word(c) || c == '-') {
            if (c == '\\') ++i;
            end = End::Word;
        }
    }
    if (from == 0) return s;
    buf = std::move(out.append(s.substr(from)));
    return buf;
}

std::vector<Declaration> parse_declarations(std::string_view decls, bool drop_unknown) {
    std::vector<Declaration> out;
    std::string tokens_buf;
    std::string clean_buf;
    if (decls.find("/*") != std::string_view::npos) {
        clean_buf = strip_comments(decls, CommentGap::InValues);
        decls = clean_buf;
    }
    size_t i = 0, n = decls.size();
    while (i < n) {
        size_t semi = i;
        bool bad = false; // CSS Syntax 3 §8.1: a bad string or url makes a declaration invalid
        for (int paren = 0; semi < n; semi = css_token_end(decls, semi, &bad)) {
            const char c = decls[semi];
            if (c == ';' && paren == 0) break;
            if (c == '(') ++paren;
            else if (c == ')' && paren > 0) --paren;
        }
        std::string_view item = trim_view(decls.substr(i, semi - i));
        i = (semi < n) ? (semi + 1) : n;
        size_t colon = item.find(':');
        if (colon == std::string_view::npos || bad) continue;
        std::string_view raw_prop = trim_view(item.substr(0, colon));
        if (raw_prop.empty()) continue;

        PropId pid = PropId::Unknown;
        char low_buf[64];
        std::string prop_heap;
        std::string_view prop_sv, old_prop;
        if (raw_prop.size() >= 2 && raw_prop[0] == '-' && raw_prop[1] == '-') {
            pid = PropId::Custom;
            prop_sv = raw_prop;
        } else if (raw_prop.size() <= sizeof(low_buf)) {
            bool has_upper = false;
            for (char c : raw_prop) {
                if (c >= 'A' && c <= 'Z') { has_upper = true; break; }
            }
            if (has_upper) {
                for (size_t k = 0; k < raw_prop.size(); ++k) low_buf[k] = ascii_lower_char(raw_prop[k]);
                prop_sv = std::string_view(low_buf, raw_prop.size());
            } else {
                prop_sv = raw_prop;
            }
            old_prop = prop_sv;
            prop_sv = standard_name(prop_sv);
            pid = lookup_prop_id(prop_sv);
            if (drop_unknown && pid == PropId::Unknown) continue;
        } else {
            if (drop_unknown) continue;
            prop_heap = ascii_lower(raw_prop);
            prop_sv = prop_heap;
            pid = PropId::Unknown;
        }

        std::string_view val = trim_view(item.substr(colon + 1));
        const bool imp = cut_important(val);
        if (pid != PropId::Custom) val = standard_value(old_prop, separate_tokens(val, tokens_buf));
        if (!val.empty() || pid == PropId::Custom) { // `--x:;` declares an empty value
            out.push_back({std::string(prop_sv), std::string(val), imp, pid});
        }
    }
    return out;
}

bool cut_important(std::string_view& val) {
    val = trim_view(val);
    constexpr std::string_view kWord = "important";
    if (val.size() <= kWord.size() || !ascii_ieq(val.substr(val.size() - kWord.size()), kWord)) return false;
    const std::string_view before = trim_view(val.substr(0, val.size() - kWord.size()));
    if (before.empty() || before.back() != '!') return false;
    val = trim_view(before.substr(0, before.size() - 1));
    return true;
}

std::vector<Declaration> parse_inline_style(std::string_view decls, bool drop_unknown) {
    std::string buf;
    return parse_declarations(close_blocks(decls, buf), drop_unknown);
}

std::vector<Declaration> parse_inline_style(std::string_view decls) {
    return parse_inline_style(decls, false);
}

size_t scan_css_number(std::string_view s, float& out) {
    auto digits = [&](size_t i) {
        while (i < s.size() && is_ascii_digit(s[i])) ++i;
        return i;
    };
    const size_t begin = !s.empty() && (s[0] == '+' || s[0] == '-') ? 1 : 0;
    size_t n = digits(begin);
    if (n < s.size() && s[n] == '.' && digits(n + 1) > n + 1) n = digits(n + 1);
    if (n == begin) return 0;
    if (n < s.size() && (s[n] == 'e' || s[n] == 'E')) {
        const size_t exp = n + 1 < s.size() && (s[n + 1] == '+' || s[n + 1] == '-') ? n + 2 : n + 1;
        if (digits(exp) > exp) n = digits(exp);
    }
    if (!parse_float(s.substr(0, n), out)) return 0;
    out = std::clamp(out, -std::numeric_limits<float>::max(), std::numeric_limits<float>::max());
    return n;
}

Stylesheet parse_css(std::string_view css, const MediaEnv& env, std::string_view base_url) {
    Stylesheet sheet;
    sheet.sheet_id = g_next_sheet_id.fetch_add(1, std::memory_order_relaxed);
    sheet.base_url.assign(base_url.data(), base_url.size());
    if (!css.empty()) {
        uint64_t h = 14695981039346656037ULL;
        for (unsigned char c : css) {
            h ^= c;
            h *= 1099511628211ULL;
        }
        sheet.source_hash = h ? h : 1ULL;
    }
    const Url base = base_url.empty() ? Url{} : Url::parse(base_url);
    uint32_t order = 0;
    uint32_t anon_layer_id = 0;
    std::vector<ScopeCondition> scopes;
    NamespaceMap namespaces;
    NamespaceMap* const outer = std::exchange(g_namespaces, &namespaces);
    parse_rules_into(css, sheet, order, env, 0, {}, anon_layer_id, scopes, {}, base, fingerprint(kNoText, base_url));
    g_namespaces = outer;
    return sheet;
}

void put_into_layer(Stylesheet& sheet, const std::string& layer) {
    for (StyleRule& rule : sheet.rules.edit()) rule.layer = rule.layer.empty() ? layer : join_layer_name(layer, rule.layer);
    const std::vector<std::string> inner = std::exchange(sheet.layer_order, {});
    register_layer(sheet, layer);
    for (const std::string& name : inner) register_layer(sheet, join_layer_name(layer, name));
    for (const unsigned char c : layer) sheet.sheet_id = (sheet.sheet_id ^ c) * 1099511628211ULL;
    sheet.sheet_id |= 1ULL << 63; // not one that the parser gives
}

Stylesheet parse_css(std::string_view css, float viewport_w, float viewport_h, std::string_view base_url) {
    return parse_css(css, MediaEnv{viewport_w, viewport_h, 1.0f, false}, base_url);
}

std::string_view language_of(const Node* node) {
    for (const Node* n = node; n; n = n->parent)
        if (const std::string* lang = n->is_element() ? n->find_attr_lower("lang") : nullptr; lang && !trim_view(*lang).empty()) return trim_view(*lang);
    return "en";
}

bool matches_selector(const Node* node, const ComplexSelector& sel, std::string_view doc_hash, const Node* scope_root) {
    if (sel.parts.empty()) return false;
    return match_from(node, sel, sel.parts.size() - 1, PseudoElement::None, {nullptr, doc_hash, scope_root}) == Match::Yes;
}

bool matches_transition_part(const Node& part, const TransitionPart& want) {
    if (part.tag != want.tag) return false;
    if (!want.name.empty() && want.name != "*" && part.attr_lower("name") != want.name) return false;
    if (!std::all_of(want.classes.begin(), want.classes.end(), [&](const std::string& c) { return part.has_class(c); })) return false;
    return !want.only_child || (part.parent && part.parent->children.size() == 1 && part.tag != "::view-transition");
}

Node* named_transition_part(const Document& doc, std::string_view pseudo, bool* names_one) {
    SimpleSelector sel;
    const bool one = pseudo.starts_with("::view-transition") && parse_transition_part(pseudo.substr(2), sel) && sel.transition->name != "*" && sel.transition->classes.empty();
    if (names_one) *names_one = one;
    Node* const tree = doc.transition_root();
    if (!tree || !one) return nullptr;
    Node* found = nullptr;
    walk_nodes(tree, true, [&](Node* n) {
        if (!found && matches_transition_part(*n, *sel.transition)) found = n;
        return !found;
    });
    return found;
}

bool matches_selector_pseudo(const Node* node, const ComplexSelector& sel, PseudoElement pe, std::string_view doc_hash) {
    if (sel.parts.empty()) return false;
    return match_from(node, sel, sel.parts.size() - 1, pe, {nullptr, doc_hash}) == Match::Yes;
}

bool matches_selector_in_shadow(const Node* node, const ComplexSelector& sel, const Node* shadow_host,
                                PseudoElement pe, std::string_view doc_hash) {
    if (sel.parts.empty()) return false;
    return match_from(node, sel, sel.parts.size() - 1, pe, {shadow_host, doc_hash}) == Match::Yes;
}

bool matches_selector_scoped(const Node* node, const ComplexSelector& sel, const Node* scope_root,
                             const Node* shadow_host, PseudoElement pe, std::string_view doc_hash) {
    if (sel.parts.empty()) return false;
    return match_from(node, sel, sel.parts.size() - 1, pe, {shadow_host, doc_hash, scope_root}) == Match::Yes;
}

MatchSubject::MatchSubject(const Node* n) : _before(std::exchange(g_match_subject, n)) {}
MatchSubject::~MatchSubject() { g_match_subject = _before; }

bool matches_rightmost_simple(const Node* node, const ComplexSelector& sel,
                              PseudoElement pe, const Node* shadow_host,
                              std::string_view doc_hash, const SiblingInfo* sib) {
    if (sel.parts.empty()) return false;
    return match_simple(node, sel.parts.back(), pe, {shadow_host, doc_hash}, sib);
}

bool matches_selector_ex(const Node* node, const ComplexSelector& sel,
                         const Node* scope_root, const Node* shadow_host,
                         PseudoElement pe, std::string_view doc_hash,
                         const SiblingInfo* sib) {
    if (sel.parts.empty()) return false;
    return match_from(node, sel, sel.parts.size() - 1, pe, {shadow_host, doc_hash, scope_root}, sib) == Match::Yes;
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

bool matches_part_selector(const Node* node, const Node* host, const ComplexSelector& sel, const Node* scope_root,
                           const Node* shadow_host, PseudoElement pe, std::string_view doc_hash) {
    return match_from(node, sel, sel.parts.size() - 1, pe, {shadow_host, doc_hash, scope_root, nullptr, nullptr, host}) == Match::Yes;
}

bool matches_slotted_selector(const Node* slotted_node, const Node* slot_node,
                              const ComplexSelector& sel, const Node* shadow_host,
                              std::string_view doc_hash) {
    if (!slotted_node || !slotted_node->is_element() || !slot_node || sel.parts.empty()) return false;
    if (sel.parts.back().pseudo_element != PseudoElement::Slotted) return false;
    // CSS Scoping 3.2.3: the nodes after flattening, so what is in a <slot> and not that itself
    if (slotted_node->tag == "slot" && slotted_node->tree_root()->shadow_host) return false;
    return match_from(slot_node, sel, sel.parts.size() - 1, PseudoElement::Slotted,
                      {shadow_host, doc_hash, nullptr, slotted_node}) == Match::Yes;
}

bool matches_selector_list(const Node* node, const std::vector<ComplexSelector>& sels, std::string_view doc_hash, const Node* scope_root) {
    for (const auto& s : sels)
        if (matches_selector(node, s, doc_hash, scope_root)) return true;
    return false;
}

Node* query_selector(Node* root, std::string_view selector, const Node* scope_root) {
    if (!root) return nullptr;
    std::string_view s = trim_view(selector);
    if (s.empty()) return nullptr;
    if (s[0] == '#' && is_plain_ident(s.substr(1))) {
        std::string_view id = s.substr(1);
        if (root->owner_doc && root == root->owner_doc->root.get()) {
            return root->owner_doc->get_element_by_id(id);
        }
        const std::string_view want = id;
        return find_in_tree(root, [&](const Node* n) { return n->id_attr() == want; });
    }
    if (s[0] == '.' && is_plain_ident(s.substr(1))) {
        const std::string_view want = s.substr(1);
        const uint64_t bits = selector_bloom_bits('.', want); // most elements are left out without a look at their text
        return find_in_tree(root, [&](const Node* n) { return !(bits & ~node_bloom_bits(n)) && n->has_class(want); });
    }
    if (is_plain_ascii_tag(s)) {
        char buf[64];
        std::string heap;
        const std::string_view want = lower_into_buf(s, buf, heap);
        return find_in_tree(root, [&](const Node* n) { return n->tag == want; });
    }
    if (s.size() >= 3 && s.front() == '[' && s.back() == ']') {
        std::string_view inner = trim_view(s.substr(1, s.size() - 2));
        if (is_plain_ident(inner)) {
            char buf[64];
            std::string heap;
            const std::string_view want = lower_into_buf(inner, buf, heap);
            return find_in_tree(root, [&](const Node* n) { return n->has_attr(want); });
        }
    }
    auto sels = parse_selector_list_cached(s);
    if (!sels || sels->empty()) return nullptr;
    ScopedMatchMemo memo;
    return find_in_tree(root, [&](const Node* n) { return matches_selector_list(n, *sels, {}, scope_root); });
}

std::vector<Node*> query_selector_all(Node* root, std::string_view selector, const Node* scope_root) {
    std::vector<Node*> out;
    if (!root) return out;
    std::string_view s = trim_view(selector);
    if (s.empty()) return out;
    if (s[0] == '#' && is_plain_ident(s.substr(1))) {
        std::string_view id = s.substr(1);
        if (root->owner_doc && root == root->owner_doc->root.get()) {
            Node* first = root->owner_doc->get_element_by_id(id);
            if (!first) return out;
            if (root->owner_doc->is_unique_id(id)) {
                out.push_back(first);
                return out;
            }
        }
        const std::string_view want = id;
        collect_in_tree(root, out, [&](const Node* n) { return n->id_attr() == want; });
        return out;
    }
    if (s[0] == '.' && is_plain_ident(s.substr(1))) {
        const std::string_view want = s.substr(1);
        const uint64_t bits = selector_bloom_bits('.', want);
        collect_in_tree(root, out, [&](const Node* n) { return !(bits & ~node_bloom_bits(n)) && n->has_class(want); });
        return out;
    }
    if (is_plain_ascii_tag(s)) {
        char buf[64];
        std::string heap;
        const std::string_view want = lower_into_buf(s, buf, heap);
        collect_in_tree(root, out, [&](const Node* n) { return n->tag == want; });
        return out;
    }
    if (s.size() >= 3 && s.front() == '[' && s.back() == ']') {
        std::string_view inner = trim_view(s.substr(1, s.size() - 2));
        if (is_plain_ident(inner)) {
            char buf[64];
            std::string heap;
            const std::string_view want = lower_into_buf(inner, buf, heap);
            collect_in_tree(root, out, [&](const Node* n) { return n->has_attr(want); });
            return out;
        }
    }
    auto sels = parse_selector_list_cached(s);
    if (!sels || sels->empty()) return out;
    ScopedMatchMemo memo;
    collect_in_tree(root, out, [&](const Node* n) { return matches_selector_list(n, *sels, {}, scope_root); });
    return out;
}

size_t find_unescaped(std::string_view s, char stop, size_t from) {
    while (from < s.size() && s[from] != stop) from += s[from] == '\\' ? 2 : 1;
    return std::min(from, s.size());
}

std::string serialize_identifier(std::string_view name) {
    std::string out;
    for (size_t i = 0; i < name.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(name[i]);
        const bool digit = c >= '0' && c <= '9', plain = c >= 0x80 || c == '-' || c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (c < 0x20 || c == 0x7f || (digit && (i == 0 || (i == 1 && name[0] == '-')))) {
            char hex[8];
            std::snprintf(hex, sizeof hex, "\\%x ", c);
            out += hex;
        } else {
            if (!(digit || plain) || (c == '-' && name.size() == 1)) out += '\\';
            out += static_cast<char>(c);
        }
    }
    return out;
}

std::string unescape_css_string(std::string_view s) {
    if (s.find('\\') == std::string_view::npos) return std::string(s);
    std::string out;
    out.reserve(s.size());
    size_t i = 0, n = s.size();
    while (i < n) {
        if (s[i] == '\\' && i + 1 < n) {
            ++i;
            if (s[i] == '\n') { // the string goes on in the next line
                ++i;
            } else if (is_ascii_hex(s[i])) {
                uint32_t cp = 0;
                int digits = 0;
                while (i < n && digits < 6 && is_ascii_hex(s[i])) {
                    cp = (cp << 4) | static_cast<uint32_t>(hex_val(s[i++]));
                    ++digits;
                }
                if (i < n && is_ascii_space(s[i])) ++i;
                append_utf8(out, cp == 0 || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu) ? 0xFFFDu : cp);
            } else {
                out.push_back(s[i++]);
            }
        } else {
            out.push_back(s[i++]);
        }
    }
    return out;
}

} // namespace brwsr
