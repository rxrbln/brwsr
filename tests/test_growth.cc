// Work that must not grow faster than the page, and the results it has to keep
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"

#include <cstdio>
#include <string>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_growth_tests();

using namespace brwsr;

namespace {

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

struct Page {
    Browser b{400, 300, true};
    explicit Page(const std::string& html) {
        b.load_html("<!doctype html><style>body { margin: 0 }</style>" + html, Url::parse("https://growth.test/"));
        b.update();
    }
    std::string eval(const std::string& js) {
        std::string res, err;
        if (!b.js_engine().eval(js, &res, &err)) res = "error: " + err;
        return res;
    }
    bool expect(const std::string& js, const std::string& want) {
        const std::string got = eval(js);
        if (got != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", got.c_str(), want.c_str());
        return got == want;
    }
};

void test_observed_once() {
    for (const char* type : {"IntersectionObserver", "ResizeObserver"}) {
        Page p("<div id=box></div>");
        size_t asked = 0;
        p.b.js_engine().set_layout_rect_query([&](Node*, float& x, float& y, float& w, float& h, bool) {
            ++asked;
            x = y = 0.0f;
            w = h = 10.0f;
            return true;
        });
        p.eval("var seen = 0, calls = 0; for (let i = 0; i < 300; i++) box.append(document.createElement('p'));"
               "var o = new " + std::string(type) + "(l => { calls++; seen += l.length; }); for (const e of box.children) o.observe(e);");
        CHECK(asked == 300 && p.expect("calls + ' ' + seen", "1 300"));
        // One more: the others are not asked again. Those that went away are not seen.
        p.eval("var [a, b, c] = box.children; o.disconnect(); o.observe(a); o.observe(b); o.unobserve(a); o.observe(c); o.unobserve(c); o.observe(c)");
        CHECK(asked == 302 && p.expect("calls + ' ' + seen", "2 302"));
        p.eval("o.observe(a)");
        CHECK(asked == 303 && p.expect("calls + ' ' + seen", "3 303"));
    }
}

void test_mutation_observers() {
    Page p("<div id=out><p id=in>x</p></div><div id=far></div>");
    p.eval("var log = [], out = document.getElementById('out'), t = document.getElementById('in');"
           "var mo = n => new MutationObserver(l => log.push(n + ':' + l.map(r => r.type[0] + (r.attributeName || '') + (r.oldValue === null ? '' : '=' + r.oldValue)).join()));"
           "var take = () => { const s = log.join(' '); log = []; return s; };"
           "var a = mo('a'), b = mo('b'), c = mo('c'), d = mo('d');");
    // In the order in which the observers were made
    p.eval("d.observe(t, { attributes: true }); c.observe(out, { attributes: true }); b.observe(out, { attributes: true, subtree: true, attributeFilter: ['title'] });"
           "a.observe(out, { attributes: true, subtree: true }); a.observe(t, { attributes: true, attributeOldValue: true });"
           "t.title = '1'; t.lang = '2'; t.title = '3'");
    CHECK(p.expect("take()", "a:atitle,alang,atitle=1 b:atitle,atitle d:atitle,alang,atitle"));
    p.eval("out.title = '4'; far.title = '5'; t.firstChild.data = 'y'; t.append('z')");
    CHECK(p.expect("take()", "a:atitle b:atitle c:atitle"));
    // New options replace the old ones, also those for the subtree
    p.eval("a.observe(out, { childList: true }); b.disconnect(); d.disconnect(); t.lang = '6'; out.append('n'); t.append('m'); out.lang = 'x'");
    CHECK(p.expect("take()", "a:alang=2,c c:alang"));
    p.eval("a.disconnect(); c.disconnect(); t.title = 7; out.append('o')");
    CHECK(p.expect("take()", ""));
    p.eval("a.observe(t, { characterData: true, characterDataOldValue: true, subtree: true }); t.firstChild.data = 'q'; var taken = a.takeRecords().length; t.firstChild.data = 'r'");
    CHECK(p.expect("taken + take()", "1a:c=q"));
    // Several on one target, in any order of leaving
    p.eval("a.disconnect(); b = mo('b'); c = mo('c'); d = mo('d'); for (const o of [d, a, c, b]) o.observe(far, { attributes: true }); a.disconnect(); far.title = 'f1'");
    CHECK(p.expect("take()", "b:atitle c:atitle d:atitle"));
    p.eval("d.disconnect(); a.observe(far, { childList: true }); b.observe(far, { childList: true }); far.title = 'f2'; far.append('1'); c.disconnect(); far.title = 'f3'");
    CHECK(p.expect("take()", "a:c b:c"));
    p.eval("a.disconnect(); b.disconnect(); far.append('2'); far.textContent = ''");
    CHECK(p.expect("take()", ""));
    // Each for its own element
    p.eval("var n = 0; for (let i = 0; i < 300; i++) { const e = document.createElement('i'); far.append(e); new MutationObserver(l => { n += l.length; }).observe(e, { attributes: true }); }"
           "for (const e of far.children) e.title = 'x'");
    CHECK(p.expect("n", "300"));
}

} // namespace

void run_growth_tests() {
    test_observed_once();
    test_mutation_observers();
}
