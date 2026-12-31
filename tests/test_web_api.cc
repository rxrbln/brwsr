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

// In an element like <script> innerHTML is text, whatever it looks like
void test_raw_text_markup() {
    Page p("<html><head></head><body></body></html>");
    p.eval("var code = 'var i=0,a=[1,2];for(;i<a.length;i++){}window.ran=(window.ran||0)+(i>0&&1);//<b>&lt;</b></script >'.replace(' >', '');"
           "var set = (t, v) => { const e = document.createElement(t); e.innerHTML = v; return e; }");
    CHECK(p.expect("var s = set('script', code + '<i>'); [s.childNodes.length, s.text === code + '<i>', s.innerHTML === code + '<i>'].join()", "1,true,true"));
    CHECK(p.expect("['script', 'style', 'xmp', 'iframe', 'noembed', 'noframes'].map(t => { const e = set(t, 'a<b>c</b>&lt;'); return e.childNodes.length + e.textContent + (e.innerHTML === e.textContent); }).join()",
                   "1a<b>c</b>&lt;true,1a<b>c</b>&lt;true,1a<b>c</b>&lt;true,1a<b>c</b>&lt;true,1a<b>c</b>&lt;true,1a<b>c</b>&lt;true"));
    CHECK(p.expect("['title', 'textarea'].map(t => { const e = set(t, 'a<b>c</b>&lt;'); return e.childNodes.length + e.textContent + '|' + e.innerHTML; }).join()",
                   "1a<b>c</b><|a&lt;b&gt;c&lt;/b&gt;&lt;,1a<b>c</b><|a&lt;b&gt;c&lt;/b&gt;&lt;"));
    CHECK(p.expect("s = document.createElement('style'); s.insertAdjacentHTML('beforeend', 'a > b {}<i>'); s.childNodes.length + s.textContent", "1a > b {}<i>"));
    CHECK(p.expect("var d = set('div', '<style>a<b</style><p>x</p>'); [d.childNodes.length, d.firstChild.textContent, d.lastChild.localName].join()", "2,a<b,p"));

    // Such a script runs when it gets into the document
    brwsr::Browser b(200, 100, true);
    CHECK(b.load_html("<body><script>var s = document.createElement('script'); s.innerHTML = 'var i = 0; for (; i<3; i++) {} window.ran = i>2;'; document.body.append(s);</script></body>",
                      brwsr::Url::parse("https://example.com/")));
    std::string res;
    CHECK(b.js_engine().eval("window.ran", &res) && res == "true");
}

// An inline script that a script inserts has run when the insertion returns
void test_immediate_scripts() {
    brwsr::Browser b(400, 300, true);
    CHECK(b.load_html("<body><iframe id=f srcdoc='<p>x'></iframe><script id=outer>var log = [], S = (t) => { const s = document.createElement('script'); s.textContent = t; return s; };"
                      "addEventListener('error', e => { log.push('error ' + e.message.replace(/^Uncaught /, '')); e.preventDefault(); });"
                      "document.body.appendChild(S('log.push(1)')); log.push('a');"
                      "document.head.insertBefore(S('log.push(2, document.currentScript.parentNode.localName)'), null).remove(); log.push(document.currentScript.id);"
                      "Promise.resolve().then(() => log.push('job')); document.body.append(S('Promise.resolve().then(() => log.push(\"inner job\"))'), S('log.push(3)'), S('log.push(4)')); log.push('b');"
                      "const e = document.createElement('script'); document.body.append(e); e.textContent = 'log.push(5)'; e.textContent = 'log.push(\"again\")';"
                      "const h = document.createElement('script'); document.body.append(h); h.innerHTML = 'if (1 < 2) log.push(6)';"
                      "document.body.append(S('throw new Error(\"x\")')); log.push('c');"
                      "const d = document.createElement('div'); d.append(S('log.push(7)')); log.push('d'); document.body.replaceChild(d, h); log.push('e');"
                      "document.body.append(S('document.body.append(S(\"log.push(8)\")); log.push(9)'));"
                      "</script></body>", brwsr::Url::parse("https://example.com/")));
    std::string res;
    CHECK(b.js_engine().eval("log.join()", &res));
    const std::string want = "1,a,2,head,outer,3,4,b,5,6,error x,c,d,7,e,8,9,job,inner job";
    if (res != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", res.c_str(), want.c_str());
    CHECK(res == want);
    for (int i = 0; i < 20; ++i) b.tick_frame(false, 1.0f / 60.0f);
    CHECK(b.js_engine().eval("log = []; { const w = f.contentWindow, s = w.document.createElement('script'); s.textContent = 'parent.log.push(document !== parent.document)'; w.document.body.append(s); } log.join()", &res) && res == "true");

    brwsr::Browser c(400, 300, true);
    CHECK(c.load_html("<meta http-equiv=Content-Security-Policy content=\"script-src 'nonce-n'\"><body><script nonce=n>var log = []; for (const n of ['', 'n']) { const s = document.createElement('script'); s.nonce = n;"
                      "s.textContent = 'log.push(1)'; document.body.append(s); log.push(n + '.'); }</script></body>", brwsr::Url::parse("https://example.com/")));
    CHECK(c.js_engine().eval("log.join()", &res) && res == ".,1,n.");
}

} // namespace

void run_web_api_tests() {
    if (!brwsr::JsEngine().available()) return;
    test_console();
    test_timer_arguments();
    test_raw_text_markup();
    test_immediate_scripts();
}
