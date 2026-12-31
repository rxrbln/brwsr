// Regression tests for the CSS parser, selector matching, cascade and style invalidation
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "css/css.h"
#include "css/style.h"
#include "html/parser.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_css_tests();

namespace {

using namespace brwsr;

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

std::string repeat(std::string_view s, size_t n) {
    std::string out;
    out.reserve(s.size() * n);
    for (size_t i = 0; i < n; ++i) out += s;
    return out;
}

double ms_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

struct Styled {
    std::unique_ptr<Document> doc;
    std::vector<Stylesheet> sheets;
    StyleMap styles;

    Styled(const std::string& css, const std::string& body)
        : doc(parse_html("<!DOCTYPE html><html><head></head><body>" + body + "</body></html>")) {
        sheets.push_back(parse_css(css));
        styles = compute_styles(*doc, sheets, 1280.0f, 800.0f);
    }
    const Node* node(const char* id) const { return doc->get_element_by_id(id); }
    const ComputedStyle& operator[](const char* id) const { return styles.at(node(id)); }
    bool red(const char* id) const {
        const Color c = (*this)[id].color;
        return c.r == 255 && c.g == 0 && c.b == 0;
    }
};

// Tears a deep tree down from the leaf so the test does not depend on the DOM destructor.
void unnest(std::vector<Node*>& chain) {
    while (!chain.empty()) {
        Node* n = chain.back();
        chain.pop_back();
        if (n->parent) n->parent->remove_child(n);
    }
}

void test_an_plus_b_range() {
    Styled p("p:nth-child(-n - 2147483647) { color: red } i:nth-child(-n + 99999999999) { color: red }"
             "b:nth-child(-2147483648n + 3) { color: red } u:nth-child(2n - 99999999998) { color: red } s:nth-child(2n - 99999999998) { color: red }",
             "<p id=p>a</p><i id=i>a</i><b id=b>a</b><u id=u>a</u><s id=s>a</s>");
    CHECK(!p.red("p"));
    CHECK(p.red("i"));
    CHECK(p.red("b"));
    CHECK(p.red("u"));
    CHECK(!p.red("s"));
}

void test_condition_grammar() {
    const MediaEnv env{1280.0f, 800.0f, 1.0f, false};
    CHECK(eval_media_query("(min-width: 100px) and (max-width: 2000px)", env));
    CHECK(!eval_media_query("(min-width: 100px) and (max-width: 200px)", env));
    CHECK(eval_media_query("(max-width: 200px) or (min-width: 100px)", env));
    CHECK(eval_media_query("((max-width: 200px) or (min-width: 100px)) and (min-height: 1px)", env));
    CHECK(eval_media_query("not (max-width: 200px)", env));
    CHECK(eval_media_query("not print", env));
    CHECK(!eval_media_query("not screen and (min-width: 100px)", env));
    CHECK(eval_media_query("only screen and (not (max-width: 200px))", env));
    CHECK(!eval_media_query("(min-width: 1px) and (min-height: 1px) or (color)", env)); // mixing needs parentheses
    CHECK(!eval_media_query("not not print", env));
    CHECK(eval_media_query("print, (100px <= width < 2000px)", env));

    auto rules = [](const std::string& css) { return parse_css(css).rules.size(); };
    CHECK(rules("@supports (display: grid) and (not (display: masonry)) { a { color: red } }") == 1);
    CHECK(rules("@supports not (display: masonry) { a { color: red } }") == 1);
    CHECK(rules("@supports ((display: masonry) or (display: grid)) { a { color: red } }") == 1);
    CHECK(rules("@supports selector(:has(a)) { a { color: red } }") == 1);
    CHECK(rules("@supports (display: grid) and (display: masonry) { a { color: red } }") == 0);
    CHECK(rules("@container side (min-width: 100px) { a { color: red } }") == 1);
    CHECK(rules("@container not (min-width: 100px) { a { color: red } }") == 0);
}

void test_parser_recursion() {
    const auto t0 = std::chrono::steady_clock::now();
    const size_t n = 100000;
    CHECK(parse_css("@media " + repeat("not ", n) + "print { a { color: red } }").rules.empty());
    CHECK(parse_css("@media " + repeat("not (", n) + "color" + repeat(")", n) + " { a { color: red } }").rules.empty());
    CHECK(parse_css("@media (color)" + repeat(" and (color)", n) + " { a { color: red } }").rules.size() == 1);
    CHECK(parse_css("@supports " + repeat("not ", n) + "(color: red) { a { color: red } }").rules.empty());
    CHECK(parse_css("@supports " + repeat("(", n) + "color: red" + repeat(")", n) + " { a { color: red } }").rules.empty());
    const Stylesheet deep = parse_css("@layer a" + repeat(".a", n) + ";@layer b.c.d { a { color: red } }");
    CHECK(deep.layer_order.size() == 3);
    CHECK(deep.rules.size() == 1 && deep.rules[0].layer == "b.c.d");

    Styled p("p { width: calc(" + repeat("(", n) + "1px" + repeat(")", n) + "); height: calc(" + repeat("(", 40) + "7px" +
             repeat(")", 40) + "); left: calc(" + repeat("-", n) + "1px) }", "<p id=p>a</p>");
    CHECK(p["p"].width.is_auto());
    CHECK(p["p"].left.is_auto());
    CHECK(p["p"].height.value == 7.0f);
    CHECK(ms_since(t0) < 5000.0);
}

void test_nesting_selector() {
    Styled p(".a, #none { & .b { color: red } > .c { color: red } &.d { color: red } .e & { color: red }"
             " [title='&'] { color: red } &:is(.f, & .g) { color: red } }"
             ".h { .i & { &.j { color: red } } }"
             "@media (min-width: 1px) { .k { @media (min-width: 1px) { color: red; .l { color: red } } } }",
             "<div class=a id=a><p class=b id=b>x</p><p class=c id=c>x</p><div><p class=c id=c2>x</p></div>"
             "<p id=t title='&'>x</p><p class='a g' id=g>x</p></div><p title='&' id=t2>x</p>"
             "<p class='a d' id=d>x</p><div class=e><p class=a id=e>x</p></div>"
             "<div class=i><p class='h j' id=j>x</p><p class=h id=h>x</p></div><div class=k id=k><p class=l id=l>x</p></div>");
    CHECK(!p.red("a"));
    CHECK(p.red("b") && p.red("c") && !p.red("c2"));
    CHECK(p.red("t") && !p.red("t2"));
    CHECK(p.red("d") && p.red("e") && p.red("g"));
    CHECK(p.red("j") && !p.red("h"));
    CHECK(p.red("k") && p.red("l"));

    // `&` weighs as much as the most specific parent selector, like :is()
    Styled s(".x, #y { & p { color: red } } .x p.z { color: blue }", "<div class=x><p class=z id=p>x</p></div>");
    CHECK(s.red("p"));

    // Expanding this textually needs 20^7 copies of the parent selector
    const auto t0 = std::chrono::steady_clock::now();
    const std::string amp = repeat("&", 20) + "{", desc = repeat("& ", 6) + "{";
    std::string nested;
    for (int i = 1; i <= 40; ++i) nested += "<div class=b id=n" + std::to_string(i) + ">";
    Styled m(".a{" + repeat(amp, 7) + "color:red" + repeat("}", 8) + ".b{" + repeat(desc, 7) + "width:3px" + repeat("}", 8),
             "<p class=a id=a>x</p>" + nested);
    CHECK(m.red("a"));
    // Each of the 7 levels asks for 5 more `.b` ancestors
    CHECK(m["n35"].width.is_auto());
    CHECK(m["n36"].width.value == 3.0f);
    CHECK(ms_since(t0) < 3000.0);
}

void test_nesting_in_shadow_host() {
    Styled p("", "<div id=h><p id=l>x</p></div>");
    Node* host = p.doc->get_element_by_id("h");
    host->shadow_root = p.doc->create_element("#document-fragment");
    host->shadow_root->shadow_host = host;
    Node* in = host->shadow_root->append_child(p.doc->create_element("p"));
    host->shadow_css.push_back(":host { &:not(.off) { color: red } p { width: 5px } } .q, :host { &.on { height: 9px } }");
    host->set_attr("class", "on");
    p.styles = compute_styles(*p.doc, p.sheets, 1280.0f, 800.0f);
    CHECK(p.red("h"));
    CHECK(p["h"].height.value == 9.0f);
    CHECK(p.styles.at(in).width.value == 5.0f);
}

void test_deep_dom() {
    Styled p("div div > p { color: red }", "<div id=r></div>");
    std::vector<Node*> chain;
    Node* cur = p.doc->get_element_by_id("r");
    for (int i = 0; i < 20000; ++i) {
        cur = cur->append_child(p.doc->create_element("div"));
        chain.push_back(cur);
    }
    cur = cur->append_child(p.doc->create_element("p"));
    chain.push_back(cur);
    p.styles = compute_styles(*p.doc, p.sheets, 1280.0f, 800.0f);
    CHECK(p.styles.count(cur) == 1 && p.styles.at(cur).color.r == 255);

    p.doc->dirty_style = false;
    p.doc->mark_style_dirty(chain[1]);
    update_styles(*p.doc, p.sheets, MediaEnv{}, p.styles);
    CHECK(p.styles.at(cur).color.r == 255);
    unnest(chain);
}

void test_custom_properties() {
    Styled p(":root { --w: 100px; --b: var(--w); --empty:; --fs: 11px } .r { --w: 300px }"
             "#own { --w: 7px; --b: var(--w) }" // resolves in dependency order, not in source order
             "#x, #own, #r { width: var(--b) } #r { height: var(--w) }"
             "#fs { font-size: var(--fs); height: 2em }"
             "#late { width: var(--l1); --l1: var(--l2); --l2: var(--l3); --l3: 9px }"
             "#esc { width: var(--none, var(--none2, 5px)); height: VAR( --w ) }"
             "#emp { width: var(--empty, 5px); content: 'var(--w)' }"
             "#init { --w: initial; width: var(--w, 3px) }",
             "<div class=r id=r><div id=x></div></div><div id=own></div><div id=fs style='--fs: 40px'></div>"
             "<div id=late></div><div id=esc></div><div id=emp></div><div id=init></div>");
    CHECK(p["x"].width.value == 100.0f);
    CHECK(p["r"].width.value == 100.0f && p["r"].height.value == 300.0f);
    CHECK(p["own"].width.value == 7.0f);
    CHECK(p["fs"].font_size == 40.0f && p["fs"].height.resolve(0.0f, p["fs"].font_size, 16.0f, 1280.0f, 800.0f) == 80.0f);
    CHECK(p["late"].width.value == 9.0f);
    CHECK(p["esc"].width.value == 5.0f && p["esc"].height.value == 100.0f);
    CHECK(p["emp"].width.is_auto());
    CHECK(p["init"].width.value == 3.0f);

    // Cycles and missing references are invalid at computed-value time: the property computes to `unset`
    Styled c("#p { --a: 1px; color: red; --k: 4px } b { color: blue; color: var(--a) }"
             "#c { --a: var(--b, 2px); --b: var(--a, 2px); --s: var(--s, 2px); --k: var(--a, 6px); --dead: var(--a) }"
             "#c1, #c2, #c3, #c4 { width: 50px } #c1 { width: var(--a) } #c2 { width: var(--s) }"
             "#c3 { width: var(--k) } #c4 { width: var(--dead, 8px) }",
             "<div id=p><div id=c><b id=b>x</b><i id=c1>x</i><i id=c2>x</i><i id=c3>x</i><i id=c4>x</i></div></div>");
    CHECK(c.red("b"));
    CHECK(c["c1"].width.is_auto());
    CHECK(c["c2"].width.is_auto());
    CHECK(c["c3"].width.value == 6.0f);
    CHECK(c["c4"].width.value == 8.0f);
}

void test_expansion_budget() {
    const auto t0 = std::chrono::steady_clock::now();
    // 10^9 characters when expanded; the first steps stay usable
    std::string css = ":root { --a0: xxxxxxxxxx;";
    for (int i = 1; i < 10; ++i)
        css += "--a" + std::to_string(i) + ":" + repeat("var(--a" + std::to_string(i - 1) + ")", 10) + ";";
    Styled v(css + "} p { color: red; width: 5px } #q { color: blue; color: var(--a9); width: var(--a9, 6px) }",
             "<p id=p>x</p><p id=q>x</p>");
    const CustomPropMap* props = v["q"].custom_props.get();
    CHECK(props && props->lookup("--a3") && props->lookup("--a3")->size() == 10000);
    CHECK(props && !props->lookup("--a9"));
    CHECK(v["q"].width.value == 6.0f);

    // A long dependency chain and a long cycle need no call stack
    std::string chain = "p {", cycle = "i {";
    const int n = 20000;
    for (int i = 0; i < n; ++i) {
        const std::string at = std::to_string(i), next = std::to_string(i + 1);
        chain += "--c" + at + ":var(--c" + next + ");";
        cycle += "--c" + at + ":var(--c" + std::to_string((i + 1) % n) + ");";
    }
    Styled l(chain + "--c" + std::to_string(n) + ":4px; width: var(--c0) }" + cycle + "width: var(--c0, 5px) }",
             "<p id=p>x</p><i id=i>x</i>");
    CHECK(l["p"].width.value == 4.0f);
    CHECK(l["i"].width.value == 5.0f);
    Styled f("p { width: " + repeat("var(--no,", 100000) + "1px" + repeat(")", 100000) + " }", "<p id=p>x</p>");
    CHECK(f["p"].width.is_auto());

    // Doubling values on every level of the tree: the restyle budget stops it
    std::string levels, body;
    for (int i = 0; i < 40; ++i) {
        levels += "#e" + std::to_string(i) + "{--v:" + std::string(100000, 'x') + std::to_string(i) + ";--g:var(--v)" +
                  repeat(" var(--v)", 15) + "}";
        body += "<div id=e" + std::to_string(i) + ">";
    }
    Styled b(levels, body);
    size_t kept = 0;
    for (int i = 0; i < 40; ++i) {
        const std::string* g = b[("e" + std::to_string(i)).c_str()].custom_props->lookup("--g");
        kept += g ? g->size() : 0;
    }
    CHECK(kept > (32u << 20) && kept < (80u << 20));
    CHECK(ms_since(t0) < 10000.0);
}

void test_grid_repeat() {
    Styled g("#a { grid-template-columns: repeat(100, 1px 2px) } #b { grid-template-columns: 5px repeat(1000000, 1px) }"
             "#c { grid-template-columns: 7px; grid-template-columns: repeat(2, repeat(2, 1px)) }"
             "#d { grid-template-columns: 7px 8px; grid-template-columns: repeat(0, 1px) }",
             "<div id=a></div><div id=b></div><div id=c></div><div id=d></div>");
    CHECK(g["a"].grid_cols.size() == 200 && g["a"].grid_cols[199].max_len.value == 2.0f);
    CHECK(g["b"].grid_cols.size() == 10000);
    CHECK(g["c"].grid_cols.size() == 1);
    CHECK(g["d"].grid_cols.size() == 2);
}

void test_stylesheet_base_url_and_imports() {
    const std::string base = "https://www.kernel.org/theme/css/main.css";
    const std::string css = R"CSS(
        @import "normalize.css";
        @import url('../extra/print.css') print;
        @import url('../extra/screen.css') screen;
        @font-face {
            font-family: 'oswald';
            src: url('../fonts/oswald-regular-webfont.eot');
            src: url('../fonts/oswald-regular-webfont.eot?#iefix') format('embedded-opentype'),
                 url('../fonts/oswald-regular-webfont.woff2') format('woff2'),
                 url('../fonts/oswald-regular-webfont.woff') format('woff'),
                 url('../fonts/oswald-regular-webfont.ttf') format('truetype');
            font-weight: normal;
            font-style: normal;
        }
        #tux { background-image: url('../images/logos/tux.png'); }
        #sh { background: #fff url("../images/bg.png") no-repeat center; }
        #data { background-image: url("data:image/png;base64,AAAA"); }
    )CSS";
    Stylesheet sh = parse_css(css, 1280.0f, 800.0f, base);
    CHECK(sh.base_url == base);
    CHECK(sh.imports.size() == 2);
    if (sh.imports.size() == 2) {
        CHECK(sh.imports[0] == "https://www.kernel.org/theme/css/normalize.css");
        CHECK(sh.imports[1] == "https://www.kernel.org/theme/extra/screen.css");
    }
    CHECK(sh.font_faces.size() == 1);
    if (sh.font_faces.size() == 1) {
        CHECK(sh.font_faces[0].family == "oswald");
        CHECK(sh.font_faces[0].src_url == "https://www.kernel.org/theme/fonts/oswald-regular-webfont.woff2");
    }
    auto doc = parse_html("<!DOCTYPE html><html><body><div id=tux></div><div id=sh></div><div id=data></div></body></html>");
    std::vector<Stylesheet> sheets{std::move(sh)};
    StyleMap styles = compute_styles(*doc, sheets, 1280.0f, 800.0f);
    CHECK(styles.at(doc->get_element_by_id("tux")).background_image == "https://www.kernel.org/theme/images/logos/tux.png");
    CHECK(styles.at(doc->get_element_by_id("sh")).background_image == "https://www.kernel.org/theme/images/bg.png");
    CHECK(styles.at(doc->get_element_by_id("data")).background_image == "data:image/png;base64,AAAA");
}

void test_border_shorthands_multivalue() {
    Styled s(R"CSS(
        #b1 { border: thin solid; border-color: #111111 #222222 #333333; }
        #b2 { border-style: solid; border-width: 1px 2px 3px 4px; border-color: #111 #222 #333 #444; }
        #b3 { border-style: solid; border-width: thin medium thick; border-color: #aaa #bbb; }
    )CSS", "<div id=b1></div><div id=b2></div><div id=b3></div>");
    const auto& b1 = s["b1"];
    CHECK(b1.border_top == 1.0f && b1.border_right == 1.0f && b1.border_bottom == 1.0f && b1.border_left == 1.0f);
    CHECK(b1.border_top_color == Color::rgb(0x11, 0x11, 0x11));
    CHECK(b1.border_right_color == Color::rgb(0x22, 0x22, 0x22));
    CHECK(b1.border_left_color == Color::rgb(0x22, 0x22, 0x22));
    CHECK(b1.border_bottom_color == Color::rgb(0x33, 0x33, 0x33));

    const auto& b2 = s["b2"];
    CHECK(b2.border_top == 1.0f && b2.border_right == 2.0f && b2.border_bottom == 3.0f && b2.border_left == 4.0f);
    CHECK(b2.border_top_color == Color::rgb(0x11, 0x11, 0x11));
    CHECK(b2.border_right_color == Color::rgb(0x22, 0x22, 0x22));
    CHECK(b2.border_bottom_color == Color::rgb(0x33, 0x33, 0x33));
    CHECK(b2.border_left_color == Color::rgb(0x44, 0x44, 0x44));

    const auto& b3 = s["b3"];
    CHECK(b3.border_top == 1.0f && b3.border_right == 3.0f && b3.border_left == 3.0f && b3.border_bottom == 5.0f);
    CHECK(b3.border_top_color == Color::rgb(0xaa, 0xaa, 0xaa));
    CHECK(b3.border_bottom_color == Color::rgb(0xaa, 0xaa, 0xaa));
    CHECK(b3.border_right_color == Color::rgb(0xbb, 0xbb, 0xbb));
    CHECK(b3.border_left_color == Color::rgb(0xbb, 0xbb, 0xbb));
}

// Regression test for MacRumors featured card titles: `color: inherit` / `currentColor` and CSS-wide keywords.
void test_css_wide_keywords_and_color_inherit() {
    Styled s(R"CSS(
        a { color: #000060; }
        .heading { color: #041427; }
        .heading a { color: inherit; }
        .card .title { color: #ffffff; background-color: #152a44; }
        .cur a { color: currentColor; }
        .init { color: #ff0000; }
        .init span { color: initial; }
        .uns { color: #00aa00; background-color: #222222; }
        .uns span { color: #ff00ff; color: unset; background-color: inherit; }
        .minw-default { display: block; }
        .minw-zero { min-width: 0; }
    )CSS", R"HTML(
        <div class="card"><div class="heading title"><a id="a1" href="#">Title</a></div></div>
        <div class="card"><div class="cur title"><a id="a2" href="#">CurrentColor</a></div></div>
        <div class="init"><span id="s_init">Init</span></div>
        <div class="uns"><span id="s_uns">Unset</span></div>
        <div id="mw_def" class="minw-default"></div>
        <div id="mw_zero" class="minw-zero"></div>
    )HTML");
    CHECK(s["a1"].color == Color::rgb(255, 255, 255));
    CHECK(s["a2"].color == Color::rgb(255, 255, 255));
    CHECK(s["s_init"].color == ComputedStyle{}.color);
    CHECK(s["s_uns"].color == Color::rgb(0, 0xaa, 0));
    CHECK(s["s_uns"].background == Color::rgb(0x22, 0x22, 0x22));
    CHECK(s["mw_def"].min_width.is_auto());
    CHECK(!s["mw_zero"].min_width.is_auto() && s["mw_zero"].min_width.value == 0.0f);
}

// Regression test for Crates.io UnoCSS mask properties: var() substitution, non-inheritance, and mask: none reset.
void test_css_mask_non_inheriting() {
    Styled s(R"CSS(
        .i-mdi\:download {
            --un-icon: url("data:image/svg+xml;utf8,%3Csvg viewBox='0 0 24 24'%3E%3Cpath d='M5 20h14v-2H5z'/%3E%3C/svg%3E");
            -webkit-mask: var(--un-icon) no-repeat;
            mask: var(--un-icon) no-repeat;
            background-color: currentColor;
            -webkit-mask-size: 100% 100%;
            mask-size: 100% 100%;
        }
        .cleared { mask: none; }
    )CSS", R"HTML(
        <span id="icon" class="i-mdi:download"><span id="child"></span></span>
        <span id="none" class="i-mdi:download cleared"></span>
    )HTML");
    const auto* icon_entry = s["icon"].custom_props ? s["icon"].custom_props->find_local("-brwsr-mask-image") : nullptr;
    CHECK(icon_entry != nullptr && !icon_entry->removed && icon_entry->kv.second.rfind("data:image/svg+xml", 0) == 0);
    const auto* size_entry = s["icon"].custom_props ? s["icon"].custom_props->find_local("-brwsr-mask-size") : nullptr;
    CHECK(size_entry != nullptr && !size_entry->removed && size_entry->kv.second == "100% 100%");
    const auto* child_entry = s["child"].custom_props ? s["child"].custom_props->find_local("-brwsr-mask-image") : nullptr;
    CHECK(child_entry == nullptr || child_entry->removed);
    const auto* none_entry = s["none"].custom_props ? s["none"].custom_props->find_local("-brwsr-mask-image") : nullptr;
    CHECK(none_entry == nullptr || none_entry->removed);
}

} // namespace

void run_css_tests() {
    test_an_plus_b_range();
    test_condition_grammar();
    test_parser_recursion();
    test_nesting_selector();
    test_nesting_in_shadow_host();
    test_deep_dom();
    test_custom_properties();
    test_expansion_budget();
    test_grid_repeat();
    test_stylesheet_base_url_and_imports();
    test_border_shorthands_multivalue();
    test_css_wide_keywords_and_color_inherit();
    test_css_mask_non_inheriting();
}
