// Regression tests for the web APIs that the pages of tests/top100_sites.txt need
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "html/parser.h"
#include "js/js_engine.h"

#include <cstdio>
#include <memory>
#include <string>
#include <vector>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_web_api_tests();

namespace {

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

struct Page {
    std::unique_ptr<brwsr::Document> doc;
    brwsr::JsEngine js;

    explicit Page(const char* html) : doc(brwsr::parse_html(html)) {
        js.set_virtual_time(true);
        js.attach(doc.get(), "https://example.com/app/", 1280, 900);
    }
    std::string eval(const char* code) {
        std::string res, err;
        return js.eval(code, &res, &err) ? res : "error: " + err;
    }
    bool expect(const char* code, const char* want) {
        std::string got = eval(code);
        if (got != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", got.c_str(), want);
        return got == want;
    }
};

void test_console() {
    Page p("<html><body></body></html>");
    CHECK(p.expect("['log','info','warn','error','debug','dirxml','group','groupCollapsed','groupEnd','clear','trace','table','assert','count','countReset','time','timeEnd','timeLog','dir']"
                   ".filter(n => typeof console[n] !== 'function').join()", ""));
    std::vector<std::string> logs;
    p.js.drain_console_logs(logs);
    logs.clear();
    p.eval("console.group('G'); console.info('in'); console.groupEnd(); console.groupEnd(); console.log('out'); (function f() { console.trace('here'); })();"
           "console.table([{ a: 1, b: 2 }, { a: 3, c: 'x' }]); console.table(5)");
    p.js.drain_console_logs(logs);
    CHECK(logs.size() == 6);
    if (logs.size() == 6) {
        CHECK(logs[0] == "[log] G" && logs[1] == "[info]   in" && logs[2] == "[log] out");
        CHECK(logs[3].find("Trace: here\n") != std::string::npos && logs[3].find("at f") != std::string::npos);
        CHECK(logs[4] == "[log] (index) | a | b | c\n0       | 1 | 2 |  \n1       | 3 |   | x");
        CHECK(logs[5] == "[log] 5");
    }
    p.eval("console.log('x'); console.clear()");
    logs.clear();
    p.js.drain_console_logs(logs);
    CHECK(logs.empty());
}

void test_timer_arguments() {
    Page p("<html><body></body></html>");
    CHECK(p.expect("var o = [], id = setTimeout('o.push(this === window)', 0), iv = setInterval(() => {}, 1e6); clearInterval(iv); [typeof id, id > 0, typeof iv, iv !== id].join()", "number,true,number,true"));
    CHECK(p.expect("setTimeout((a, b) => o.push(a + b), 1, 'x', 'y'); setTimeout({ toString() { return 'o.push(1)'; } }, '2'); setTimeout(() => o.push('wraps'), 2 ** 32 + 3);"
                   "setTimeout(() => o.push('late'), 1e7); clearTimeout(setTimeout(() => o.push('cleared'), 0));"
                   "try { setTimeout(); } catch (e) { o.push(e.name); } o.join()", "TypeError"));
    p.js.tick_timers(50.0);
    CHECK(p.expect("o.join()", "TypeError,true,xy,1,wraps"));
    p.eval("var n = 0; iv = setInterval('if (++n === 3) clearInterval(iv)', 10)");
    for (int i = 0; i < 10; ++i) p.js.tick_timers(20.0);
    CHECK(p.expect("n", "3"));

    // The source text of a frame finds the names of the frame
    brwsr::Browser b(200, 100, true);
    CHECK(b.load_html("<script>var here = 'page', got = '';</script><iframe srcdoc=\"<script>var here = 'frame'; setTimeout('parent.got = here', 0)</script>\"></iframe>", brwsr::Url::parse("https://example.com/")));
    std::string res;
    for (int i = 0; i < 20; ++i) b.tick_frame(false, 1.0f / 60.0f);
    CHECK(b.js_engine().eval("got", &res) && res == "frame");
}

} // namespace

void run_web_api_tests() {
    if (!brwsr::JsEngine().available()) return;
    test_console();
    test_timer_arguments();
}
