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

} // namespace

void run_css_tests() {
    test_an_plus_b_range();
    test_condition_grammar();
    test_parser_recursion();
    test_nesting_selector();
    test_nesting_in_shadow_host();
    test_deep_dom();
}
