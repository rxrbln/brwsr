// CSS3/4 cascade, inheritance, calc(), logical properties, floats, and UA stylesheet
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "css/style.h"
#include "core/str.h"

#include <algorithm>
#include <cmath>

namespace brwsr {

namespace {

bool parse_length(std::string_view raw, Length& out, float font_px = 16.0f, float root_px = 16.0f, float vw = 1280.0f, float vh = 800.0f);

// Evaluates simple calc(a + b - c * d / e) producing (pct_coeff, px_val)
struct CalcVal { float pct = 0.0f, px = 0.0f; bool ok = false; };

CalcVal eval_calc_expr(std::string_view expr, float font_px, float root_px, float vw, float vh) {
    size_t i = 0, n = expr.size();
    auto skip = [&]() { while (i < n && is_ascii_space(expr[i])) ++i; };

    std::function<CalcVal()> parse_add;
    auto parse_atom = [&]() -> CalcVal {
        skip();
        if (i >= n) return {};
        if (expr[i] == '(') {
            ++i;
            CalcVal v = parse_add();
            skip();
            if (i < n && expr[i] == ')') ++i;
            return v;
        }
        if (ascii_istarts_with(expr.substr(i), "calc(")) {
            i += 4;
            return parse_add();
        }
        size_t start = i;
        if (expr[i] == '+' || expr[i] == '-') ++i;
        while (i < n && (is_ascii_digit(expr[i]) || expr[i] == '.')) ++i;
        size_t ustart = i;
        while (i < n && (is_ascii_alpha(expr[i]) || expr[i] == '%')) ++i;
        if (i == start) return {};
        float v = 0.0f;
        if (!parse_float(expr.substr(start, ustart - start), v)) return {};
        std::string_view u = expr.substr(ustart, i - ustart);
        if (u == "%") return {v, 0.0f, true};
        if (ascii_ieq(u, "em")) return {0.0f, v * font_px, true};
        if (ascii_ieq(u, "rem")) return {0.0f, v * root_px, true};
        if (ascii_ieq(u, "vw")) return {0.0f, vw * v * 0.01f, true};
        if (ascii_ieq(u, "vh")) return {0.0f, vh * v * 0.01f, true};
        return {0.0f, v, true};
    };

    auto parse_mul = [&]() -> CalcVal {
        CalcVal lhs = parse_atom();
        if (!lhs.ok) return lhs;
        for (;;) {
            skip();
            if (i >= n || (expr[i] != '*' && expr[i] != '/')) break;
            char op = expr[i++];
            CalcVal rhs = parse_atom();
            if (!rhs.ok) return {};
            if (op == '*') {
                float s = (rhs.pct == 0.0f) ? rhs.px : lhs.px;
                if (rhs.pct == 0.0f) { lhs.pct *= s; lhs.px *= s; }
                else { lhs.pct = rhs.pct * lhs.px; lhs.px = rhs.px * lhs.px; }
            } else {
                if (std::fabs(rhs.px) < 1e-6f) return {};
                lhs.pct /= rhs.px;
                lhs.px /= rhs.px;
            }
        }
        return lhs;
    };

    parse_add = [&]() -> CalcVal {
        CalcVal lhs = parse_mul();
        if (!lhs.ok) return lhs;
        for (;;) {
            skip();
            if (i >= n || (expr[i] != '+' && expr[i] != '-')) break;
            char op = expr[i++];
            CalcVal rhs = parse_mul();
            if (!rhs.ok) return {};
            if (op == '+') { lhs.pct += rhs.pct; lhs.px += rhs.px; }
            else { lhs.pct -= rhs.pct; lhs.px -= rhs.px; }
        }
        return lhs;
    };

    return parse_add();
}

bool parse_length(std::string_view raw, Length& out, float font_px, float root_px, float vw, float vh) {
    std::string_view s = trim_view(raw);
    if (s.empty()) return false;
    if (ascii_ieq(s, "auto") || ascii_ieq(s, "none") || ascii_ieq(s, "initial")) {
        out = Length::auto_len();
        return true;
    }
    if (ascii_ieq(s, "max-content") || ascii_ieq(s, "fit-content") || ascii_ieq(s, "min-content")) {
        out = Length::max_content();
        return true;
    }
    if (s == "0") {
        out = Length::px(0.0f);
        return true;
    }
    if (ascii_istarts_with(s, "calc(") && s.back() == ')') {
        CalcVal cv = eval_calc_expr(s.substr(5, s.size() - 6), font_px, root_px, vw, vh);
        if (!cv.ok) return false;
        out = (cv.pct == 0.0f) ? Length::px(cv.px) : Length::calc(cv.pct, cv.px);
        return true;
    }
    if ((ascii_istarts_with(s, "min(") || ascii_istarts_with(s, "max(") || ascii_istarts_with(s, "clamp(")) && s.back() == ')') {
        size_t open = s.find('(');
        std::string_view fn = s.substr(0, open);
        std::string_view inner = s.substr(open + 1, s.size() - open - 2);
        std::vector<float> vals;
        size_t p = 0, st = 0;
        int d = 0;
        while (p <= inner.size()) {
            if (p < inner.size()) { if (inner[p] == '(') ++d; else if (inner[p] == ')' && d > 0) --d; }
            if (p == inner.size() || (inner[p] == ',' && d == 0)) {
                Length arg;
                if (parse_length(inner.substr(st, p - st), arg, font_px, root_px, vw, vh) && !arg.is_auto())
                    vals.push_back(arg.resolve(vw, font_px, root_px, vw, vh));
                st = p + 1;
            }
            ++p;
        }
        if (vals.empty()) return false;
        float res = vals[0];
        if (ascii_ieq(fn, "min")) { for (float v : vals) res = std::min(res, v); }
        else if (ascii_ieq(fn, "max")) { for (float v : vals) res = std::max(res, v); }
        else if (vals.size() >= 3) { res = std::clamp(vals[1], vals[0], vals[2]); }
        out = Length::px(res);
        return true;
    }

    float v = 0.0f;
    if (!parse_float(s, v)) return false;

    size_t u = 0;
    while (u < s.size() && (is_ascii_digit(s[u]) || s[u] == '.' || s[u] == '-' || s[u] == '+')) ++u;
    std::string_view unit = trim_view(s.substr(u));
    if (unit.empty() || ascii_ieq(unit, "px")) out = {v, 0, Length::Unit::Px};
    else if (unit == "%") out = {v, 0, Length::Unit::Percent};
    else if (ascii_ieq(unit, "em")) out = {v, 0, Length::Unit::Em};
    else if (ascii_ieq(unit, "rem")) out = {v, 0, Length::Unit::Rem};
    else if (ascii_ieq(unit, "vw") || ascii_ieq(unit, "dvw") || ascii_ieq(unit, "svw")) out = {v, 0, Length::Unit::Vw};
    else if (ascii_ieq(unit, "vh") || ascii_ieq(unit, "dvh") || ascii_ieq(unit, "svh")) out = {v, 0, Length::Unit::Vh};
    else if (ascii_ieq(unit, "fr")) out = {v, 0, Length::Unit::Fr};
    else if (ascii_ieq(unit, "pt")) out = {v * (96.0f / 72.0f), 0, Length::Unit::Px};
    else if (ascii_ieq(unit, "ch")) out = {v * font_px * 0.55f, 0, Length::Unit::Px};
    else if (ascii_ieq(unit, "ex")) out = {v * font_px * 0.5f, 0, Length::Unit::Px};
    else return false;
    return true;
}

std::vector<std::string_view> split_css_tokens(std::string_view val) {
    std::vector<std::string_view> out;
    size_t i = 0, n = val.size();
    while (i < n) {
        while (i < n && is_ascii_space(val[i])) ++i;
        if (i >= n) break;
        size_t start = i;
        int p = 0;
        char q = 0;
        while (i < n && (!is_ascii_space(val[i]) || p > 0 || q)) {
            char c = val[i++];
            if (q) { if (c == '\\' && i < n) ++i; else if (c == q) q = 0; }
            else if (c == '"' || c == '\'') q = c;
            else if (c == '(') ++p;
            else if (c == ')' && p > 0) --p;
        }
        out.push_back(val.substr(start, i - start));
    }
    return out;
}

float parse_px_val(std::string_view raw, float font_px, float root_px, float vw, float vh, float fallback = 0.0f) {
    Length l;
    if (!parse_length(raw, l, font_px, root_px, vw, vh) || l.is_auto()) return fallback;
    return l.resolve(0.0f, font_px, root_px, vw, vh);
}

void parse_edges(std::string_view val, Edges& e, float font_px, float root_px, float vw, float vh) {
    auto toks = split_css_tokens(val);
    Length v[4];
    int cnt = 0;
    for (auto t : toks) {
        if (cnt >= 4) break;
        if (parse_length(t, v[cnt], font_px, root_px, vw, vh)) ++cnt;
    }
    if (cnt == 1) e.top = e.right = e.bottom = e.left = v[0];
    else if (cnt == 2) { e.top = e.bottom = v[0]; e.right = e.left = v[1]; }
    else if (cnt == 3) { e.top = v[0]; e.right = e.left = v[1]; e.bottom = v[2]; }
    else if (cnt == 4) { e.top = v[0]; e.right = v[1]; e.bottom = v[2]; e.left = v[3]; }
}

bool parse_color_or_current(std::string_view tok, Color current_color, Color& out) {
    if (ascii_ieq(trim_view(tok), "currentColor")) { out = current_color; return true; }
    return parse_css_color(tok, out);
}

void parse_border_side(std::string_view val, float& w, Color& c, float font_px, float root_px, float vw, float vh, Color current_color, BorderStyle* out_style = nullptr) {
    auto toks = split_css_tokens(val);
    bool none = false, got_w = false, got_c = false;
    for (auto t : toks) {
        if (ascii_ieq(t, "none") || ascii_ieq(t, "hidden")) { none = true; if (out_style) *out_style = BorderStyle::None; continue; }
        if (t == "0") { w = 0.0f; got_w = true; continue; }
        if (ascii_ieq(t, "dashed")) { if (out_style) *out_style = BorderStyle::Dashed; continue; }
        if (ascii_ieq(t, "dotted")) { if (out_style) *out_style = BorderStyle::Dotted; continue; }
        if (ascii_ieq(t, "solid") || ascii_ieq(t, "double") || ascii_ieq(t, "inset") || ascii_ieq(t, "outset")) {
            if (out_style) *out_style = BorderStyle::Solid;
            continue;
        }
        if (ascii_ieq(t, "thin")) { w = 1.0f; got_w = true; continue; }
        if (ascii_ieq(t, "medium")) { w = 3.0f; got_w = true; continue; }
        if (ascii_ieq(t, "thick")) { w = 5.0f; got_w = true; continue; }
        Length l;
        if (!got_w && parse_length(t, l, font_px, root_px, vw, vh) && !l.is_auto()) {
            w = l.resolve(0.0f, font_px, root_px, vw, vh);
            got_w = true;
            continue;
        }
        Color col;
        if (parse_color_or_current(t, current_color, col)) { c = col; got_c = true; }
    }
    if (none) { w = 0.0f; return; }
    if (!got_w && !toks.empty()) w = 1.0f;
    if (!got_c && c.transparent()) c = current_color;
}

std::string unescape_css_string(std::string_view s) {
    if (s.find('\\') == std::string_view::npos) return std::string(s);
    std::string out;
    out.reserve(s.size());
    size_t i = 0, n = s.size();
    while (i < n) {
        if (s[i] == '\\' && i + 1 < n) {
            ++i;
            if (is_ascii_hex(s[i])) {
                uint32_t cp = 0;
                int digits = 0;
                while (i < n && digits < 6 && is_ascii_hex(s[i])) {
                    cp = (cp << 4) | static_cast<uint32_t>(hex_val(s[i++]));
                    ++digits;
                }
                if (i < n && is_ascii_space(s[i])) ++i;
                if (cp > 0 && cp <= 0x10FFFFu) append_utf8(out, cp);
            } else {
                out.push_back(s[i++]);
            }
        } else {
            out.push_back(s[i++]);
        }
    }
    return out;
}

std::string extract_css_url(std::string_view val) {
    size_t p = val.find("url(");
    if (p == std::string_view::npos) p = val.find("URL(");
    if (p == std::string_view::npos) return {};
    size_t s = p + 4;
    while (s < val.size() && is_ascii_space(val[s])) ++s;
    if (s < val.size() && (val[s] == '"' || val[s] == '\'')) {
        char q = val[s++];
        size_t e = s;
        while (e < val.size() && val[e] != q) {
            if (val[e] == '\\' && e + 1 < val.size()) ++e;
            ++e;
        }
        return unescape_css_string(val.substr(s, e - s));
    }
    size_t e = val.find(')', s);
    if (e == std::string_view::npos) return {};
    return unescape_css_string(trim_view(val.substr(s, e - s)));
}

std::vector<Length> parse_grid_tracks(std::string_view raw, float font_px, float root_px, float vw, float vh) {
    std::vector<Length> tracks;
    size_t i = 0, n = raw.size();
    while (i < n) {
        while (i < n && is_ascii_space(raw[i])) ++i;
        if (i >= n) break;
        if (ascii_istarts_with(raw.substr(i), "repeat(")) {
            size_t open = i + 7;
            int d = 1;
            size_t close = open;
            while (close < n && d > 0) {
                if (raw[close] == '(') ++d;
                else if (raw[close] == ')') --d;
                ++close;
            }
            std::string_view inner = raw.substr(open, close - open - 1);
            size_t comma = inner.find(',');
            if (comma != std::string_view::npos) {
                std::string_view cnt_s = trim_view(inner.substr(0, comma));
                std::string_view body = trim_view(inner.substr(comma + 1));
                int count = 0;
                if (ascii_ieq(cnt_s, "auto-fit") || ascii_ieq(cnt_s, "auto-fill")) {
                    // Estimate responsive column count from minmax(min, ...) or fixed track width
                    float min_w = 240.0f;
                    if (ascii_istarts_with(body, "minmax(")) {
                        size_t c2 = body.find(',');
                        if (c2 != std::string_view::npos)
                            min_w = std::max(80.0f, parse_px_val(body.substr(7, c2 - 7), font_px, root_px, vw, vh, 240.0f));
                    }
                    count = std::clamp(static_cast<int>(vw / min_w), 1, 12);
                } else {
                    parse_int(cnt_s, count);
                }
                if (count > 0 && count <= 64) {
                    auto sub = parse_grid_tracks(body, font_px, root_px, vw, vh);
                    for (int k = 0; k < count; ++k)
                        for (auto t : sub) tracks.push_back(t);
                }
            }
            i = close;
            continue;
        }
        size_t start = i;
        int paren = 0;
        while (i < n && (!is_ascii_space(raw[i]) || paren > 0)) {
            if (raw[i] == '(') ++paren;
            else if (raw[i] == ')' && paren > 0) --paren;
            ++i;
        }
        std::string_view tok = raw.substr(start, i - start);
        if (tok == "[" || (!tok.empty() && tok[0] == '[')) continue; // skip named grid lines [main-start]
        if (ascii_istarts_with(tok, "minmax(") && tok.back() == ')') {
            size_t comma = tok.find(',');
            if (comma != std::string_view::npos)
                tok = trim_view(tok.substr(comma + 1, tok.size() - comma - 2));
        }
        Length l;
        if (parse_length(tok, l, font_px, root_px, vw, vh)) tracks.push_back(l);
    }
    return tracks;
}

void parse_grid_line(std::string_view val, int& start, int& span) {
    start = 0; span = 1;
    size_t slash = val.find('/');
    auto parse_part = [](std::string_view s, int& num, bool& is_span) {
        s = trim_view(s);
        is_span = false;
        if (ascii_istarts_with(s, "span ")) {
            is_span = true;
            parse_int(s.substr(5), num);
        } else {
            parse_int(s, num);
        }
    };
    if (slash == std::string_view::npos) {
        int n = 0; bool sp = false;
        parse_part(val, n, sp);
        if (sp && n > 0) span = n;
        else if (n > 0) start = n;
    } else {
        int a = 0, b = 0; bool sa = false, sb = false;
        parse_part(val.substr(0, slash), a, sa);
        parse_part(val.substr(slash + 1), b, sb);
        if (sa && a > 0) span = a;
        else if (a > 0) {
            start = a;
            if (sb && b > 0) span = b;
            else if (b > a) span = b - a;
        }
    }
}

std::string resolve_vars(std::string_view val, const std::unordered_map<std::string, std::string>& props, int depth = 0) {
    if (depth > 8 || val.find("var(") == std::string_view::npos) return std::string(val);
    std::string out;
    size_t i = 0, n = val.size();
    while (i < n) {
        size_t pos = val.find("var(", i);
        if (pos == std::string_view::npos) {
            out.append(val.substr(i));
            break;
        }
        out.append(val.substr(i, pos - i));
        size_t p = pos + 4;
        int d = 1;
        while (p < n && d > 0) {
            if (val[p] == '(') ++d;
            else if (val[p] == ')') --d;
            ++p;
        }
        std::string_view inner = val.substr(pos + 4, (p > pos + 4 ? p - pos - 5 : 0));
        // Find top-level comma (respecting nested parens inside fallback)
        size_t comma = std::string_view::npos;
        int cd = 0;
        for (size_t k = 0; k < inner.size(); ++k) {
            if (inner[k] == '(') ++cd;
            else if (inner[k] == ')' && cd > 0) --cd;
            else if (inner[k] == ',' && cd == 0) { comma = k; break; }
        }
        std::string name = trim(comma == std::string_view::npos ? inner : inner.substr(0, comma));
        std::string_view fallback = (comma == std::string_view::npos) ? std::string_view{} : trim_view(inner.substr(comma + 1));
        auto it = props.find(name);
        if (it != props.end() && !trim_view(it->second).empty()) out += resolve_vars(it->second, props, depth + 1);
        else out += resolve_vars(fallback, props, depth + 1);
        i = p;
    }
    return out;
}

void apply_decl(ComputedStyle& st, const ComputedStyle* parent, const std::string& prop, std::string_view raw_val,
                float parent_font, float root_font, float vw, float vh) {
    if (prop.size() >= 2 && prop[0] == '-' && prop[1] == '-') {
        st.custom_props[prop] = std::string(raw_val);
        return;
    }

    std::string resolved = resolve_vars(raw_val, st.custom_props);
    std::string_view val = trim_view(resolved);
    if (val.empty()) return;

    const float fp = st.font_size;

    if (prop == "display") {
        if (ascii_ieq(val, "inherit")) { if (parent) st.display = parent->display; }
        else if (ascii_ieq(val, "none")) st.display = Display::None;
        else if (ascii_ieq(val, "contents")) st.display = Display::Contents;
        else if (ascii_ieq(val, "block") || ascii_ieq(val, "flow-root")) st.display = Display::Block;
        else if (ascii_ieq(val, "inline") || ascii_ieq(val, "initial")) st.display = Display::Inline;
        else if (ascii_ieq(val, "inline-block")) st.display = Display::InlineBlock;
        else if (ascii_ieq(val, "flex")) st.display = Display::Flex;
        else if (ascii_ieq(val, "inline-flex")) st.display = Display::InlineFlex;
        else if (ascii_ieq(val, "grid")) st.display = Display::Grid;
        else if (ascii_ieq(val, "inline-grid")) st.display = Display::InlineGrid;
        else if (ascii_ieq(val, "table")) st.display = Display::Table;
        else if (ascii_ieq(val, "table-row")) st.display = Display::TableRow;
        else if (ascii_ieq(val, "table-cell")) st.display = Display::TableCell;
        else if (ascii_ieq(val, "list-item")) st.display = Display::ListItem;
    } else if (prop == "position") {
        if (ascii_ieq(val, "static")) st.position = Position::Static;
        else if (ascii_ieq(val, "relative")) st.position = Position::Relative;
        else if (ascii_ieq(val, "absolute")) st.position = Position::Absolute;
        else if (ascii_ieq(val, "fixed")) st.position = Position::Fixed;
        else if (ascii_ieq(val, "sticky")) st.position = Position::Sticky;
    } else if (prop == "float") {
        if (ascii_ieq(val, "left") || ascii_ieq(val, "inline-start")) st.float_mode = FloatMode::Left;
        else if (ascii_ieq(val, "right") || ascii_ieq(val, "inline-end")) st.float_mode = FloatMode::Right;
        else st.float_mode = FloatMode::None;
    } else if (prop == "clear") {
        if (ascii_ieq(val, "left")) st.clear_mode = ClearMode::Left;
        else if (ascii_ieq(val, "right")) st.clear_mode = ClearMode::Right;
        else if (ascii_ieq(val, "both")) st.clear_mode = ClearMode::Both;
        else st.clear_mode = ClearMode::None;
    } else if (prop == "visibility") {
        st.visible = !ascii_ieq(val, "hidden") && !ascii_ieq(val, "collapse");
    } else if (prop == "pointer-events") {
        if (ascii_ieq(val, "none")) st.pointer_events_none = true;
        else if (ascii_ieq(val, "inherit") && parent) st.pointer_events_none = parent->pointer_events_none;
        else st.pointer_events_none = false;
    } else if (prop == "list-style" || prop == "list-style-type") {
        st.list_marker = ascii_lower(val).find("none") == std::string::npos;
    } else if (prop == "box-sizing") {
        if (ascii_ieq(val, "border-box")) st.box_sizing = BoxSizing::BorderBox;
        else if (ascii_ieq(val, "content-box") || ascii_ieq(val, "initial")) st.box_sizing = BoxSizing::ContentBox;
        else if (ascii_ieq(val, "inherit") && parent) st.box_sizing = parent->box_sizing;
    } else if (prop == "overflow" || prop == "overflow-x" || prop == "overflow-y") {
        auto parse_ov = [](std::string_view ov, Overflow& dst) {
            if (ascii_ieq(ov, "hidden") || ascii_ieq(ov, "clip")) dst = Overflow::Hidden;
            else if (ascii_ieq(ov, "scroll")) dst = Overflow::Scroll;
            else if (ascii_ieq(ov, "auto")) dst = Overflow::Auto;
            else if (ascii_ieq(ov, "visible")) dst = Overflow::Visible;
        };
        auto toks = split_css_tokens(val);
        if (!toks.empty()) {
            if (prop == "overflow-x") {
                parse_ov(toks[0], st.overflow_x);
            } else if (prop == "overflow-y") {
                parse_ov(toks[0], st.overflow_y);
            } else {
                parse_ov(toks[0], st.overflow_x);
                parse_ov(toks.size() >= 2 ? toks[1] : toks[0], st.overflow_y);
            }
            st.overflow = (st.overflow_x != Overflow::Visible) ? st.overflow_x : st.overflow_y;
        }
    } else if (prop == "object-fit") {
        if (ascii_ieq(val, "cover")) st.object_fit = ObjectFit::Cover;
        else if (ascii_ieq(val, "contain") || ascii_ieq(val, "scale-down")) st.object_fit = ObjectFit::Contain;
        else st.object_fit = ObjectFit::Fill;
    } else if (prop == "aspect-ratio") {
        if (ascii_ieq(val, "auto")) {
            st.aspect_ratio = 0.0f;
        } else {
            size_t sl = val.find('/');
            float a = 0.0f, b = 1.0f;
            if (sl != std::string_view::npos) {
                if (parse_float(trim_view(val.substr(0, sl)), a) &&
                    parse_float(trim_view(val.substr(sl + 1)), b) && a > 0.0f && b > 0.0f)
                    st.aspect_ratio = a / b;
            } else if (parse_float(val, a) && a > 0.0f) {
                st.aspect_ratio = a;
            }
        }
    } else if (prop == "clip") {
        std::string low = ascii_lower(val);
        if (low == "auto") st.visually_hidden = false;
        else if (low.find("rect(0") != std::string::npos || low.find("rect(1px") != std::string::npos)
            st.visually_hidden = true;
    } else if (prop == "clip-path") {
        std::string low = ascii_lower(val);
        if (low == "none") st.visually_hidden = false;
        else if (low.find("inset(50%)") != std::string::npos || low.find("inset(100%)") != std::string::npos ||
                 low.find("99.9%") != std::string::npos || low.find("99%") != std::string::npos)
            st.visually_hidden = true;
    } else if (prop == "filter") {
        std::string low = ascii_lower(val);
        if (low == "none") {
            st.filter_invert = false;
            st.filter_opacity = 1.0f;
            st.filter_brightness = 1.0f;
            st.filter_grayscale = 0.0f;
        } else {
            auto parse_fn_val = [&](const char* fn, float& out) -> bool {
                size_t pos = low.find(fn);
                if (pos == std::string::npos) return false;
                pos += std::string_view(fn).size();
                float v = 0.0f;
                if (!parse_float(std::string_view(low).substr(pos), v)) return false;
                size_t close = low.find(')', pos);
                bool pct = (close != std::string::npos && low.find('%', pos) < close);
                out = pct ? (v * 0.01f) : v;
                return true;
            };
            float fv = 0.0f;
            if (parse_fn_val("invert(", fv)) st.filter_invert = (fv >= 0.5f);
            if (parse_fn_val("opacity(", fv)) st.filter_opacity = std::clamp(fv, 0.0f, 1.0f);
            if (parse_fn_val("brightness(", fv)) st.filter_brightness = std::max(0.0f, fv);
            if (parse_fn_val("grayscale(", fv)) st.filter_grayscale = std::clamp(fv, 0.0f, 1.0f);
        }
    } else if (prop == "z-index") {
        if (ascii_ieq(val, "auto")) {
            st.z_index = 0;
            st.z_index_auto = true;
        } else if (parse_int(val, st.z_index)) {
            st.z_index_auto = false;
        }
    } else if (prop == "content") {
        std::string_view v = trim_view(val);
        if (ascii_ieq(v, "none") || ascii_ieq(v, "normal")) {
            st.has_content = false;
            st.content.clear();
        } else if (v.size() >= 2 && (v.front() == '"' || v.front() == '\'') && v.back() == v.front()) {
            st.has_content = true;
            st.content.clear();
            for (size_t i = 1; i + 1 < v.size(); ++i) {
                if (v[i] == '\\' && i + 2 < v.size()) {
                    ++i;
                    if (v[i] == 'a' || v[i] == 'A') st.content.push_back('\n');
                    else st.content.push_back(v[i]);
                } else {
                    st.content.push_back(v[i]);
                }
            }
        }
    } else if (prop == "width" || prop == "inline-size") {
        parse_length(val, st.width, fp, root_font, vw, vh);
    } else if (prop == "height" || prop == "block-size") {
        parse_length(val, st.height, fp, root_font, vw, vh);
    } else if (prop == "min-width" || prop == "min-inline-size") {
        parse_length(val, st.min_width, fp, root_font, vw, vh);
    } else if (prop == "max-width" || prop == "max-inline-size") {
        parse_length(val, st.max_width, fp, root_font, vw, vh);
    } else if (prop == "min-height" || prop == "min-block-size") {
        parse_length(val, st.min_height, fp, root_font, vw, vh);
    } else if (prop == "max-height" || prop == "max-block-size") {
        parse_length(val, st.max_height, fp, root_font, vw, vh);
    } else if (prop == "top" || prop == "inset-block-start") {
        parse_length(val, st.top, fp, root_font, vw, vh);
    } else if (prop == "right" || prop == "inset-inline-end") {
        parse_length(val, st.right, fp, root_font, vw, vh);
    } else if (prop == "bottom" || prop == "inset-block-end") {
        parse_length(val, st.bottom, fp, root_font, vw, vh);
    } else if (prop == "left" || prop == "inset-inline-start") {
        parse_length(val, st.left, fp, root_font, vw, vh);
    } else if (prop == "inset") {
        Edges e; parse_edges(val, e, fp, root_font, vw, vh);
        st.top = e.top; st.right = e.right; st.bottom = e.bottom; st.left = e.left;
    } else if (prop == "inset-inline") {
        auto t = split_css_tokens(val);
        if (!t.empty()) {
            parse_length(t[0], st.left, fp, root_font, vw, vh);
            if (t.size() >= 2) parse_length(t[1], st.right, fp, root_font, vw, vh);
            else st.right = st.left;
        }
    } else if (prop == "inset-block") {
        auto t = split_css_tokens(val);
        if (!t.empty()) {
            parse_length(t[0], st.top, fp, root_font, vw, vh);
            if (t.size() >= 2) parse_length(t[1], st.bottom, fp, root_font, vw, vh);
            else st.bottom = st.top;
        }
    } else if (prop == "margin") {
        parse_edges(val, st.margin, fp, root_font, vw, vh);
    } else if (prop == "margin-top" || prop == "margin-block-start") {
        parse_length(val, st.margin.top, fp, root_font, vw, vh);
    } else if (prop == "margin-right" || prop == "margin-inline-end") {
        parse_length(val, st.margin.right, fp, root_font, vw, vh);
    } else if (prop == "margin-bottom" || prop == "margin-block-end") {
        parse_length(val, st.margin.bottom, fp, root_font, vw, vh);
    } else if (prop == "margin-left" || prop == "margin-inline-start") {
        parse_length(val, st.margin.left, fp, root_font, vw, vh);
    } else if (prop == "margin-inline") {
        auto t = split_css_tokens(val);
        if (!t.empty()) {
            parse_length(t[0], st.margin.left, fp, root_font, vw, vh);
            if (t.size() >= 2) parse_length(t[1], st.margin.right, fp, root_font, vw, vh);
            else st.margin.right = st.margin.left;
        }
    } else if (prop == "margin-block") {
        auto t = split_css_tokens(val);
        if (!t.empty()) {
            parse_length(t[0], st.margin.top, fp, root_font, vw, vh);
            if (t.size() >= 2) parse_length(t[1], st.margin.bottom, fp, root_font, vw, vh);
            else st.margin.bottom = st.margin.top;
        }
    } else if (prop == "padding") {
        parse_edges(val, st.padding, fp, root_font, vw, vh);
    } else if (prop == "padding-top" || prop == "padding-block-start") {
        parse_length(val, st.padding.top, fp, root_font, vw, vh);
    } else if (prop == "padding-right" || prop == "padding-inline-end") {
        parse_length(val, st.padding.right, fp, root_font, vw, vh);
    } else if (prop == "padding-bottom" || prop == "padding-block-end") {
        parse_length(val, st.padding.bottom, fp, root_font, vw, vh);
    } else if (prop == "padding-left" || prop == "padding-inline-start") {
        parse_length(val, st.padding.left, fp, root_font, vw, vh);
    } else if (prop == "padding-inline") {
        auto t = split_css_tokens(val);
        if (!t.empty()) {
            parse_length(t[0], st.padding.left, fp, root_font, vw, vh);
            if (t.size() >= 2) parse_length(t[1], st.padding.right, fp, root_font, vw, vh);
            else st.padding.right = st.padding.left;
        }
    } else if (prop == "padding-block") {
        auto t = split_css_tokens(val);
        if (!t.empty()) {
            parse_length(t[0], st.padding.top, fp, root_font, vw, vh);
            if (t.size() >= 2) parse_length(t[1], st.padding.bottom, fp, root_font, vw, vh);
            else st.padding.bottom = st.padding.top;
        }
    } else if (prop == "border") {
        float w = 0; Color c = st.color;
        parse_border_side(val, w, c, fp, root_font, vw, vh, st.color, &st.border_style);
        st.border_top = st.border_right = st.border_bottom = st.border_left = w;
        st.border_top_color = st.border_right_color = st.border_bottom_color = st.border_left_color = c;
    } else if (prop == "border-top" || prop == "border-block-start") {
        parse_border_side(val, st.border_top, st.border_top_color, fp, root_font, vw, vh, st.color, &st.border_style);
    } else if (prop == "border-right" || prop == "border-inline-end") {
        parse_border_side(val, st.border_right, st.border_right_color, fp, root_font, vw, vh, st.color, &st.border_style);
    } else if (prop == "border-bottom" || prop == "border-block-end") {
        parse_border_side(val, st.border_bottom, st.border_bottom_color, fp, root_font, vw, vh, st.color, &st.border_style);
    } else if (prop == "border-left" || prop == "border-inline-start") {
        parse_border_side(val, st.border_left, st.border_left_color, fp, root_font, vw, vh, st.color, &st.border_style);
    } else if (prop == "border-block") {
        parse_border_side(val, st.border_top, st.border_top_color, fp, root_font, vw, vh, st.color, &st.border_style);
        st.border_bottom = st.border_top; st.border_bottom_color = st.border_top_color;
    } else if (prop == "border-inline") {
        parse_border_side(val, st.border_left, st.border_left_color, fp, root_font, vw, vh, st.color, &st.border_style);
        st.border_right = st.border_left; st.border_right_color = st.border_left_color;
    } else if (prop == "border-style" || prop == "border-top-style" || prop == "border-right-style" ||
               prop == "border-bottom-style" || prop == "border-left-style") {
        auto toks = split_css_tokens(val);
        std::string_view s = toks.empty() ? val : toks[0];
        if (ascii_ieq(s, "none") || ascii_ieq(s, "hidden")) {
            st.border_style = BorderStyle::None;
            if (prop == "border-style") st.border_top = st.border_right = st.border_bottom = st.border_left = 0.0f;
            else if (prop == "border-top-style") st.border_top = 0.0f;
            else if (prop == "border-right-style") st.border_right = 0.0f;
            else if (prop == "border-bottom-style") st.border_bottom = 0.0f;
            else if (prop == "border-left-style") st.border_left = 0.0f;
        } else if (ascii_ieq(s, "dashed")) {
            st.border_style = BorderStyle::Dashed;
        } else if (ascii_ieq(s, "dotted")) {
            st.border_style = BorderStyle::Dotted;
        } else {
            st.border_style = BorderStyle::Solid;
        }
    } else if (prop == "border-color") {
        Color c;
        if (parse_color_or_current(val, st.color, c))
            st.border_top_color = st.border_right_color = st.border_bottom_color = st.border_left_color = c;
    } else if (prop == "border-top-color") {
        Color c; if (parse_color_or_current(val, st.color, c)) st.border_top_color = c;
    } else if (prop == "border-right-color") {
        Color c; if (parse_color_or_current(val, st.color, c)) st.border_right_color = c;
    } else if (prop == "border-bottom-color") {
        Color c; if (parse_color_or_current(val, st.color, c)) st.border_bottom_color = c;
    } else if (prop == "border-left-color") {
        Color c; if (parse_color_or_current(val, st.color, c)) st.border_left_color = c;
    } else if (prop == "border-width") {
        float w = parse_px_val(val, fp, root_font, vw, vh, 1.0f);
        st.border_top = st.border_right = st.border_bottom = st.border_left = w;
    } else if (prop == "border-top-width") {
        st.border_top = parse_px_val(val, fp, root_font, vw, vh, 0.0f);
        if (st.border_top > 0 && st.border_top_color.transparent()) st.border_top_color = st.color;
    } else if (prop == "border-right-width") {
        st.border_right = parse_px_val(val, fp, root_font, vw, vh, 0.0f);
        if (st.border_right > 0 && st.border_right_color.transparent()) st.border_right_color = st.color;
    } else if (prop == "border-bottom-width") {
        st.border_bottom = parse_px_val(val, fp, root_font, vw, vh, 0.0f);
        if (st.border_bottom > 0 && st.border_bottom_color.transparent()) st.border_bottom_color = st.color;
    } else if (prop == "border-left-width") {
        st.border_left = parse_px_val(val, fp, root_font, vw, vh, 0.0f);
        if (st.border_left > 0 && st.border_left_color.transparent()) st.border_left_color = st.color;
    } else if (prop == "border-radius" || prop == "border-top-left-radius" ||
               prop == "border-top-right-radius" || prop == "border-bottom-left-radius" ||
               prop == "border-bottom-right-radius") {
        auto t = split_css_tokens(val);
        if (!t.empty()) {
            if (t[0].back() == '%') {
                float pct = 0;
                if (parse_float(t[0], pct)) { st.border_radius = pct; st.border_radius_pct = true; }
            } else {
                float r = parse_px_val(t[0], fp, root_font, vw, vh, 0.0f);
                if (prop == "border-radius" || r > st.border_radius) {
                    st.border_radius = r;
                    st.border_radius_pct = false;
                }
            }
        }
    } else if (prop == "border-spacing") {
        auto t = split_css_tokens(val);
        if (!t.empty()) st.border_spacing = parse_px_val(t[0], fp, root_font, vw, vh, 0.0f);
    } else if (prop == "transform") {
        if (ascii_ieq(val, "none")) {
            st.translate_x = Length::px(0);
            st.translate_y = Length::px(0);
            st.scale_x = st.scale_y = 1.0f;
            st.rotate_deg = 0.0f;
        } else {
            for (auto tok : split_css_tokens(val)) {
                if (ascii_istarts_with(tok, "translateX(") && tok.back() == ')') {
                    parse_length(tok.substr(11, tok.size() - 12), st.translate_x, fp, root_font, vw, vh);
                } else if (ascii_istarts_with(tok, "translateY(") && tok.back() == ')') {
                    parse_length(tok.substr(11, tok.size() - 12), st.translate_y, fp, root_font, vw, vh);
                } else if (ascii_istarts_with(tok, "translate(") && tok.back() == ')') {
                    std::string_view inner = tok.substr(10, tok.size() - 11);
                    size_t comma = inner.find(',');
                    if (comma == std::string_view::npos) {
                        parse_length(inner, st.translate_x, fp, root_font, vw, vh);
                    } else {
                        parse_length(inner.substr(0, comma), st.translate_x, fp, root_font, vw, vh);
                        parse_length(inner.substr(comma + 1), st.translate_y, fp, root_font, vw, vh);
                    }
                } else if (ascii_istarts_with(tok, "scaleX(") && tok.back() == ')') {
                    float s = 1.0f;
                    if (parse_float(tok.substr(7, tok.size() - 8), s)) st.scale_x = s;
                } else if (ascii_istarts_with(tok, "scaleY(") && tok.back() == ')') {
                    float s = 1.0f;
                    if (parse_float(tok.substr(7, tok.size() - 8), s)) st.scale_y = s;
                } else if (ascii_istarts_with(tok, "scale(") && tok.back() == ')') {
                    std::string_view inner = tok.substr(6, tok.size() - 7);
                    size_t comma = inner.find(',');
                    float sx = 1.0f, sy = 1.0f;
                    if (comma == std::string_view::npos) {
                        if (parse_float(inner, sx)) st.scale_x = st.scale_y = sx;
                    } else {
                        if (parse_float(inner.substr(0, comma), sx)) st.scale_x = sx;
                        if (parse_float(inner.substr(comma + 1), sy)) st.scale_y = sy;
                    }
                } else if (ascii_istarts_with(tok, "rotate(") && tok.back() == ')') {
                    std::string_view inner = trim_view(tok.substr(7, tok.size() - 8));
                    float deg = 0.0f;
                    if (parse_float(inner, deg)) {
                        if (inner.find("rad") != std::string_view::npos) deg *= 57.2957795f;
                        else if (inner.find("turn") != std::string_view::npos) deg *= 360.0f;
                        st.rotate_deg = deg;
                    }
                }
            }
        }
    } else if (prop == "background-image") {
        auto try_parse_grad = [&](std::string_view s, CssGradient& out) -> bool {
            std::string low = ascii_lower(s);
            size_t lp = low.find("linear-gradient(");
            size_t rp = low.find("radial-gradient(");
            bool is_rad = (rp != std::string::npos && (lp == std::string::npos || rp < lp));
            size_t start = is_rad ? rp : lp;
            if (start == std::string::npos) return false;
            size_t open = start + 15;
            int d = 0; size_t end = open;
            for (; end < s.size(); ++end) {
                if (s[end] == '(') ++d;
                else if (s[end] == ')') { if (--d == 0) break; }
            }
            if (end >= s.size() || end <= open + 1) return false;
            std::string_view body = s.substr(open + 1, end - open - 1);
            // Split top-level comma args
            std::vector<std::string_view> args;
            size_t a0 = 0; int pd = 0;
            for (size_t i = 0; i <= body.size(); ++i) {
                if (i < body.size()) {
                    if (body[i] == '(') ++pd;
                    else if (body[i] == ')') --pd;
                }
                if (i == body.size() || (body[i] == ',' && pd == 0)) {
                    args.push_back(trim_view(body.substr(a0, i - a0)));
                    a0 = i + 1;
                }
            }
            if (args.size() < 2) return false;
            CssGradient g;
            g.type = is_rad ? CssGradient::Type::Radial : CssGradient::Type::Linear;
            size_t stop_start = 0;
            if (!is_rad) {
                std::string a0l = ascii_lower(args[0]);
                if (a0l == "to right") { g.angle_deg = 90.0f; stop_start = 1; }
                else if (a0l == "to left") { g.angle_deg = 270.0f; stop_start = 1; }
                else if (a0l == "to top") { g.angle_deg = 0.0f; stop_start = 1; }
                else if (a0l == "to bottom") { g.angle_deg = 180.0f; stop_start = 1; }
                else if (a0l == "to bottom right") { g.angle_deg = 135.0f; stop_start = 1; }
                else if (a0l == "to top right") { g.angle_deg = 45.0f; stop_start = 1; }
                else if (a0l.find("deg") != std::string::npos) {
                    float deg = 180.0f;
                    if (parse_float(a0l, deg)) { g.angle_deg = deg; stop_start = 1; }
                }
            } else {
                std::string a0l = ascii_lower(args[0]);
                Color dummy;
                if (!parse_color_or_current(args[0], st.color, dummy) &&
                    (a0l.find("circle") != std::string::npos || a0l.find("ellipse") != std::string::npos || a0l.find("at ") != std::string::npos))
                    stop_start = 1;
            }
            size_t nstops = (args.size() > stop_start) ? (args.size() - stop_start) : 0;
            if (nstops < 2) return false;
            for (size_t i = stop_start; i < args.size(); ++i) {
                auto stoks = split_css_tokens(args[i]);
                if (stoks.empty()) continue;
                Color sc;
                if (!parse_color_or_current(stoks[0], st.color, sc)) continue;
                float pos = static_cast<float>(i - stop_start) / static_cast<float>(nstops - 1);
                if (stoks.size() >= 2 && stoks[1].back() == '%') {
                    float pct = 0.0f;
                    if (parse_float(stoks[1].substr(0, stoks[1].size() - 1), pct))
                        pos = std::clamp(pct * 0.01f, 0.0f, 1.0f);
                }
                g.stops.emplace_back(pos, sc);
            }
            if (g.stops.size() < 2) return false;
            out = std::move(g);
            return true;
        };
        if (ascii_ieq(val, "none")) {
            st.background_image.clear();
            st.bg_gradient = CssGradient{};
        } else if (try_parse_grad(val, st.bg_gradient)) {
            st.background_image.clear();
        } else {
            std::string u = extract_css_url(val);
            if (!u.empty()) { st.background_image = std::move(u); st.bg_gradient = CssGradient{}; }
        }
    } else if (prop == "background-repeat") {
        if (ascii_ieq(val, "no-repeat")) st.bg_repeat = BgRepeat::NoRepeat;
        else if (ascii_ieq(val, "repeat-x")) st.bg_repeat = BgRepeat::RepeatX;
        else if (ascii_ieq(val, "repeat-y")) st.bg_repeat = BgRepeat::RepeatY;
        else st.bg_repeat = BgRepeat::Repeat;
    } else if (prop == "background-size") {
        auto toks = split_css_tokens(val);
        if (!toks.empty()) {
            if (ascii_ieq(toks[0], "cover")) st.bg_size = BgSize::Cover;
            else if (ascii_ieq(toks[0], "contain")) st.bg_size = BgSize::Contain;
            else if (ascii_ieq(toks[0], "auto") && (toks.size() == 1 || ascii_ieq(toks[1], "auto"))) {
                st.bg_size = BgSize::Auto;
            } else {
                st.bg_size = BgSize::Explicit;
                st.bg_size_w = Length::auto_len();
                st.bg_size_h = Length::auto_len();
                parse_length(toks[0], st.bg_size_w, fp, root_font, vw, vh);
                if (toks.size() >= 2) parse_length(toks[1], st.bg_size_h, fp, root_font, vw, vh);
            }
        }
    } else if (prop == "background-position" || prop == "background-position-x" || prop == "background-position-y") {
        auto parse_pos_tok = [&](std::string_view t, bool is_y, Length& dst) -> bool {
            if (ascii_ieq(t, "center")) { dst = Length::pct(50.0f); return true; }
            if (!is_y && ascii_ieq(t, "left")) { dst = Length::pct(0.0f); return true; }
            if (!is_y && ascii_ieq(t, "right")) { dst = Length::pct(100.0f); return true; }
            if (is_y && ascii_ieq(t, "top")) { dst = Length::pct(0.0f); return true; }
            if (is_y && ascii_ieq(t, "bottom")) { dst = Length::pct(100.0f); return true; }
            return parse_length(t, dst, fp, root_font, vw, vh);
        };
        auto toks = split_css_tokens(val);
        if (prop == "background-position-x" && !toks.empty()) {
            parse_pos_tok(toks[0], false, st.bg_pos_x);
        } else if (prop == "background-position-y" && !toks.empty()) {
            parse_pos_tok(toks[0], true, st.bg_pos_y);
        } else if (!toks.empty()) {
            if (toks.size() == 1) {
                if (ascii_ieq(toks[0], "top") || ascii_ieq(toks[0], "bottom")) {
                    st.bg_pos_x = Length::pct(50.0f);
                    parse_pos_tok(toks[0], true, st.bg_pos_y);
                } else {
                    parse_pos_tok(toks[0], false, st.bg_pos_x);
                    st.bg_pos_y = Length::pct(50.0f);
                }
            } else {
                parse_pos_tok(toks[0], false, st.bg_pos_x);
                parse_pos_tok(toks[1], true, st.bg_pos_y);
            }
        }
    } else if (prop == "background") {
        st.background = Color::clear();
        st.background_image.clear();
        st.bg_gradient = CssGradient{};
        st.bg_size = BgSize::Auto;
        st.bg_size_w = Length::auto_len();
        st.bg_size_h = Length::auto_len();
        st.bg_repeat = BgRepeat::Repeat;
        st.bg_pos_x = Length::pct(0.0f);
        st.bg_pos_y = Length::pct(0.0f);
        Color c;
        if (parse_color_or_current(val, st.color, c)) {
            st.background = c;
        } else {
            if (ascii_lower(val).find("gradient(") != std::string::npos) {
                apply_decl(st, parent, "background-image", val, parent_font, root_font, vw, vh);
            }
            std::string u = extract_css_url(val);
            if (!u.empty()) st.background_image = std::move(u);
            int pos_idx = 0;
            bool next_is_size = false;
            for (auto t : split_css_tokens(val)) {
                if (t == "/") { next_is_size = true; continue; }
                size_t sl = (t.find("url(") == std::string_view::npos && t.find("URL(") == std::string_view::npos)
                    ? t.find('/') : std::string_view::npos;
                std::string_view ppart = (sl != std::string_view::npos) ? t.substr(0, sl) : t;
                std::string_view spart = (sl != std::string_view::npos) ? t.substr(sl + 1) : std::string_view{};

                if (next_is_size) {
                    next_is_size = false;
                    if (ascii_ieq(ppart, "cover")) st.bg_size = BgSize::Cover;
                    else if (ascii_ieq(ppart, "contain")) st.bg_size = BgSize::Contain;
                    else if (parse_length(ppart, st.bg_size_w, fp, root_font, vw, vh)) st.bg_size = BgSize::Explicit;
                    continue;
                }
                if (ascii_ieq(ppart, "no-repeat")) { st.bg_repeat = BgRepeat::NoRepeat; continue; }
                if (ascii_ieq(ppart, "repeat-x")) { st.bg_repeat = BgRepeat::RepeatX; continue; }
                if (ascii_ieq(ppart, "repeat-y")) { st.bg_repeat = BgRepeat::RepeatY; continue; }
                if (ascii_ieq(ppart, "repeat")) { st.bg_repeat = BgRepeat::Repeat; continue; }
                if (st.background.transparent() && parse_color_or_current(ppart, st.color, c)) { st.background = c; }
                else if (ppart.find("url(") == std::string_view::npos && ppart.find("URL(") == std::string_view::npos &&
                         ppart.find("gradient(") == std::string_view::npos) {
                    Length pl;
                    bool ok = false;
                    if (ascii_ieq(ppart, "center")) { pl = Length::pct(50.0f); ok = true; }
                    else if (ascii_ieq(ppart, "left") || ascii_ieq(ppart, "top")) { pl = Length::pct(0.0f); ok = true; }
                    else if (ascii_ieq(ppart, "right") || ascii_ieq(ppart, "bottom")) { pl = Length::pct(100.0f); ok = true; }
                    else ok = parse_length(ppart, pl, fp, root_font, vw, vh);
                    if (ok) {
                        if (pos_idx == 0) { st.bg_pos_x = pl; st.bg_pos_y = Length::pct(50.0f); ++pos_idx; }
                        else if (pos_idx == 1) { st.bg_pos_y = pl; ++pos_idx; }
                    }
                }
                if (!spart.empty()) {
                    if (ascii_ieq(spart, "cover")) st.bg_size = BgSize::Cover;
                    else if (ascii_ieq(spart, "contain")) st.bg_size = BgSize::Contain;
                    else if (parse_length(spart, st.bg_size_w, fp, root_font, vw, vh)) st.bg_size = BgSize::Explicit;
                }
            }
        }
    } else if (prop == "background-color") {
        Color c;
        if (parse_color_or_current(val, st.color, c)) st.background = c;
    } else if (prop == "color") {
        Color c;
        if (parse_css_color(val, c)) st.color = c;
    } else if (prop == "fill") {
        Color c;
        if (ascii_ieq(val, "currentColor")) st.svg_fill = Color::clear();
        else if (parse_css_color(val, c)) st.svg_fill = c;
    } else if (prop == "animation-name") {
        st.animation_name = ascii_ieq(val, "none") ? std::string{} : std::string(trim_view(val));
    } else if (prop == "animation-duration" || prop == "animation-delay" || prop == "transition-duration") {
        float t = 0.0f;
        std::string low = ascii_lower(trim_view(val));
        if (parse_float(low, t)) {
            if (low.find("ms") != std::string::npos) t *= 0.001f;
            if (prop == "animation-duration") st.animation_duration = std::max(0.0f, t);
            else if (prop == "animation-delay") st.animation_delay = t;
            else st.transition_duration = std::max(0.0f, t);
        }
    } else if (prop == "animation-iteration-count") {
        if (ascii_ieq(val, "infinite")) st.animation_infinite = true;
        else {
            float c = 1.0f;
            if (parse_float(val, c)) { st.animation_iterations = std::max(0.0f, c); st.animation_infinite = false; }
        }
    } else if (prop == "animation-direction") {
        std::string low = ascii_lower(val);
        st.animation_alternate = (low.find("alternate") != std::string::npos);
    } else if (prop == "animation") {
        if (ascii_ieq(val, "none")) {
            st.animation_name.clear();
            st.animation_duration = 0.0f;
        } else {
            int time_seen = 0;
            for (auto tok : split_css_tokens(val)) {
                std::string low = ascii_lower(tok);
                if (low == "infinite") { st.animation_infinite = true; continue; }
                if (low == "alternate" || low == "alternate-reverse") { st.animation_alternate = true; continue; }
                if (low == "linear" || low == "ease" || low == "ease-in" || low == "ease-out" ||
                    low == "ease-in-out" || low == "normal" || low == "reverse" || low == "forwards" ||
                    low == "backwards" || low == "both" || low == "running" || low == "paused" ||
                    ascii_istarts_with(low, "cubic-bezier(") || ascii_istarts_with(low, "steps("))
                    continue;
                float num = 0.0f;
                if ((low.size() >= 2 && low.back() == 's') && parse_float(low, num)) {
                    float secs = (low.size() >= 3 && low[low.size() - 2] == 'm') ? (num * 0.001f) : num;
                    if (time_seen == 0) st.animation_duration = std::max(0.0f, secs);
                    else st.animation_delay = secs;
                    ++time_seen;
                } else if (parse_float(low, num) && low[0] >= '0' && low[0] <= '9') {
                    st.animation_iterations = std::max(0.0f, num);
                    st.animation_infinite = false;
                } else if (st.animation_name.empty()) {
                    st.animation_name = std::string(tok);
                }
            }
        }
    } else if (prop == "transition-property") {
        st.transition_property = ascii_lower(trim_view(val));
    } else if (prop == "transition") {
        if (ascii_ieq(val, "none")) {
            st.transition_duration = 0.0f;
            st.transition_property.clear();
        } else {
            for (auto tok : split_css_tokens(val)) {
                std::string low = ascii_lower(tok);
                float num = 0.0f;
                if ((low.size() >= 2 && low.back() == 's') && parse_float(low, num)) {
                    if (st.transition_duration == 0.0f) {
                        st.transition_duration = std::max(0.0f, (low.size() >= 3 && low[low.size() - 2] == 'm') ? (num * 0.001f) : num);
                    }
                } else if (st.transition_property.empty() && low != "ease" && low != "linear" &&
                           low != "ease-in" && low != "ease-out" && low != "ease-in-out") {
                    st.transition_property = low;
                }
            }
        }
    } else if (prop == "opacity") {
        float o = 1.0f;
        if (parse_float(val, o)) st.opacity = std::clamp(o, 0.0f, 1.0f);
    } else if (prop == "box-shadow") {
        if (ascii_ieq(val, "none")) {
            st.shadow.present = false;
        } else {
            BoxShadow bs;
            float nums[4]{};
            int ncnt = 0;
            for (auto tok : split_css_tokens(val)) {
                if (ascii_ieq(tok, "inset")) continue;
                Color c;
                Length l;
                if (parse_color_or_current(tok, st.color, c)) bs.color = c;
                else if (ncnt < 4 && parse_length(tok, l, fp, root_font, vw, vh) && !l.is_auto())
                    nums[ncnt++] = l.resolve(0.0f, fp, root_font, vw, vh);
            }
            if (ncnt >= 2) {
                bs.offset_x = nums[0]; bs.offset_y = nums[1];
                bs.blur = (ncnt >= 3) ? nums[2] : 0.0f;
                bs.spread = (ncnt >= 4) ? nums[3] : 0.0f;
                if (bs.color.transparent()) bs.color = Color::rgba(0, 0, 0, 48);
                bs.present = true;
                st.shadow = bs;
            }
        }
    } else if (prop == "font") {
        for (auto t : split_css_tokens(val)) {
            if (ascii_ieq(t, "bold")) st.font_weight = 700;
            else if (ascii_ieq(t, "italic")) st.font_italic = true;
            else {
                size_t sl = t.find('/');
                std::string_view sz_part = (sl == std::string_view::npos) ? t : t.substr(0, sl);
                Length l;
                if (parse_length(sz_part, l, parent_font, root_font, vw, vh) && !l.is_auto()) {
                    float px = l.resolve(parent_font, parent_font, root_font, vw, vh);
                    if (px >= 6.0f && px <= 128.0f) st.font_size = px;
                }
            }
        }
    } else if (prop == "font-size") {
        if (ascii_ieq(val, "x-small")) st.font_size = 11.0f;
        else if (ascii_ieq(val, "small")) st.font_size = 13.0f;
        else if (ascii_ieq(val, "medium")) st.font_size = 16.0f;
        else if (ascii_ieq(val, "large")) st.font_size = 18.0f;
        else if (ascii_ieq(val, "x-large")) st.font_size = 24.0f;
        else if (ascii_ieq(val, "xx-large")) st.font_size = 32.0f;
        else {
            Length l;
            if (parse_length(val, l, parent_font, root_font, vw, vh) && !l.is_auto()) {
                float px = l.resolve(parent_font, parent_font, root_font, vw, vh);
                if (px >= 1.0f && px <= 200.0f) st.font_size = px;
            }
        }
    } else if (prop == "font-weight") {
        if (ascii_ieq(val, "bold") || ascii_ieq(val, "bolder")) st.font_weight = 700;
        else if (ascii_ieq(val, "normal") || ascii_ieq(val, "lighter")) st.font_weight = 400;
        else { int w = 400; if (parse_int(val, w)) st.font_weight = w; }
    } else if (prop == "font-style") {
        st.font_italic = ascii_ieq(val, "italic") || ascii_ieq(val, "oblique");
    } else if (prop == "font-family") {
        std::string low = ascii_lower(val);
        if (low.find("mono") != std::string::npos || low.find("courier") != std::string::npos || low.find("consolas") != std::string::npos)
            st.font_family = FontFamily::Mono;
        else if (low.find("sans") != std::string::npos || low.find("arial") != std::string::npos || low.find("helvetica") != std::string::npos || low.find("system-ui") != std::string::npos || low.find("segoe") != std::string::npos)
            st.font_family = FontFamily::Sans;
        else if (low.find("serif") != std::string::npos || low.find("georgia") != std::string::npos || low.find("times") != std::string::npos)
            st.font_family = FontFamily::Serif;
    } else if (prop == "line-height") {
        if (ascii_ieq(val, "normal")) {
            st.line_height = 1.35f;
        } else {
            Length l;
            if (parse_length(val, l, fp, root_font, vw, vh) && !l.is_auto()) {
                if (l.unit == Length::Unit::Px && val.find("px") == std::string_view::npos && val.find("pt") == std::string_view::npos) {
                    if (l.value > 0.1f && l.value < 10.0f) st.line_height = l.value;
                } else {
                    float px = l.resolve(fp, fp, root_font, vw, vh);
                    if (px > 1.0f) st.line_height = std::clamp(px / std::max(1.0f, fp), 0.8f, 6.0f);
                }
            }
        }
    } else if (prop == "text-align") {
        st.text_align_set = true;
        if (ascii_ieq(val, "center")) st.text_align = TextAlign::Center;
        else if (ascii_ieq(val, "right")) st.text_align = TextAlign::Right;
        else if (ascii_ieq(val, "left")) st.text_align = TextAlign::Left;
        else if (ascii_ieq(val, "end")) st.text_align = (st.direction == Direction::Rtl) ? TextAlign::Left : TextAlign::Right;
        else if (ascii_ieq(val, "start")) st.text_align = (st.direction == Direction::Rtl) ? TextAlign::Right : TextAlign::Left;
        else st.text_align = TextAlign::Left;
    } else if (prop == "direction") {
        if (ascii_ieq(val, "rtl")) {
            st.direction = Direction::Rtl;
            if (!st.text_align_set) st.text_align = TextAlign::Right;
        } else if (ascii_ieq(val, "ltr")) {
            st.direction = Direction::Ltr;
            if (!st.text_align_set) st.text_align = TextAlign::Left;
        }
    } else if (prop == "text-overflow") {
        st.text_ellipsis = (ascii_lower(val).find("ellipsis") != std::string::npos);
    } else if (prop == "-webkit-line-clamp" || prop == "line-clamp") {
        if (ascii_ieq(val, "none")) {
            st.line_clamp = 0;
        } else {
            int n = 0;
            if (parse_int(val, n) && n > 0) st.line_clamp = n;
        }
    } else if (prop == "letter-spacing") {
        if (ascii_ieq(val, "normal")) st.letter_spacing = 0.0f;
        else st.letter_spacing = parse_px_val(val, fp, root_font, vw, vh, 0.0f);
    } else if (prop == "word-break") {
        if (ascii_ieq(val, "break-all")) st.word_break = WordBreak::BreakAll;
        else if (ascii_ieq(val, "break-word")) st.word_break = WordBreak::BreakWord;
        else st.word_break = WordBreak::Normal;
    } else if (prop == "overflow-wrap" || prop == "word-wrap") {
        if (ascii_ieq(val, "break-word") || ascii_ieq(val, "anywhere")) st.word_break = WordBreak::BreakWord;
        else st.word_break = WordBreak::Normal;
    } else if (prop == "vertical-align") {
        if (ascii_ieq(val, "top") || ascii_ieq(val, "text-top")) st.vertical_align = VerticalAlign::Top;
        else if (ascii_ieq(val, "middle")) st.vertical_align = VerticalAlign::Middle;
        else if (ascii_ieq(val, "bottom") || ascii_ieq(val, "text-bottom")) st.vertical_align = VerticalAlign::Bottom;
        else if (ascii_ieq(val, "sub")) st.vertical_align = VerticalAlign::Sub;
        else if (ascii_ieq(val, "super")) st.vertical_align = VerticalAlign::Super;
        else st.vertical_align = VerticalAlign::Baseline;
    } else if (prop == "text-transform") {
        if (ascii_ieq(val, "uppercase")) st.text_transform = TextTransform::Uppercase;
        else if (ascii_ieq(val, "lowercase")) st.text_transform = TextTransform::Lowercase;
        else if (ascii_ieq(val, "capitalize")) st.text_transform = TextTransform::Capitalize;
        else st.text_transform = TextTransform::None;
    } else if (prop == "text-indent") {
        parse_length(val, st.text_indent, fp, root_font, vw, vh);
    } else if (prop == "text-decoration" || prop == "text-decoration-line") {
        std::string low = ascii_lower(val);
        st.underline = low.find("underline") != std::string::npos;
        st.line_through = low.find("line-through") != std::string::npos;
    } else if (prop == "white-space") {
        if (ascii_ieq(val, "nowrap")) st.white_space = WhiteSpace::NoWrap;
        else if (ascii_ieq(val, "pre")) st.white_space = WhiteSpace::Pre;
        else if (ascii_ieq(val, "pre-wrap")) st.white_space = WhiteSpace::PreWrap;
        else if (ascii_ieq(val, "pre-line")) st.white_space = WhiteSpace::PreLine;
        else st.white_space = WhiteSpace::Normal;
    } else if (prop == "flex-direction") {
        if (ascii_ieq(val, "column")) st.flex_dir = FlexDir::Column;
        else if (ascii_ieq(val, "row-reverse")) st.flex_dir = FlexDir::RowReverse;
        else if (ascii_ieq(val, "column-reverse")) st.flex_dir = FlexDir::ColumnReverse;
        else st.flex_dir = FlexDir::Row;
    } else if (prop == "flex-wrap") {
        st.flex_wrap = ascii_ieq(val, "wrap") ? FlexWrap::Wrap : FlexWrap::NoWrap;
    } else if (prop == "justify-content" || prop == "align-content" || prop == "place-content") {
        auto parse_jc = [](std::string_view t) {
            if (ascii_ieq(t, "center")) return JustifyContent::Center;
            if (ascii_ieq(t, "flex-end") || ascii_ieq(t, "end") || ascii_ieq(t, "right")) return JustifyContent::FlexEnd;
            if (ascii_ieq(t, "space-between")) return JustifyContent::SpaceBetween;
            if (ascii_ieq(t, "space-around")) return JustifyContent::SpaceAround;
            if (ascii_ieq(t, "space-evenly")) return JustifyContent::SpaceEvenly;
            return JustifyContent::FlexStart;
        };
        if (prop == "justify-content") st.justify_content = parse_jc(val);
        else if (prop == "align-content") st.align_content = parse_jc(val);
        else {
            auto toks = split_css_tokens(val);
            if (!toks.empty()) {
                st.align_content = parse_jc(toks[0]);
                st.justify_content = (toks.size() >= 2) ? parse_jc(toks[1]) : st.align_content;
            }
        }
    } else if (prop == "align-items") {
        if (ascii_ieq(val, "center")) st.align_items = AlignItems::Center;
        else if (ascii_ieq(val, "flex-start") || ascii_ieq(val, "start")) st.align_items = AlignItems::FlexStart;
        else if (ascii_ieq(val, "flex-end") || ascii_ieq(val, "end")) st.align_items = AlignItems::FlexEnd;
        else st.align_items = AlignItems::Stretch;
    } else if (prop == "justify-items") {
        if (ascii_ieq(val, "center")) st.justify_items = AlignItems::Center;
        else if (ascii_ieq(val, "flex-start") || ascii_ieq(val, "start") || ascii_ieq(val, "left")) st.justify_items = AlignItems::FlexStart;
        else if (ascii_ieq(val, "flex-end") || ascii_ieq(val, "end") || ascii_ieq(val, "right")) st.justify_items = AlignItems::FlexEnd;
        else st.justify_items = AlignItems::Stretch;
    } else if (prop == "place-items") {
        auto toks = split_css_tokens(val);
        auto parse_ai = [](std::string_view t) {
            if (ascii_ieq(t, "center")) return AlignItems::Center;
            if (ascii_ieq(t, "flex-start") || ascii_ieq(t, "start")) return AlignItems::FlexStart;
            if (ascii_ieq(t, "flex-end") || ascii_ieq(t, "end")) return AlignItems::FlexEnd;
            return AlignItems::Stretch;
        };
        if (!toks.empty()) {
            st.align_items = parse_ai(toks[0]);
            st.justify_items = (toks.size() >= 2) ? parse_ai(toks[1]) : st.align_items;
        }
    } else if (prop == "align-self" || prop == "justify-self" || prop == "place-self") {
        auto parse_as = [](std::string_view t) {
            if (ascii_ieq(t, "center")) return AlignItems::Center;
            if (ascii_ieq(t, "flex-start") || ascii_ieq(t, "start") || ascii_ieq(t, "left")) return AlignItems::FlexStart;
            if (ascii_ieq(t, "flex-end") || ascii_ieq(t, "end") || ascii_ieq(t, "right")) return AlignItems::FlexEnd;
            if (ascii_ieq(t, "stretch")) return AlignItems::Stretch;
            return AlignItems::Auto;
        };
        if (prop == "align-self") st.align_self = parse_as(val);
        else if (prop == "justify-self") st.justify_self = parse_as(val);
        else {
            auto toks = split_css_tokens(val);
            if (!toks.empty()) {
                st.align_self = parse_as(toks[0]);
                st.justify_self = (toks.size() >= 2) ? parse_as(toks[1]) : st.align_self;
            }
        }
    } else if (prop == "order") {
        parse_int(val, st.order);
    } else if (prop == "flex") {
        auto toks = split_css_tokens(val);
        if (toks.size() == 1) {
            if (ascii_ieq(toks[0], "none")) { st.flex_grow = 0; st.flex_shrink = 0; st.flex_basis = Length::auto_len(); }
            else if (ascii_ieq(toks[0], "auto")) { st.flex_grow = 1; st.flex_shrink = 1; st.flex_basis = Length::auto_len(); }
            else {
                float g = 0;
                if (parse_float(toks[0], g)) { st.flex_grow = g; st.flex_shrink = 1; st.flex_basis = Length::px(0); }
            }
        } else if (toks.size() == 2) {
            parse_float(toks[0], st.flex_grow);
            // CSS Flexbox L1 §7.1.1: 2nd token with length/percent/auto is flex-basis, unitless number is flex-shrink
            bool is_unitless_num = !toks[1].empty() && (is_ascii_digit(toks[1][0]) || toks[1][0] == '.') &&
                                   toks[1].find_first_not_of("0123456789.") == std::string_view::npos;
            if (is_unitless_num) {
                parse_float(toks[1], st.flex_shrink);
                st.flex_basis = Length::px(0);
            } else {
                st.flex_shrink = 1.0f;
                parse_length(toks[1], st.flex_basis, fp, root_font, vw, vh);
            }
        } else if (toks.size() >= 3) {
            parse_float(toks[0], st.flex_grow);
            parse_float(toks[1], st.flex_shrink);
            parse_length(toks[2], st.flex_basis, fp, root_font, vw, vh);
        }
    } else if (prop == "flex-grow") {
        parse_float(val, st.flex_grow);
    } else if (prop == "flex-shrink") {
        parse_float(val, st.flex_shrink);
    } else if (prop == "flex-basis") {
        parse_length(val, st.flex_basis, fp, root_font, vw, vh);
    } else if (prop == "gap" || prop == "grid-gap") {
        auto toks = split_css_tokens(val);
        if (!toks.empty()) {
            st.row_gap = parse_px_val(toks[0], fp, root_font, vw, vh, 0.0f);
            st.col_gap = (toks.size() >= 2) ? parse_px_val(toks[1], fp, root_font, vw, vh, st.row_gap) : st.row_gap;
        }
    } else if (prop == "row-gap" || prop == "grid-row-gap") {
        st.row_gap = parse_px_val(val, fp, root_font, vw, vh, 0.0f);
    } else if (prop == "column-gap" || prop == "grid-column-gap") {
        st.col_gap = parse_px_val(val, fp, root_font, vw, vh, 0.0f);
    } else if (prop == "grid-template-columns") {
        st.grid_cols = parse_grid_tracks(val, fp, root_font, vw, vh);
    } else if (prop == "grid-template-rows") {
        st.grid_rows = parse_grid_tracks(val, fp, root_font, vw, vh);
    } else if (prop == "grid-template-areas") {
        st.grid_areas.clear();
        if (!ascii_ieq(val, "none")) {
            int row = 1;
            size_t i = 0, n = val.size();
            while (i < n) {
                while (i < n && val[i] != '"' && val[i] != '\'') ++i;
                if (i >= n) break;
                char q = val[i++];
                size_t start = i;
                while (i < n && val[i] != q) ++i;
                std::string_view row_str = val.substr(start, i - start);
                if (i < n) ++i;
                int col = 1;
                for (auto cell : split_ws(row_str)) {
                    if (!cell.empty() && cell[0] != '.') {
                        std::string name(cell);
                        auto it = st.grid_areas.find(name);
                        if (it == st.grid_areas.end()) {
                            st.grid_areas.emplace(std::move(name), GridAreaRect{row, 1, col, 1});
                        } else {
                            int r_end = std::max(it->second.row_start + it->second.row_span, row + 1);
                            int c_end = std::max(it->second.col_start + it->second.col_span, col + 1);
                            it->second.row_start = std::min(it->second.row_start, row);
                            it->second.col_start = std::min(it->second.col_start, col);
                            it->second.row_span = r_end - it->second.row_start;
                            it->second.col_span = c_end - it->second.col_start;
                        }
                    }
                    ++col;
                }
                ++row;
            }
        }
    } else if (prop == "grid-auto-flow") {
        st.grid_auto_flow_col = ascii_lower(val).find("column") != std::string::npos;
    } else if (prop == "grid-auto-columns") {
        auto tracks = parse_grid_tracks(val, fp, root_font, vw, vh);
        if (!tracks.empty()) st.grid_auto_col = tracks[0];
    } else if (prop == "grid-column") {
        parse_grid_line(val, st.grid_col_start, st.grid_col_span);
        st.grid_area_name.clear();
    } else if (prop == "grid-column-start") {
        int n = 0;
        if (ascii_istarts_with(val, "span")) { if (parse_int(trim_view(val.substr(4)), n) && n > 0) st.grid_col_span = n; }
        else if (parse_int(val, n) && n > 0) st.grid_col_start = n;
        st.grid_area_name.clear();
    } else if (prop == "grid-column-end") {
        int n = 0;
        if (ascii_istarts_with(val, "span")) { if (parse_int(trim_view(val.substr(4)), n) && n > 0) st.grid_col_span = n; }
        else if (parse_int(val, n) && n > 0 && st.grid_col_start > 0 && n > st.grid_col_start) st.grid_col_span = n - st.grid_col_start;
        st.grid_area_name.clear();
    } else if (prop == "grid-row") {
        parse_grid_line(val, st.grid_row_start, st.grid_row_span);
        st.grid_area_name.clear();
    } else if (prop == "grid-row-start") {
        int n = 0;
        if (ascii_istarts_with(val, "span")) { if (parse_int(trim_view(val.substr(4)), n) && n > 0) st.grid_row_span = n; }
        else if (parse_int(val, n) && n > 0) st.grid_row_start = n;
        st.grid_area_name.clear();
    } else if (prop == "grid-row-end") {
        int n = 0;
        if (ascii_istarts_with(val, "span")) { if (parse_int(trim_view(val.substr(4)), n) && n > 0) st.grid_row_span = n; }
        else if (parse_int(val, n) && n > 0 && st.grid_row_start > 0 && n > st.grid_row_start) st.grid_row_span = n - st.grid_row_start;
        st.grid_area_name.clear();
    } else if (prop == "grid-area") {
        // grid-area: <named-area> OR row-start / col-start [/ row-end / col-end]
        std::vector<std::string_view> parts;
        size_t s = 0;
        while (s <= val.size()) {
            size_t sl = val.find('/', s);
            if (sl == std::string_view::npos) { parts.push_back(trim_view(val.substr(s))); break; }
            parts.push_back(trim_view(val.substr(s, sl - s)));
            s = sl + 1;
        }
        int first_num = 0;
        if (parts.size() == 1 && !parts[0].empty() && !ascii_ieq(parts[0], "auto") && !parse_int(parts[0], first_num)) {
            st.grid_area_name = std::string(parts[0]);
        } else {
            st.grid_area_name.clear();
            if (parts.size() >= 1) { int n = 0; if (parse_int(parts[0], n) && n > 0) st.grid_row_start = n; }
            if (parts.size() >= 2) { int n = 0; if (parse_int(parts[1], n) && n > 0) st.grid_col_start = n; }
            if (parts.size() >= 3) { int n = 0; if (parse_int(parts[2], n) && n > st.grid_row_start && st.grid_row_start > 0) st.grid_row_span = n - st.grid_row_start; }
            if (parts.size() >= 4) { int n = 0; if (parse_int(parts[3], n) && n > st.grid_col_start && st.grid_col_start > 0) st.grid_col_span = n - st.grid_col_start; }
        }
    }
}

struct MatchedDecl {
    const Declaration* decl;
    uint8_t origin; // 0=UA, 1=author, 2=inline
    uint32_t specificity;
    uint32_t sheet_idx;
    uint32_t order;
};

using ShadowSheetCache = std::unordered_map<std::string, Stylesheet>;

void collect_shadow_styles(const Node* host, ShadowSheetCache& cache, const MediaEnv& env,
                           std::vector<const Stylesheet*>& out_sheets) {
    if (!host) return;
    auto add_css = [&](const std::string& css) {
        if (css.empty()) return;
        auto it = cache.find(css);
        if (it == cache.end()) it = cache.emplace(css, parse_css(css, env)).first;
        out_sheets.push_back(&it->second);
    };
    if (host->shadow_root) {
        for (const auto& ch : host->shadow_root->children) {
            if (ch->is_element() && ch->tag == "style") add_css(ch->text_content());
        }
    }
    for (const auto& css : host->shadow_css) add_css(css);
}

void compute_rec(const Node* node, const ComputedStyle* parent, float root_font,
                 const std::vector<const Stylesheet*>& sheets, StyleMap& out,
                 const MediaEnv& env, ShadowSheetCache& shadow_cache,
                 std::string_view doc_hash = {},
                 const Node* shadow_host = nullptr,
                 const std::vector<const Stylesheet*>* parent_shadow_sheets = nullptr) {
    const float vw = env.vw, vh = env.vh;
    ComputedStyle st;
    if (parent) {
        st.color = parent->color;
        st.svg_fill = parent->svg_fill;
        st.font_size = parent->font_size;
        st.font_weight = parent->font_weight;
        st.font_italic = parent->font_italic;
        st.font_family = parent->font_family;
        st.line_height = parent->line_height;
        st.text_align = parent->text_align;
        st.text_align_set = parent->text_align_set;
        st.text_transform = parent->text_transform;
        st.text_indent = parent->text_indent;
        st.white_space = parent->white_space;
        st.letter_spacing = parent->letter_spacing;
        st.word_break = parent->word_break;
        st.direction = parent->direction;
        st.visible = parent->visible;
        st.pointer_events_none = parent->pointer_events_none;
        st.list_marker = parent->list_marker;
        st.custom_props = parent->custom_props;
    }
    if (node->is_element() && node->has_attr("dir")) {
        if (ascii_ieq(node->attr("dir"), "rtl")) {
            st.direction = Direction::Rtl;
            if (!st.text_align_set) st.text_align = TextAlign::Right;
        } else if (ascii_ieq(node->attr("dir"), "ltr")) {
            st.direction = Direction::Ltr;
            if (!st.text_align_set) st.text_align = TextAlign::Left;
        }
    }

    std::vector<const Stylesheet*> own_shadow_sheets;
    if (node->is_element() && (node->shadow_root || !node->shadow_css.empty())) {
        collect_shadow_styles(node, shadow_cache, env, own_shadow_sheets);
    }

    if (node->is_element()) {
        std::vector<MatchedDecl> matched;
        std::vector<MatchedDecl> matched_before;
        std::vector<MatchedDecl> matched_after;

        // CSS Scoping L1 §3.1: `:host` / `:host(...)` rules inside the element's own shadow tree
        // apply at author origin with lower cascade precedence than outer document author rules.
        for (const Stylesheet* ssheet : own_shadow_sheets) {
            for (const auto& rule : ssheet->rules) {
                bool hit = false;
                uint32_t best_spec = 0;
                for (const auto& sel : rule.selectors) {
                    if (sel.parts.empty() || sel.parts.back().pseudo_element != PseudoElement::None) continue;
                    if (matches_selector_in_shadow(node, sel, node, PseudoElement::None)) {
                        // Only rules targeting :host apply to the shadow host itself
                        bool has_host = false;
                        for (const auto& p : sel.parts.back().pseudos)
                            if (p == "host" || p.rfind("host(", 0) == 0) { has_host = true; break; }
                        if (has_host) {
                            hit = true;
                            best_spec = std::max(best_spec, sel.specificity.packed());
                        }
                    }
                }
                if (hit) {
                    for (const auto& d : rule.declarations)
                        matched.push_back({&d, 1, best_spec, 0u, rule.order});
                }
            }
        }

        // CSS Scoping L1 §3.2: `::slotted(...)` rules from the parent shadow host's shadow stylesheets
        if (parent_shadow_sheets) {
            for (const Stylesheet* ssheet : *parent_shadow_sheets) {
                for (const auto& rule : ssheet->rules) {
                    bool hit = false;
                    uint32_t best_spec = 0;
                    for (const auto& sel : rule.selectors) {
                        if (sel.parts.empty() || sel.parts.back().pseudo_element != PseudoElement::Slotted) continue;
                        if (matches_selector_in_shadow(node, sel, node->parent, PseudoElement::Slotted)) {
                            hit = true;
                            best_spec = std::max(best_spec, sel.specificity.packed());
                        }
                    }
                    if (hit) {
                        for (const auto& d : rule.declarations)
                            matched.push_back({&d, 1, best_spec, 0u, rule.order});
                    }
                }
            }
        }

        for (size_t s_idx = 0; s_idx < sheets.size(); ++s_idx) {
            uint8_t origin = (s_idx == 0) ? 0 : 1;
            const auto& sheet = *sheets[s_idx];
            for (const auto& rule : sheet.rules) {
                bool hit = false, hit_b = false, hit_a = false;
                uint32_t best_spec = 0, best_b = 0, best_a = 0;
                for (const auto& sel : rule.selectors) {
                    if (sel.parts.empty()) continue;
                    PseudoElement pe = sel.parts.back().pseudo_element;
                    if (pe == PseudoElement::None) {
                        if (shadow_host ? matches_selector_in_shadow(node, sel, shadow_host, PseudoElement::None, doc_hash)
                                        : matches_selector(node, sel, doc_hash)) {
                            hit = true;
                            best_spec = std::max(best_spec, sel.specificity.packed());
                        }
                    } else if (pe == PseudoElement::Before) {
                        if (shadow_host ? matches_selector_in_shadow(node, sel, shadow_host, PseudoElement::Before, doc_hash)
                                        : matches_selector_pseudo(node, sel, PseudoElement::Before, doc_hash)) {
                            hit_b = true;
                            best_b = std::max(best_b, sel.specificity.packed());
                        }
                    } else if (pe == PseudoElement::After) {
                        if (shadow_host ? matches_selector_in_shadow(node, sel, shadow_host, PseudoElement::After, doc_hash)
                                        : matches_selector_pseudo(node, sel, PseudoElement::After, doc_hash)) {
                            hit_a = true;
                            best_a = std::max(best_a, sel.specificity.packed());
                        }
                    }
                }
                uint32_t eff_sheet = static_cast<uint32_t>(s_idx + 1);
                if (hit) {
                    for (const auto& d : rule.declarations)
                        matched.push_back({&d, origin, best_spec, eff_sheet, rule.order});
                }
                if (hit_b) {
                    for (const auto& d : rule.declarations)
                        matched_before.push_back({&d, origin, best_b, eff_sheet, rule.order});
                }
                if (hit_a) {
                    for (const auto& d : rule.declarations) {
                        if (d.property == "clear" && !ascii_ieq(d.value, "none")) st.has_clearfix = true;
                        matched_after.push_back({&d, origin, best_a, eff_sheet, rule.order});
                    }
                }
            }
        }

        std::vector<Declaration> inline_decls;
        if (node->has_attr("style")) {
            inline_decls = parse_inline_style(node->attr("style"));
            for (const auto& d : inline_decls)
                matched.push_back({&d, 2, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu});
        }

        auto sort_decls = [](std::vector<MatchedDecl>& v) {
            std::stable_sort(v.begin(), v.end(), [](const MatchedDecl& a, const MatchedDecl& b) {
                if (a.decl->important != b.decl->important) return !a.decl->important && b.decl->important;
                if (a.origin != b.origin) return a.origin < b.origin;
                if (a.specificity != b.specificity) return a.specificity < b.specificity;
                if (a.sheet_idx != b.sheet_idx) return a.sheet_idx < b.sheet_idx;
                return a.order < b.order;
            });
        };
        sort_decls(matched);

        float pfont = parent ? parent->font_size : 16.0f;
        for (const auto& m : matched) {
            if ((m.decl->property.size() >= 2 && m.decl->property[0] == '-' && m.decl->property[1] == '-') ||
                m.decl->property == "font-size")
                apply_decl(st, parent, m.decl->property, m.decl->value, pfont, root_font, vw, vh);
        }
        if (node->tag == "html") root_font = st.font_size;

        // Presentational HTML width/height attributes have lowest author priority (overridden by CSS `height: auto`)
        if (node->tag == "img" || node->tag == "svg" || node->tag == "video") {
            if (node->has_attr("width")) parse_length(node->attr("width"), st.width, st.font_size, root_font, vw, vh);
            if (node->has_attr("height")) parse_length(node->attr("height"), st.height, st.font_size, root_font, vw, vh);
        }

        for (const auto& m : matched) {
            if (m.decl->property == "font-size" ||
                (m.decl->property.size() >= 2 && m.decl->property[0] == '-' && m.decl->property[1] == '-'))
                continue;
            apply_decl(st, parent, m.decl->property, m.decl->value, pfont, root_font, vw, vh);
        }

        auto build_pseudo = [&](std::vector<MatchedDecl>& pdecls) -> std::shared_ptr<ComputedStyle> {
            if (pdecls.empty()) return nullptr;
            sort_decls(pdecls);
            auto ps = std::make_shared<ComputedStyle>();
            ps->color = st.color;
            ps->font_size = st.font_size;
            ps->font_weight = st.font_weight;
            ps->font_italic = st.font_italic;
            ps->font_family = st.font_family;
            ps->line_height = st.line_height;
            ps->text_align = st.text_align;
            ps->text_transform = st.text_transform;
            ps->white_space = st.white_space;
            ps->visible = st.visible;
            ps->custom_props = st.custom_props;
            for (const auto& m : pdecls) {
                if ((m.decl->property.size() >= 2 && m.decl->property[0] == '-' && m.decl->property[1] == '-') ||
                    m.decl->property == "font-size")
                    apply_decl(*ps, &st, m.decl->property, m.decl->value, st.font_size, root_font, vw, vh);
            }
            for (const auto& m : pdecls) {
                if (m.decl->property == "font-size" ||
                    (m.decl->property.size() >= 2 && m.decl->property[0] == '-' && m.decl->property[1] == '-'))
                    continue;
                apply_decl(*ps, &st, m.decl->property, m.decl->value, st.font_size, root_font, vw, vh);
            }
            if (!ps->has_content || ps->display == Display::None) return nullptr;
            return ps;
        };
        if (st.display != Display::None) {
            st.before_style = build_pseudo(matched_before);
            st.after_style = build_pseudo(matched_after);
        }
    } else if (node->is_document()) {
        st.display = Display::Block;
    }

    auto [it, _] = out.emplace(node, std::move(st));
    const ComputedStyle* self_st = &it->second;
    if (self_st->display == Display::None) return; // skip subtree styling for display:none

    if (node->shadow_root) {
        std::vector<const Stylesheet*> scoped;
        scoped.reserve(1 + own_shadow_sheets.size());
        if (!sheets.empty()) scoped.push_back(sheets[0]); // UA stylesheet
        for (const Stylesheet* ss : own_shadow_sheets) scoped.push_back(ss);
        for (const auto& ch : node->shadow_root->children)
            compute_rec(ch.get(), self_st, root_font, scoped, out, env, shadow_cache, doc_hash, node, nullptr);
    }

    const std::vector<const Stylesheet*>* child_slotted = own_shadow_sheets.empty() ? nullptr : &own_shadow_sheets;
    for (const auto& ch : node->children)
        compute_rec(ch.get(), self_st, root_font, sheets, out, env, shadow_cache, doc_hash, shadow_host, child_slotted);
}

} // namespace

const Stylesheet& default_ua_stylesheet() {
    static const Stylesheet kUa = parse_css(R"CSS(
        head, title, meta, link, style, script, noscript, template, param, source { display: none !important; }
        picture { display: contents; }
        [hidden] { display: none !important; }
        dialog:not([open]) { display: none !important; }
        details:not([open]) > :not(summary) { display: none; }
        input[type="hidden"] { display: none !important; }
        html, body, div, p, section, article, aside, header, footer, main, nav, figure, figcaption,
        blockquote, pre, hr, form, fieldset, dl, dt, dd, address, details, summary, hgroup { display: block; }
        html { color: #111827; font-size: 16px; }
        body { margin: 8px; }
        h1 { display: block; font-size: 32px; font-weight: 700; margin: 16px 0 10px 0; }
        h2 { display: block; font-size: 24px; font-weight: 700; margin: 14px 0 8px 0; }
        h3 { display: block; font-size: 19px; font-weight: 700; margin: 12px 0 6px 0; }
        h4 { display: block; font-size: 16px; font-weight: 700; margin: 10px 0 6px 0; }
        h5 { display: block; font-size: 14px; font-weight: 700; margin: 8px 0 4px 0; }
        h6 { display: block; font-size: 12px; font-weight: 700; margin: 8px 0 4px 0; }
        p { margin: 10px 0; }
        ul, ol { display: block; margin: 10px 0; padding-left: 28px; }
        li { display: list-item; margin: 4px 0; }
        a { color: #2563eb; text-decoration: underline; }
        strong, b { font-weight: 700; }
        em, i { font-style: italic; }
        code, kbd, samp, tt { font-family: monospace; font-size: 14px; }
        pre { font-family: monospace; white-space: pre; margin: 12px 0; padding: 12px; background-color: #f1f5f9; border-radius: 6px; }
        blockquote { margin: 12px 24px; padding-left: 12px; border-left: 3px solid #cbd5e1; color: #475569; }
        hr { height: 1px; background-color: #cbd5e1; margin: 16px 0; }
        table { display: table; border-collapse: collapse; margin: 10px 0; }
        tr { display: table-row; }
        td, th { display: table-cell; padding: 6px 10px; }
        th { font-weight: 700; }
        img, svg, video, canvas, iframe { display: inline-block; }
        iframe { border: 1px solid #cbd5e1; }
        audio[controls] { display: inline-block; width: 300px; height: 36px; background-color: #0f172a; border-radius: 6px; }
        button { display: inline-block; padding: 4px 12px; background-color: #e2e8f0; color: #0f172a; border: 1px solid #94a3b8; border-radius: 6px; }
        input, select, textarea { display: inline-block; padding: 4px 8px; background-color: #ffffff; color: #0f172a; border: 1px solid #94a3b8; border-radius: 4px; }
        input:focus, select:focus, textarea:focus, button:focus { border-color: #2563eb; }
        input:disabled, select:disabled, textarea:disabled, button:disabled { opacity: 0.6; }
    )CSS");
    return kUa;
}

StyleMap compute_styles(const Document& doc, const std::vector<Stylesheet>& author_sheets,
                        const MediaEnv& env) {
    std::vector<const Stylesheet*> all;
    all.reserve(1 + author_sheets.size());
    all.push_back(&default_ua_stylesheet());
    for (const auto& s : author_sheets) all.push_back(&s);

    StyleMap out;
    ShadowSheetCache shadow_cache;
    if (doc.root) compute_rec(doc.root.get(), nullptr, 16.0f, all, out, env, shadow_cache, doc.url_hash);
    return out;
}

StyleMap compute_styles(const Document& doc, const std::vector<Stylesheet>& author_sheets,
                        float viewport_w, float viewport_h) {
    return compute_styles(doc, author_sheets, MediaEnv{viewport_w, viewport_h, 1.0f, false});
}

} // namespace brwsr
