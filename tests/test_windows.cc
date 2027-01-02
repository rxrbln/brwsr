// What belongs to each window: the kinds of all that a frame of the same origin sees, gets and catches
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "js/js_engine.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <string_view>

void record_test_result(bool condition, const char* file, int line, const char* expr);

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

namespace {

// Walks over the globals of a window: every function and prototype chain ends in the built-in objects of that window.
// Gives the globals for which that is not so
constexpr const char* kWalk = R"JS((() => { const bad = new Set, P = Object.getPrototypeOf, seen = new Set;
const walk = (o, at, depth) => { if (o === null || typeof o !== 'object' && typeof o !== 'function' || seen.has(o)) return; seen.add(o);
  if (!(o instanceof Object) && o !== Object.prototype && P(o) !== null) bad.add(at); if (typeof o === 'function' && !(o instanceof Function) && o !== Function.prototype) bad.add(at);
  if (depth > 3) return; for (const k of Reflect.ownKeys(o)) { let d; try { d = Object.getOwnPropertyDescriptor(o, k); } catch (e) { continue; } if (!d) continue;
    const n = at + '.' + String(k); for (const m of ['get', 'set', 'value']) { const v = d[m]; if (typeof v === 'function' || (v && typeof v === 'object' && m === 'value')) { if (v === parent || v === top || v === window || v === document) continue; walk(v, n, depth + 1); } } } };
for (const k of Object.getOwnPropertyNames(window)) { if (['parent', 'top', 'frameElement', 'window', 'self', 'frames', 'globalThis', 'opener'].includes(k)) continue; let v; try { v = window[k]; } catch (e) { continue; } walk(v, k, 0); }
return [seen.size, bad.size, [...new Set([...bad].map(n => n.split('.')[0]))].sort().join()]; })())JS";

// Each line names what was asked and the window whose built-in objects it is made of
constexpr const char* kOperations = R"JS(var out = [], done = false;
(async () => {
const f = document.querySelector('iframe'), w = f.contentWindow, d = w.document, run = (text) => w.eval(text);
const kind = (o) => { const of = (g) => { for (const c of ['Node', 'Event', 'DOMException', 'Error', 'Promise', 'Array', 'Function', 'Object']) if (o instanceof g[c]) return c; }; const a = of(w), b = of(window); return a && a === b ? 'both' : a ? 'frame' : b ? 'page' : typeof o; };
const say = (name, o) => out.push(name + ' ' + kind(o)), thrown = (g) => { try { g(); } catch (e) { return e; } }, fails = async (p) => { try { await p; } catch (e) { return e; } };
// What functions of the frame give back
for (const text of ['fetch', 'setTimeout', 'addEventListener', 'document.addEventListener', 'new URL("a:b")', 'new URL("a:b").searchParams', 'new Blob([])', 'new Blob([]).text()', 'new Blob([]).stream()', 'new Response("")', 'new Response("").json()', 'new Headers', 'new FormData',
  'new AbortController().signal', 'AbortSignal.abort().reason', 'new Event("x")', 'new Event("x").composedPath()', 'new MessageChannel().port1', 'new TextEncoder().encode("a")', 'structuredClone([1])', 'structuredClone({})', 'structuredClone(new Date)', 'performance', 'performance.getEntries()',
  'performance.mark("m")', 'navigator', 'navigator.languages', 'crypto', 'crypto.getRandomValues(new Uint8Array(1))', 'location', 'history', 'screen', 'localStorage', 'customElements', 'customElements.whenDefined("a-b")', 'document', 'document.body', 'document.body.childNodes',
  'document.querySelectorAll("p")', 'document.body.attributes', 'document.body.classList', 'document.body.style', 'document.body.dataset', 'document.body.getBoundingClientRect()', 'document.body.getAnimations()', 'getComputedStyle(document.body)', 'document.createRange()', 'getSelection()', 'matchMedia("all")',
  'document.styleSheets', 'document.fonts', 'document.fonts.ready', 'document.createElement("canvas").getContext("2d")', 'document.createEvent("Event")', 'document.implementation', 'new DOMParser().parseFromString("a", "text/html")', 'new XMLHttpRequest', 'new MutationObserver(() => 0).takeRecords()', 'indexedDB', 'new ReadableStream',
  'WebAssembly', 'new WebAssembly.Memory({ initial: 1 })', 'new WebAssembly.Memory({ initial: 1 }).buffer', 'new WebAssembly.Table({ element: "anyfunc", initial: 1 })', 'WebAssembly.compile(new Uint8Array(8)).catch(() => 0)'])
  say(text, thrown(() => run(text)) || run(text));
// What they throw
for (const text of ['new URL("")', 'atob("*")', 'document.createElement("1")', 'document.body.appendChild(null)', 'document.querySelector("")', 'structuredClone(() => 0)', 'new WebAssembly.Module(new Uint8Array(3))', 'new Event', 'URL()', 'document.body.removeChild(document.head)', 'localStorage.setItem()']) say('throws ' + text, thrown(() => run(text)));
for (const text of ['fetch("http://")', 'new Response("x").json()', 'document.createElement("img").decode()', 'WebAssembly.compile(new Uint8Array(3))', 'customElements.whenDefined("1")']) say('rejects ' + text, await fails(run(text)));
// In callbacks
run('var got = {}, step = (n) => (v) => { got[n] = v; got[n + " here"] = [].concat(1); }; setTimeout(() => step("timer")(new Response("").text())); queueMicrotask(() => step("microtask")(new URL("a:b"))); requestAnimationFrame(() => step("animation frame")(document.createElement("i"))); document.body.addEventListener("click", step("event")); document.body.click(); addEventListener("message", step("message")); postMessage([1], "*"); new MutationObserver(step("records")).observe(document.body, { childList: true }); document.body.append("x"); new Promise(r => r([1])).then(step("job")); new ResizeObserver(step("sizes")).observe(document.body);');
run('{ const b = new Uint8Array([0,97,115,109,1,0,0,0,1,4,1,96,0,0,2,7,1,1,109,1,102,0,0,3,2,1,0,7,5,1,1,103,0,1,10,6,1,4,0,16,0,11]); WebAssembly.instantiate(b, { m: { f: () => step("wasm import")(new URL("a:b")) } }).then(r => { got["wasm result"] = r; got["wasm export"] = r.instance.exports.g; r.instance.exports.g(); }); }');
await new Promise(r => setTimeout(r, 300));
const got = run('got'); for (const n of ['timer', 'microtask', 'animation frame', 'event', 'message', 'records', 'job', 'sizes', 'wasm import']) say('in ' + n, got[n]), say('in ' + n + ' here', got[n + ' here']); say('message data', got.message && got.message.data); for (const n of ['wasm result', 'wasm export']) say(n, got[n]);
// From one window to the other
const made = document.createElement('i'); d.body.append(made); say('made by the page, appended', made); say('adopted', d.adoptNode(document.createElement('u'))); say('imported', d.importNode(document.createElement('u'), true));
say('page method for frame', Document.prototype.createElement.call(d, 'q')); say('page query for frame', document.querySelectorAll.call(d, 'p')); say('page fetch for frame', fetch.call(w, 'data:,x')); say('page error for frame', thrown(() => Node.prototype.appendChild.call(d.body, null))); say('page DOMException for frame', thrown(() => document.createElement.call(d, '1')));
say('frame method for page', d.createElement.call(document, 'q')); say('frame error for page', thrown(() => d.body.appendChild.call(document.body, null))); let e; d.body.onclick = (x) => e = x; d.body.click(); say('frame event for page', e);
const a = new FormData; a.append('k', new w.Blob(['hi'])); out.push('blob across ' + await new Response(new w.Blob(['hi'])).text() + ' ' + (a.get('k') instanceof File) + ' ' + new w.Response(new Blob(['ho'])).constructor.name); out.push('url across ' + new Request(new w.URL('http://a/')).url + ' ' + new w.Headers(new Headers({ a: 'b' })).get('a')); { const c = new w.AbortController; let n = 0; document.body.addEventListener('ping', () => n++, { signal: c.signal }); document.body.dispatchEvent(new w.Event('ping')); c.abort(); document.body.dispatchEvent(new w.Event('ping')); out.push('signal across ' + n); }
run('function thrownHere() { try { atob("*"); } catch (e) { return e; } }'); const late = run('(() => [document.createElement("b"), new URL("a:b"), new Event("x"), thrownHere()])'); f.remove(); late().forEach((o, i) => say('removed ' + i, o));
out.push('end'); done = true;
})().catch((e) => { out.push('broken ' + e + ' ' + e.stack); done = true; });)JS";

// Chromium's answers other than "frame"
const std::map<std::string, std::string> kNotOfFrame = {
    {"made by the page, appended", "page"},
    {"adopted", "page"},
    {"page error for frame", "page"},
    {"page DOMException for frame", "page"},
    {"frame method for page", "page"},
    {"blob across hi true", "Response"},
    {"url across http://a/", "b"},
    {"signal across", "1"},
    {"end", ""},
};

// Still wrong here (TODO.md): who corrects one takes it out
const std::set<std::string> kOpen = {
    "fetch", "setTimeout", "addEventListener", "document.addEventListener", "new URL(\"a:b\")", "new URL(\"a:b\").searchParams", "new Blob([])",
    "new Blob([]).text()", "new Blob([]).stream()", "new Response(\"\")", "new Response(\"\").json()", "new Headers", "new FormData",
    "new AbortController().signal", "AbortSignal.abort().reason", "new Event(\"x\")", "new MessageChannel().port1", "new TextEncoder().encode(\"a\")",
    "performance", "performance.getEntries()", "performance.mark(\"m\")", "navigator", "navigator.languages", "crypto", "location", "history",
    "screen", "localStorage", "customElements", "customElements.whenDefined(\"a-b\")", "document", "document.body", "document.body.childNodes",
    "document.querySelectorAll(\"p\")", "document.body.attributes", "document.body.classList", "document.body.style", "document.body.dataset",
    "document.body.getBoundingClientRect()", "getComputedStyle(document.body)", "document.createRange()", "getSelection()", "matchMedia(\"all\")",
    "document.styleSheets", "document.fonts", "document.fonts.ready", "document.createElement(\"canvas\").getContext(\"2d\")",
    "document.createEvent(\"Event\")", "document.implementation", "new DOMParser().parseFromString(\"a\", \"text/html\")", "new XMLHttpRequest",
    "indexedDB", "new ReadableStream", "WebAssembly", "new WebAssembly.Memory({ initial: 1 })",
    "new WebAssembly.Table({ element: \"anyfunc\", initial: 1 })", "throws new URL(\"\")", "throws atob(\"*\")",
    "throws document.createElement(\"1\")", "throws new WebAssembly.Module(new Uint8Array(3))", "throws new Event", "throws URL()",
    "throws localStorage.setItem()", "rejects fetch(\"http://\")", "rejects new Response(\"x\").json()",
    "rejects document.createElement(\"img\").decode()", "rejects WebAssembly.compile(new Uint8Array(3))", "rejects customElements.whenDefined(\"1\")",
    "in timer", "in microtask", "in animation frame", "in event", "in message", "in sizes", "in wasm import", "made by the page, appended", "adopted",
    "imported", "page method for frame", "page query for frame", "page fetch for frame", "page DOMException for frame", "frame method for page",
    "frame error for page", "frame event for page", "removed 0", "removed 1", "removed 2", "removed 3",
};
// Number of wrong objects and their globals; in Chromium "0 "
constexpr const char* kOpenWalk = "60 addEventListener,blur,cancelAnimationFrame,clearInterval,clearTimeout,close,console,customElements,dispatchEvent,document,fetch,focus,history,location,performance,postMessage,queueMicrotask,removeEventListener,requestAnimationFrame,scroll,scrollBy,scrollTo,setInterval,setTimeout";
constexpr int kOpenShared = 327; // interfaces and functions that are the same in both windows

// What each window has for itself
constexpr const char* kState = R"JS(var out = [], done = false;
(async () => {
const f = document.querySelector('iframe'), w = f.contentWindow, d = w.document, run = (text) => w.eval(text), say = (name, v) => out.push(name + ' ' + String(v).replace(/ /g, '_')), wait = (ms) => new Promise(r => setTimeout(r, ms));
// What is of one window only
customElements.define('x-one', class extends HTMLElement {}); run('customElements.define("x-one", class extends HTMLElement {})'); say('registry', [customElements === w.customElements, customElements.get('x-one') === w.customElements.get('x-one'), run('document.createElement("x-one")') instanceof w.customElements.get('x-one'), document.createElement('x-one') instanceof customElements.get('x-one')]);
say('location', [location === w.location, w.location.href, run('location') === w.location, location.href === w.location.href]); say('document', [run('document') === d, run('document') === document, document.defaultView === window, d.defaultView === w]);
const before = history.state; run('history.replaceState({ a: 1 }, "")'); say('history', [history === w.history, JSON.stringify(w.history.state), history.state === before]); say('navigator', [navigator === w.navigator, navigator.userAgent === w.navigator.userAgent, run('navigator instanceof Navigator')]);
say('performance', [performance === w.performance, performance.timeOrigin < w.performance.timeOrigin, performance.now() > run('performance.now()')]); run('performance.mark("mine")'); say('marks', [performance.getEntriesByName('mine').length, w.performance.getEntriesByName('mine').length]);
say('screen', [screen === w.screen, screen.width === w.screen.width]); say('crypto', crypto === w.crypto); say('storage', [localStorage === w.localStorage, (localStorage.setItem('k', 'v'), run('localStorage.getItem("k")')), (sessionStorage.setItem('s', 't'), w.sessionStorage.getItem('s'))]);
const log = []; onresize = () => log.push('page'); run('onresize = function () { parent.log2 = [this === window, parent !== window]; }'); w.dispatchEvent(new w.Event('resize')); say('handlers', [log, log2, typeof onresize, onresize === w.onresize]); onresize = null;
const seen = []; addEventListener('ping', () => seen.push('page')); w.addEventListener('ping', function (e) { seen.push(this === w, e.target === w); }); w.dispatchEvent(new w.Event('ping')); dispatchEvent(new Event('ping')); say('listeners', seen);
run('var mine = 1, t0 = setTimeout(() => 0, 1e6), t1 = setTimeout("mine = this === window && mine + 1", 1)'); await wait(50); say('timers', [run('mine'), run('typeof t0'), run('(() => { let n = 0; const id = setInterval(() => n++, 1); clearInterval(id); return n; })()')]);
let ticks = 0; w.tick = () => ticks++; run('setInterval(tick, 5); requestAnimationFrame(function again() { tick(); requestAnimationFrame(again); })'); await wait(100); const some = ticks > 2, W = { fetch: w.fetch, URL: w.URL };
say('names', [run('typeof out'), 'mine' in window, run('"out" in window'), run('Object.getOwnPropertyNames(window).includes("URL")'), run('"URL" in window'), run('"fetch" in window')]);
const at = (o, k) => { const x = Object.getOwnPropertyDescriptor(o, k); return x ? [x.writable, x.enumerable, x.configurable, !!x.get] : 'none'; }; say('attributes', [at(w, 'URL'), at(w, 'fetch'), at(w, 'Array'), at(w, 'Node'), at(w, 'document')].join(';'));
URL.prototype.added = 1; Node.prototype.added = 1; Array.prototype.added = 1; say('additions', [run('"added" in new URL("a:b")'), run('"added" in document.body'), run('"added" in []'), run('"added" in new Response("").headers')]); delete URL.prototype.added; delete Node.prototype.added; delete Array.prototype.added;
run('fetch = 1; URL.prototype.mine = 1; Element.prototype.append = null'); say('changes', [typeof fetch, 'mine' in URL.prototype, typeof document.body.append, typeof run('document.body').append, typeof run('document.body').appendChild]);
say('Notification', [run('Notification.permission') === Notification.permission, run('Notification') === Notification]); say('cookie', [(document.cookie = 'a=b', d.cookie === document.cookie)]); say('active', [document.activeElement === document.body, d.activeElement === d.body, d.hasFocus === document.hasFocus]);
const sel = getSelection(), other = run('getSelection()'); say('selection', [sel === other, other === d.getSelection()]); say('visible', [d.visibilityState, run('innerWidth') === f.clientWidth, run('frameElement') === f, run('parent') === window, run('top') === window, run('window === self && self === globalThis && globalThis === frames')]);
f.remove(); await wait(30); const then = ticks; await wait(60); say('timers end', [some, ticks === then]); say('after removal', [typeof W.fetch, new W.URL('a:b').href, w.parent, w.document === d]);
out.push('end'); done = true;
})().catch((e) => { out.push('broken ' + e + ' ' + e.stack); done = true; });)JS";
const std::map<std::string, std::string> kStateOfChromium = {
    {"registry", "false,false,true,true"},
    {"location", "false,about:srcdoc,true,false"},
    {"document", "true,false,true,true"},
    {"history", "false,{\"a\":1},true"},
    {"navigator", "false,true,true"},
    {"performance", "false,true,true"},
    {"marks", "0,1"},
    {"screen", "false,true"},
    {"crypto", "false"},
    {"storage", "false,v,t"},
    {"handlers", ",true,true,function,false"},
    {"listeners", "true,true,page"},
    {"timers", "2,number,0"},
    {"names", "undefined,false,false,true,true,true"},
    {"attributes", "true,false,true,false;true,true,true,false;true,false,true,false;true,false,true,false;,true,false,true"},
    {"additions", "false,false,false,false"},
    {"changes", "function,false,function,object,function"},
    {"Notification", "true,false"},
    {"cookie", "true"},
    {"active", "true,true,false"},
    {"selection", "false,true"},
    {"visible", "visible,true,true,true,true,true"},
    {"timers end", "true,true"},
    {"after removal", "function,a:b,,true"},
    {"end", ""},
};
const std::set<std::string> kOpenState = {
    "navigator", "screen", "crypto", "storage", "names", "attributes", "additions", "changes", "Notification", "active",
};

std::string eval(brwsr::Browser& browser, const std::string& code) {
    std::string res, err;
    return browser.js_engine().eval(code, &res, &err) ? res : "error: " + err;
}

// Runs the script and compares its lines. Names without an answer have to give `usual`
void compare(const char* script, const std::map<std::string, std::string>& answers, const std::string& usual, std::set<std::string> open) {
    brwsr::Browser browser(800, 600, true);
    browser.load_html("<!doctype html><body><iframe srcdoc=\"<p>x</p>\"></iframe></body>", brwsr::Url::parse("http://127.0.0.1:1/page"));
    for (int i = 0; i < 6; ++i) browser.tick_frame(true, 0.016f);
    eval(browser, script);
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (eval(browser, "done") != "true" && std::chrono::steady_clock::now() < end) browser.tick_frame(true, 0.016f);
    const std::string all = eval(browser, "out.join('\\n')");
    for (size_t at = 0, next; at < all.size(); at = next + 1) {
        next = std::min(all.find('\n', at), all.size());
        const std::string line = all.substr(at, next - at);
        const size_t cut = line.rfind(' ');
        const std::string name = line.substr(0, cut), got = cut == std::string::npos ? "" : line.substr(cut + 1);
        const auto answer = answers.find(name);
        const bool right = got == (answer == answers.end() ? usual : answer->second);
        const bool known = open.erase(name) > 0;
        if (right == known) std::printf("  %s: %s\n", known ? "right now, take it out of the open ones" : "wrong", line.c_str());
        CHECK(right != known);
    }
    CHECK(open.empty());
    CHECK(all.ends_with("\nend"));
}

void test_kinds_of_windows() {
    brwsr::Browser browser(800, 600, true);
    browser.load_html("<!doctype html><body><iframe srcdoc=\"<p>x</p>\"></iframe></body>", brwsr::Url::parse("http://127.0.0.1:1/page"));
    for (int i = 0; i < 6; ++i) browser.tick_frame(true, 0.016f);
    const std::string frame = "document.querySelector('iframe').contentWindow";
    const std::string wrong = eval(browser, frame + ".eval(`" + kWalk + "`).join(' ')");
    CHECK(wrong.ends_with(kOpenWalk));
    if (!wrong.ends_with(kOpenWalk)) std::printf("  of other windows: %s\n", wrong.c_str());
    const int shared = std::atoi(eval(browser, "(w => Object.getOwnPropertyNames(window).filter(k => { try { return typeof window[k] === 'function' && w[k] === window[k]; } catch (e) { return false; } }).length)(" + frame + ")").c_str());
    if (shared != kOpenShared) std::printf("  shared: %d\n", shared);
    CHECK(shared <= kOpenShared);
}

} // namespace

void run_window_tests() {
    test_kinds_of_windows();
    compare(kOperations, kNotOfFrame, "frame", kOpen);
    compare(kState, kStateOfChromium, "", kOpenState);
}
