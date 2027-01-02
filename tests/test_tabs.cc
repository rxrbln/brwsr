// Pages that nobody sees, and tabs that keep their documents
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "file_server.h"
#include "html/dom.h"
#include "js/js_engine.h"

#include <chrono>
#include <cstdio>
#include <functional>
#include <string>
#include <thread>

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
    // Answers of a server take real time
    bool until(const std::function<bool()>& done) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!done() && std::chrono::steady_clock::now() < end) {
            turn(1);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return done();
    }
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

// A tab keeps its document with scripts, fields and place while another one is in front
void test_tabs_live() {
    FileServer server({{"/behind", {"text/html", "<title>Behind</title><script>localStorage.loads = +(localStorage.loads || 0) + 1; var at = document.visibilityState, n = 0; setInterval(() => ++n, 100)</script>"}},
                       {"/none", {"text/html", "", {}, "204 No Content"}}, {"/file", {"text/html", "<title>never</title>"}}});
    Shown p;
    CHECK(p.b.navigate(server.origin + "/behind"));
    p.load("<title>Front</title><body style='height:3000px'><input id=i><script>var n = 0, log = []; setInterval(() => ++n, 20);"
           "document.onvisibilitychange = () => log.push(document.visibilityState); onresize = () => log.push(innerWidth)</script>");
    p.b.js_engine().eval("i.value = 'typed'; i.focus()", nullptr, nullptr);
    p.b.update();
    p.b.set_scroll_y(180.0f);
    const Node* const input = p.b.document()->get_element_by_id("i");

    // Behind: loaded there, without the one in front waiting for it
    CHECK(p.b.new_tab(server.origin + "/behind", false) == 1 && p.b.active_tab_index() == 0 && p.b.tab_label(1) == "127.0.0.1");
    CHECK(p.until([&] { return p.b.tab_label(1) == "Behind"; }) && p.b.document()->title() == "Front");
    p.b.switch_tab(1);
    CHECK(p.says("[at, document.visibilityState, localStorage.loads].join()", "hidden,visible,2"));
    p.b.resize(500, 300);
    p.turn(20);
    p.b.switch_tab(0);
    CHECK(p.b.document()->get_element_by_id("i") == input && p.b.scroll_y() == 180.0f);
    CHECK(p.says("[i.value, document.activeElement === i, n > 10, log].join()", "typed,true,true,hidden,500,visible"));
    p.b.switch_tab(1);
    CHECK(p.says("[localStorage.loads, innerWidth].join()", "2,500"));

    // After ten seconds its timers run together, once a second
    p.b.switch_tab(0);
    p.turn(700);
    p.b.switch_tab(1);
    p.b.js_engine().eval("n = 0", nullptr, nullptr);
    p.b.switch_tab(0);
    p.turn(1250); // 20 s
    p.b.switch_tab(1);
    CHECK(p.says("n > 100 && n < 120", "true"));

    // No document comes with 204
    CHECK(!p.b.navigate(server.origin + "/none") && p.b.document()->title() == "Behind" && p.says("history.length", "1"));

    // Its dialogs are not shown, but the question whether it may be left
    std::string asked;
    p.b.set_dialog_handler([&](const Dialog& d) {
        asked += std::to_string(p.b.active_tab_index()) + (d.kind == Dialog::Kind::Leave ? "leave" : "other");
        return DialogAnswer{d.kind == Dialog::Kind::Leave && asked.size() > 8, false, {}};
    });
    p.b.js_engine().eval("var answer = 0; setTimeout(() => { answer = [confirm(1), prompt(2)].join() }, 50); onbeforeunload = (e) => e.preventDefault(); onpagehide = () => { localStorage.loads = 'left' }", nullptr, nullptr);
    p.b.js_engine().note_user_activation(*p.b.document());
    p.b.switch_tab(0);
    p.turn(100);
    CHECK(asked.empty());
    p.b.close_tab(1);
    CHECK(asked == "1leave" && p.b.tab_count() == 2 && p.says("answer", "false,"));
    p.b.switch_tab(0);
    p.b.close_tab(1);
    CHECK(asked == "1leave1leave" && p.b.tab_count() == 1 && p.b.document()->title() == "Front");
    p.turn();
    CHECK(p.b.navigate(server.origin + "/behind") && p.says("localStorage.loads", "NaN"));
}

} // namespace

void run_tab_tests() {
    test_visibility();
    test_tabs_live();
}
