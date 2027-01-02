// Pages that nobody sees, and tabs that keep their documents
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "html/dom.h"
#include "js/js_engine.h"

#include <cstdio>
#include <string>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_tab_tests();

namespace {

using namespace brwsr;

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

struct Shown {
    Browser b{400, 300, true};

    void load(const std::string& html) {
        b.load_html(html, Url::parse("https://example.com/a"));
        turn();
    }
    void turn(int n = 6) { for (int i = 0; i < n; ++i) b.tick_frame(true, 0.016f); }
    bool says(const std::string& code, const std::string& want) {
        std::string got, err;
        b.js_engine().eval(code, &got, &err);
        if (!err.empty()) got += "! " + err;
        if (got != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", got.c_str(), want.c_str());
        return got == want;
    }
};

// HTML 6.2; the entries as in Chromium, where all documents have the new state at the first event
void test_visibility() {
    Shown p;
    p.load("<body><iframe id=f srcdoc='<body>x</body>'></iframe><script>var log = [], frames_run = 0;"
           "const note = (name, d) => d.addEventListener('visibilitychange', (e) => log.push(name + d.visibilityState + d.hidden + e.bubbles + e.cancelable + document.hidden));"
           "const run = () => { ++frames_run; requestAnimationFrame(run); }; run();"
           "onload = () => { note('page:', document); note('frame:', f.contentDocument); }; addEventListener('visibilitychange', () => log.push('window'));</script>");
    const std::string entries = "performance.getEntriesByType('visibility-state').map((e) => [e.name, e.startTime > 0, e.duration, e instanceof VisibilityStateEntry].join()).join('|')";
    CHECK(p.says("document.visibilityState + f.contentDocument.hidden + (frames_run > 1)", "visiblefalsetrue") && p.says(entries, "visible,false,0,true"));
    p.b.set_hidden(true);
    p.b.set_hidden(true); // no change
    CHECK(p.says("log.join()", "page:hiddentruetruefalsetrue,window,frame:hiddentruetruefalsetrue") && p.says(entries, "visible,false,0,true|hidden,true,0,true"));

    // No frames are drawn, timers and messages go on
    p.b.js_engine().eval("log = []; var n = frames_run, seen = 0; new IntersectionObserver(() => ++seen).observe(f); new ResizeObserver(() => ++seen).observe(f); setTimeout(() => log.push('timer'), 5); f.contentWindow.onmessage = () => log.push('message'); f.contentWindow.postMessage(1, '*')", nullptr, nullptr);
    p.turn(12);
    CHECK(p.says("log.sort().join() + (frames_run - n) + seen", "message,timer00"));
    p.b.set_hidden(false);
    p.turn(12);
    CHECK(p.says("log.slice(2).join() + (frames_run > n) + seen", "page:visiblefalsetruefalsefalse,window,frame:visiblefalsetruefalsefalsetrue2"));

    // A document that comes while nobody looks starts hidden, and leaving it is no change
    p.b.set_hidden(true);
    p.load("<title>x</title><script>document.title = document.visibilityState; document.addEventListener('visibilitychange', () => { document.title = 'told' })</script>");
    CHECK(p.b.document()->title() == "hidden" && p.says(entries, "hidden,false,0,true"));
    p.b.js_engine().eval("localStorage.left = ''; document.addEventListener('visibilitychange', () => { localStorage.left += 'v' }); addEventListener('pagehide', () => { localStorage.left += 'p' })", nullptr, nullptr);
    p.load("<body></body>");
    CHECK(p.says("localStorage.left", "p"));
}

} // namespace

void run_tab_tests() {
    test_visibility();
}
