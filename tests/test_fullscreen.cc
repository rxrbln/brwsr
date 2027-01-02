// Fullscreen API: what fills the window, its events, frames, and how it ends
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "js/js_engine.h"

#include <chrono>
#include <cstdio>
#include <string>
#include <string_view>

void record_test_result(bool condition, const char* file, int line, const char* expr);

namespace {

std::string eval(brwsr::Browser& b, const std::string& code) {
    std::string res, err;
    return b.js_engine().eval(code, &res, &err) ? res : "error: " + err;
}

void ticks(brwsr::Browser& b, int n = 12) { for (int i = 0; i < n; ++i) b.tick_frame(true, 0.016f); }

void is(int line, brwsr::Browser& b, const std::string& code, std::string_view want) {
    const std::string got = eval(b, code);
    record_test_result(got == want, __FILE__, line, code.c_str());
    if (got != want) std::printf("  %s\n  instead of %.*s\n", got.c_str(), static_cast<int>(want.size()), want.data());
}
#define IS(code, want) is(__LINE__, b, code, want)

constexpr std::string_view kPage = R"HTML(<!doctype html><style>body { margin: 8px } #v { width: 200px; height: 100px; margin: 5px; border: 3px solid; transform: rotate(10deg) } #far { height: 3000px }
#v:fullscreen { color: rgb(1, 2, 3) } #clip { width: 50px; height: 50px; overflow: hidden; opacity: .5 }</style>
<div id=clip><div id=v>a</div></div><p id=p>b</p><iframe id=f allow=fullscreen srcdoc="<body style='margin:0'><b id=i>c</b>"></iframe><div id=host></div><div id=far></div>
<script>
const log = [], id = (n) => document.getElementById(n), name = (n) => n === null ? 'null' : n === document ? 'doc' : n.id || n.localName;
for (const type of ['fullscreenchange', 'fullscreenerror', 'webkitfullscreenchange']) addEventListener(type, (e) => log.push(type + ' ' + name(e.target) + ' ' + name(document.fullscreenElement) + ' ' + innerHeight), true);
const take = () => log.splice(0).join('; ');
const box = (e) => { const r = e.getBoundingClientRect(); return [r.x, r.y, r.width, r.height].join(); };
let todo = null;
addEventListener('mousedown', () => { const f = todo; todo = null; if (f) f().then(() => log.push('ok'), (e) => log.push(e.name + ': ' + e.message)); });
</script>)HTML";

// A click makes the page active for some seconds
void click(brwsr::Browser& b, const std::string& todo) {
    eval(b, "todo = () => " + todo + "; 0");
    b.click_at(400, 420);
    ticks(b);
}

void escape(brwsr::Browser& b) {
    brwsr::InputEvent ev;
    ev.type = brwsr::EventType::KeyDown;
    ev.key = brwsr::KeyCode::Escape;
    b.handle_event(ev);
    ticks(b);
}

void in_page() {
    brwsr::Browser b(800, 600, true);
    b.load_html(kPage, brwsr::Url::parse("https://a.test/page"));
    ticks(b, 30);
    IS("id('v').requestFullscreen().catch((e) => log.push(e.name + ': ' + e.message)), 0", "0"); // nobody clicked
    ticks(b);
    IS("take()", "TypeError: Permissions check failed; fullscreenerror v null 600");
    IS("document.fullscreenEnabled + ' ' + document.fullscreenElement", "true null");

    click(b, "id('v').requestFullscreen()");
    IS("take()", "ok; fullscreenchange v v 600");
    IS("box(id('v'))", "0,0,800,600");
    IS("[id('v').matches(':fullscreen'), id('v').matches(':-webkit-full-screen'), getComputedStyle(id('v')).color, document.webkitIsFullScreen, name(document.elementFromPoint(700, 500))].join()", "true,true,rgb(1, 2, 3),true,v");
    IS("getComputedStyle(id('v'), '::backdrop').backgroundColor", "rgb(0, 0, 0)");
    // One more on top of it, and back
    click(b, "id('p').requestFullscreen()");
    IS("take() + [id('v').matches(':fullscreen'), box(id('p'))]", "ok; fullscreenchange p p 600true,0,0,800,600");
    eval(b, "document.exitFullscreen(); 0");
    ticks(b);
    IS("take()", "fullscreenchange p v 600");
    click(b, "id('p').requestFullscreen()");
    eval(b, "take(); 0");
    escape(b); // the user leaves all of it
    IS("take()", "fullscreenchange p null 600");
    IS("box(id('v')) !== '0,0,800,600' && !id('v').matches(':fullscreen')", "true");

    click(b, "id('v').requestFullscreen()");
    eval(b, "take(); document.exitFullscreen().then(() => log.push('left')); 0");
    ticks(b);
    IS("take()", "left; fullscreenchange v null 600");
    IS("document.exitFullscreen().catch((e) => log.push(e.message)), 0", "0");
    ticks(b);
    IS("take()", "Failed to execute 'exitFullscreen' on 'Document': Document not active");

    // An element that goes away
    click(b, "{ const e = document.createElement('section'); e.id = 'new'; document.body.append(e); return e.requestFullscreen(); }");
    click(b, "id('v').requestFullscreen()");
    eval(b, "take(); id('v').remove(); 0");
    ticks(b);
    IS("take()", "fullscreenchange doc new 600");
    eval(b, "document.fullscreenElement.remove(); 0");
    ticks(b);
    IS("take() + ' ' + document.fullscreenElement", "fullscreenchange doc null 600 null");

    // The whole page; in a shadow tree the host is what the page sees
    click(b, "document.documentElement.requestFullscreen()");
    IS("take() + ' ' + document.documentElement.matches(':fullscreen') + ' ' + getComputedStyle(document.documentElement).position", "ok; fullscreenchange html html 600 true static");
    escape(b);
    eval(b, "take(); id('host').attachShadow({ mode: 'open' }).innerHTML = '<i id=in>d</i>'; 0");
    click(b, "id('host').shadowRoot.firstChild.requestFullscreen()");
    IS("take() + ' ' + name(id('host').shadowRoot.fullscreenElement) + ' ' + box(id('host').shadowRoot.firstChild)", "ok; fullscreenchange host host 600 in 0,0,800,600");
    escape(b);
    eval(b, "take(); 0");

    // With the prefix there is no promise and another event
    click(b, "(id('p').webkitRequestFullscreen(), Promise.resolve())");
    IS("take()", "ok; webkitfullscreenchange p p 600");
    eval(b, "document.webkitExitFullscreen(); 0");
    ticks(b);
    IS("take()", "webkitfullscreenchange p null 600");
}

void in_frame() {
    brwsr::Browser b(800, 600, true);
    b.load_html(kPage, brwsr::Url::parse("https://a.test/page"));
    ticks(b, 30);
    eval(b, "const inner = id('f').contentDocument; inner.addEventListener('fullscreenchange', (e) => log.push('in ' + e.target.id + ' ' + inner.fullscreenElement)); 0");
    click(b, "inner.getElementById('i').requestFullscreen()");
    IS("take()", "ok; in i [object HTMLElement]; fullscreenchange f f 600");
    IS("box(id('f')) + ' ' + box(inner.getElementById('i')) + ' ' + getComputedStyle(id('f')).borderTopWidth", "0,0,800,600 0,0,800,600 0px");
    eval(b, "inner.exitFullscreen(); 0");
    ticks(b);
    IS("take() + ' ' + document.fullscreenElement", "in i null; fullscreenchange f null 600 null");
    click(b, "inner.getElementById('i').requestFullscreen()");
    eval(b, "take(); id('f').srcdoc = 'new'; 0"); // another document: nothing is left that fills the window
    ticks(b, 60);
    IS("document.fullscreenElement + ' ' + id('f').matches(':fullscreen')", "null false");
    IS("id('f').allow = \"fullscreen 'none'\", id('f').contentDocument.fullscreenEnabled", "false");
}

// A window: the toolbar goes, and the promise waits for the new size
void in_window() {
    brwsr::Browser b(800, 600, false);
    b.load_html(kPage, brwsr::Url::parse("https://a.test/page"));
    ticks(b, 30);
    const std::string before = eval(b, "innerHeight");
    record_test_result(before != "600" && !b.fills_window(), __FILE__, __LINE__, "the toolbar takes room");
    click(b, "id('v').requestFullscreen()");
    record_test_result(b.fills_window(), __FILE__, __LINE__, "the page fills the window");
    IS("take()", "");
    b.resize(1000, 700);
    ticks(b);
    IS("take() + ' ' + box(id('v'))", "ok; fullscreenchange v v 700 0,0,1000,700");
    escape(b);
    record_test_result(!b.fills_window(), __FILE__, __LINE__, "the toolbar is back");
    b.resize(800, 600);
    ticks(b);
    IS("take() + ' ' + innerHeight", "fullscreenchange v null " + eval(b, "innerHeight") + " " + before);
}

// The button in the controls of a video
void by_button() {
    brwsr::Browser b(800, 600, true);
    b.load_html("<!doctype html><video id=v controls width=300 height=150 style='position:fixed;left:0;top:0'></video><script>const log = []; onfullscreenchange = (e) => log.push(document.fullscreenElement);"
                "addEventListener('fullscreenchange', () => log.push(document.fullscreenElement ? 'in' : 'out'));</script>", brwsr::Url::parse("https://a.test/page"));
    ticks(b, 30);
    b.click_at(300 - 17, 150 - 17);
    ticks(b);
    IS("const r = v.getBoundingClientRect(); log.join() + ' ' + [r.width, r.height]", "in 800,600");
    b.click_at(800 - 17, 600 - 17);
    ticks(b);
    IS("log.join() + ' ' + v.getBoundingClientRect().width", "in,out 300");
}

} // namespace

void run_fullscreen_tests();
void run_fullscreen_tests() {
    in_page();
    in_frame();
    in_window();
    by_button();
}
