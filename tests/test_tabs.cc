// Pages that nobody sees, and tabs that keep their documents
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/async_host.h"
#include "browser/browser.h"
#include "file_server.h"
#include "html/dom.h"
#include "js/js_engine.h"
#include "test_dir.h"

#include <chrono>
#include <cstdio>
#include <fstream>
#include <functional>
#include <iterator>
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

// A navigation in front ends its own requests, not those of the tabs behind
void test_requests_of_tabs() {
    FileServer server({{"/slow.svg", {"image/svg+xml", "<svg xmlns='http://www.w3.org/2000/svg' width='7' height='5'/>", "/front"}}, {"/front", {"text/html", "<title>Front</title>"}}});
    Shown p;
    p.b.load_html("<title>Behind</title><body><script>var at = ''; setTimeout(() => { const i = new Image; i.onload = () => at = 'load ' + i.width; i.onerror = () => at = 'error'; i.src = '/slow.svg' }, 1000)</script>", Url::parse(server.origin + "/behind"));
    p.b.new_tab("about:blank", true);
    p.turn(125);
    CHECK(p.b.navigate(server.origin + "/front") && p.b.document()->title() == "Front");
    p.b.switch_tab(0);
    CHECK(p.until([&] { std::string got; p.b.js_engine().eval("at", &got, nullptr); return !got.empty(); }) && p.says("at", "load 7"));
}

// A file that is loaded while the page goes on is asked for with the cookies of the page
void test_background_download() {
    FileServer server({{"/page", {"text/html\r\nSet-Cookie: who=me", "<a id=a href=/request download=got.txt>a</a>"}}});
    const TestDir dir("background_download");
    Browser b(400, 300, false);
    b.set_download_dir(dir.path);
    b.navigate(server.origin + "/page");
    b.js_engine().note_user_activation(*b.document());
    b.page().start_download(Url::parse(server.origin + "/request"), "got.txt");
    std::string got;
    for (const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10); got.find("\r\n\r\n") == std::string::npos && std::chrono::steady_clock::now() < end; std::this_thread::sleep_for(std::chrono::milliseconds(2))) {
        b.tick_frame(true, 0.016f);
        std::ifstream in(dir.path + "/got.txt", std::ios::binary);
        got.assign(std::istreambuf_iterator<char>(in), {});
    }
    CHECK(got.find("who=me") != std::string::npos);
}

// With little memory left the page that was seen longest ago is given up, unless something would be lost
void test_tabs_given_up() {
    FileServer server({{"/one", {"text/html", "<title>One</title><body style='height:3000px'><script>sessionStorage.n = +(sessionStorage.n || 0) + 1</script>"}},
                       {"/form", {"text/html", "<title>Form</title><input id=i autofocus>"}}, {"/first", {"text/html", "<title>First</title>"}}, {"/asks", {"text/html", "<title>Asks</title><script>onbeforeunload = (e) => e.preventDefault()</script>"}}});
    Shown p;
    MemoryState memory{1000, 90};
    p.b.set_memory_check([&] { return memory; });
    CHECK(p.b.navigate(server.origin + "/form"));
    InputEvent typed{};
    typed.type = EventType::TextInput;
    typed.text = "x";
    p.b.handle_event(typed);
    CHECK(p.says("i.value", "x"));
    p.b.new_tab(server.origin + "/asks", true);
    p.b.js_engine().note_user_activation(*p.b.document());
    p.b.new_tab(server.origin + "/first", true);
    CHECK(p.b.navigate(server.origin + "/one") && p.says("[document.wasDiscarded, history.length].join()", "false,2"));
    p.b.update();
    p.b.set_scroll_y(700.0f);
    p.b.new_tab(server.origin + "/first", true);
    p.b.new_tab(server.origin + "/first", true);
    const auto given_up = [&] {
        std::string is;
        for (const TabState& t : p.b.tabs()) is += t.page ? '.' : 'x';
        return is;
    };
    memory.available = 100;
    p.turn(200);
    CHECK(given_up() == ".....");
    memory.available = 99;
    p.turn(70); // one a second
    CHECK(given_up() == "..x..");
    p.turn(200);
    CHECK(given_up() == "..xx." && p.b.tab_label(2) == "One");
    memory.available = 500;
    p.b.switch_tab(2);
    p.turn();
    CHECK(p.b.document()->title() == "One" && p.b.scroll_y() == 700.0f);
    CHECK(p.says("[document.wasDiscarded, sessionStorage.n, history.length, performance.getEntriesByType('navigation')[0].type].join()", "true,2,2,back_forward"));
    p.b.go_back();
    CHECK(p.b.document()->title() == "First" && p.says("document.wasDiscarded", "false"));
}

// The window goes to another tab while a document is on its way; that comes there behind
void test_tabs_of_window() {
    FileServer server({{"/late", {"text/html", "<title>Late</title><script>setInterval(() => document.title = 'Late ' + document.visibilityState, 50)</script>", "/other"}}, {"/other", {"text/html", "<title>Other</title>"}}});
    AsyncBrowserHost host(400, 300);
    const auto shows = [&](const std::string& title, const std::string& tabs, int front) {
        for (const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(20); std::chrono::steady_clock::now() < end; std::this_thread::sleep_for(std::chrono::milliseconds(2))) {
            host.tick_compositor(false, 0.01f);
            const auto s = host.latest_snapshot();
            if (!s || !s->tab_titles || s->loading || s->active_tab != front || !s->title.starts_with(title)) continue;
            std::string names;
            for (const std::string& t : *s->tab_titles) names += t + '|';
            if (names == tabs) return true;
        }
        const auto s = host.latest_snapshot();
        std::fprintf(stderr, "  got:  %s tab %d loading %d\n", s ? s->title.c_str() : "", s ? s->active_tab : -1, s && s->loading);
        if (s && s->tab_titles) for (const std::string& t : *s->tab_titles) std::fprintf(stderr, "  tab %s\n", t.c_str());
        return false;
    };
    const auto key = [&](KeyCode code) {
        InputEvent ev{};
        ev.type = EventType::KeyDown;
        ev.key = code;
        if (code == KeyCode::Tab) ev.ctrl = true; // Ctrl+Tab on every system
        else ev.set_primary(true);
        host.handle_event(ev);
    };
    host.navigate("data:text/html,<title>Start</title>");
    CHECK(shows("Start", "Start|", 0));
    host.navigate(server.origin + "/late");
    key(KeyCode::CharT);
    host.navigate(server.origin + "/other");
    CHECK(shows("Other", "Late hidden|Other|", 1));
    key(KeyCode::Tab);
    CHECK(shows("Late", "Late visible|Other|", 0));
    key(KeyCode::CharW);
    CHECK(shows("Other", "Other|", 0));
    host.shutdown();
}

} // namespace

void run_tab_tests() {
    test_visibility();
    test_tabs_live();
    test_requests_of_tabs();
    test_background_download();
    test_tabs_given_up();
#ifndef BRWSR_KRNL
    test_tabs_of_window();
#endif
}
