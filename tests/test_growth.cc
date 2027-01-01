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

} // namespace

void run_growth_tests() {
    test_observed_once();
}
