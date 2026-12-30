// Regression tests for JS bindings: events, DOM mutation, timing, network and layout reads
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "html/parser.h"
#include "js/js_engine.h"

#include <cstdio>
#include <memory>
#include <string>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_jsrt_tests();

namespace {

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

struct Page {
    std::unique_ptr<brwsr::Document> doc;
    brwsr::JsEngine js;

    explicit Page(const char* html) : doc(brwsr::parse_html(html)) {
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

void test_event_dispatch() {
    Page p("<html><body><div id=a><p id=p><span id=s>x</span></p></div></body></html>");
    CHECK(p.expect("var $ = i => document.getElementById(i), s = $('s'), pp = $('p'); 1", "1"));

    // Capture listeners run first at the target
    CHECK(p.expect("(() => { const o = [], on = (e, n, c) => e.addEventListener('ord', v => o.push(n + v.eventPhase), c);"
                   "on(window, 'w', true); on(pp, 'p', true); on(s, 'b', false); on(s, 'c', true); on(pp, 'q', false);"
                   "s.dispatchEvent(new Event('ord', { bubbles: true })); return o.join(); })()", "w1,p1,c2,b2,q3"));
    CHECK(p.expect("(() => { const o = []; s.addEventListener('st', () => o.push('b'));"
                   "s.addEventListener('st', e => { o.push('c'); e.stopPropagation(); }, true);"
                   "s.dispatchEvent(new Event('st')); return o.join(); })()", "c"));

    // Removed listeners do not run, late ones wait for the next event
    CHECK(p.expect("(() => { const o = [], g = () => o.push('g');"
                   "s.addEventListener('rm', () => { o.push('f'); s.removeEventListener('rm', g);"
                   "  s.addEventListener('rm', () => o.push('late')); });"
                   "s.addEventListener('rm', g); s.dispatchEvent(new Event('rm')); return o.join(); })()", "f"));
    CHECK(p.expect("(() => { let n = 0; s.addEventListener('on', e => { n++; e.stopImmediatePropagation(); }, { once: true });"
                   "s.addEventListener('on', () => { n += 10; }, { once: true });"
                   "for (let i = 0; i < 3; i++) s.dispatchEvent(new Event('on')); return n; })()", "11"));

    // options.signal and options.passive
    CHECK(p.expect("(() => { const o = [], ac = new AbortController(), f = () => o.push('x');"
                   "s.addEventListener('sg', f, { signal: ac.signal }); s.dispatchEvent(new Event('sg')); ac.abort();"
                   "s.dispatchEvent(new Event('sg')); s.addEventListener('sg', f, { signal: ac.signal });"
                   "s.dispatchEvent(new Event('sg')); return o.join(); })()", "x"));
    CHECK(p.expect("(() => { const o = []; s.addEventListener('pv', e => { e.preventDefault(); o.push(e.defaultPrevented); }, { passive: true });"
                   "o.push(s.dispatchEvent(new Event('pv', { cancelable: true })));"
                   "s.addEventListener('pv', e => e.preventDefault());"
                   "o.push(s.dispatchEvent(new Event('pv', { cancelable: true }))); return o.join(); })()", "false,true,false,false"));
    CHECK(p.expect("(() => { const f = e => e.preventDefault(), r = [];"
                   "window.addEventListener('wheel', f); r.push(window.dispatchEvent(new Event('wheel', { cancelable: true })));"
                   "s.addEventListener('wheel', f); r.push(s.dispatchEvent(new Event('wheel', { cancelable: true })));"
                   "return r.join(); })()", "true,false"));

    // EventTargets which are not nodes behave the same
    CHECK(p.expect("(() => { const o = [], t = new EventTarget(), g = () => o.push('g'), ac = new AbortController();"
                   "t.addEventListener('k', () => { o.push('f'); t.removeEventListener('k', g); }); t.addEventListener('k', g);"
                   "t.addEventListener('k', () => { throw new Error('expected'); });"
                   "t.addEventListener('k', { handleEvent() { o.push('h'); } });"
                   "t.addEventListener('k', () => o.push('s'), { signal: ac.signal });"
                   "t.dispatchEvent(new Event('k')); ac.abort(); t.dispatchEvent(new Event('k')); return o.join(); })()",
                   "f,h,s,f,h"));

    CHECK(p.expect("(() => { let n = 0; const f = () => n++, t = new EventTarget(); t.addEventListener('k', f); s.addEventListener('ka', f);"
                   "for (const [e, k] of [[t, 'k'], [s, 'ka']]) { e.addEventListener(k, f, { signal: AbortSignal.abort() }); e.dispatchEvent(new Event(k)); }"
                   "return n; })()", "2"));

    // Nested dispatch has no small depth limit, endless recursion ends in a RangeError
    CHECK(p.expect("(() => { let n = 0; s.addEventListener('deep', () => { if (++n < 60) s.dispatchEvent(new Event('deep')); });"
                   "s.dispatchEvent(new Event('deep')); return n; })()", "60"));
    CHECK(p.expect("(() => { let n = 0, m = ''; const h = e => { m = e.error && e.error.name; e.preventDefault(); };"
                   "window.addEventListener('error', h);"
                   "s.addEventListener('inf', () => { n++; s.dispatchEvent(new Event('inf')); });"
                   "s.dispatchEvent(new Event('inf')); window.removeEventListener('error', h); return m + (n > 60); })()", "RangeErrortrue"));

    // Inline handlers are compiled once per source and follow attribute changes
    CHECK(p.expect("(() => { window.hits = []; s.setAttribute('onfoo', 'hits.push(this.id + event.type)'); pp.setAttribute('onfoo', 'hits.push(this.id + event.type)');"
                   "s.dispatchEvent(new Event('foo', { bubbles: true })); s.setAttribute('onfoo', 'hits.push(2); return false');"
                   "hits.push(s.dispatchEvent(new Event('foo', { cancelable: true }))); return hits.join(); })()", "sfoo,pfoo,2,false"));
    CHECK(p.expect("(() => { s.setAttribute('onclick', 'return false'); const f = s.onclick, e = () => new Event('click', { cancelable: true });"
                   "const r = [f === s.onclick, s.dispatchEvent(e())]; s.onclick = () => false; r.push(s.dispatchEvent(e()));"
                   "s.onclick = null; r.push(s.dispatchEvent(e())); return r.join(); })()", "true,false,false,true"));
    CHECK(p.expect("(() => { let r = ''; s.addEventListener('again', e => { try { s.dispatchEvent(e); } catch (x) { r += x.name; } });"
                   "const e = new Event('again'); s.dispatchEvent(e); s.dispatchEvent(e); return r; })()", "InvalidStateErrorInvalidStateError"));
    CHECK(p.expect("(() => { s.setAttribute('ondblclick', 'window.zz=1;' + 'if(window.nope){f(1,2,\"abc\");g({a:1,b:[1,2,3]});}'.repeat(40));"
                   "const run = n => { const t = performance.now(); for (let i = 0; i < n; i++) s.dispatchEvent(new Event('dblclick')); return performance.now() - t; };"
                   "const first = run(1); return run(200) < first * 100; })()", "true"));
}

} // namespace

void run_jsrt_tests() {
    test_event_dispatch();
}
