// Work that must not grow faster than the page, and the results it has to keep
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <map>
#include <memory>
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

// Processor time of f(n), best of three
template <class F>
double best_ms(int n, F&& f) {
    double ms = 1e30;
    for (int round = 0; round < 3; ++round) {
        const std::clock_t t0 = std::clock();
        f(n);
        ms = std::min(ms, static_cast<double>(std::clock() - t0) * 1000.0 / CLOCKS_PER_SEC);
    }
    return ms;
}

void test_observed_once() {
    for (const char* type : {"IntersectionObserver", "ResizeObserver"}) {
        Page p("<div id=box></div>");
        size_t asked = 0;
        p.b.js_engine().set_observer_handlers({[&](Node&, JsEngine::BoxSizes& out) {
                                                   ++asked;
                                                   out.width = out.height = 10.0f;
                                                   return true;
                                               },
                                               [&](Node&, Node*, const JsEngine::RootMargin (&)[4], JsEngine::Intersection& out) { return ++asked, out.meets = true; }});
        // Resize observers look once more for what the callbacks changed
        const size_t looks = type[0] == 'R' ? 2 : 1;
        const auto frame = [&] {
            asked = 0;
            p.b.update();
            p.b.js_engine().run_observers();
            return asked;
        };
        p.eval("var seen = 0, calls = 0; for (let i = 0; i < 300; i++) box.append(document.createElement('p'));"
               "var o = new " + std::string(type) + "(l => { calls++; seen += l.length; }); for (const e of box.children) o.observe(e);");
        CHECK(frame() == 300 * looks && p.expect("calls + ' ' + seen", "1 300"));
        CHECK(frame() == 0);
        // Those that went away are not seen
        p.eval("var [a, b, c] = box.children; o.disconnect(); o.observe(a); o.observe(b); o.unobserve(a); o.observe(c); o.unobserve(c); o.observe(c)");
        CHECK(frame() == 2 * looks && p.expect("calls + ' ' + seen", "2 302"));
        p.eval("o.observe(b)");
        CHECK(frame() == 0 && p.expect("calls + ' ' + seen", "2 302"));
        p.eval("o.observe(a)");
        CHECK(frame() == 3 * looks && p.expect("calls + ' ' + seen", "3 303"));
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

void test_floats() {
    const std::string place = "[...document.querySelectorAll('.f, .b')].map(e => { const r = e.getBoundingClientRect(); return [r.left, r.top].join(); }).join(' ')";
    Page p("<style>.f { float: left; width: 100px; height: 20px } .r { float: right } .t { height: 50px } .b { overflow: hidden; height: 10px }</style>"
           "<div class='f t'></div><div class='f r'></div><div class='f'></div><div class=f></div><div class='f' style='width: 250px'></div><div class='f r' style='clear: left'></div><div class=b></div>"
           "<div style='margin-top: 100px'><div class=f></div><div class=b style='clear: both'></div></div>");
    CHECK(p.expect(place, "0,0 300,0 100,0 200,0 100,20 300,50 350,20 0,130 0,150"));
    // Lines beside floats, and below when they are too narrow
    Page q("<style>.f { float: left; width: 350px; height: 30px } i { display: inline-block; width: 60px; height: 10px }</style><div class=f></div><div class=f></div><i id=w></i>");
    CHECK(q.expect("w.getBoundingClientRect().left + ' ' + (w.getBoundingClientRect().top >= 60)", "0 true"));
    const auto lay = [](int n) {
        std::string html = "<style>.f { float: left; width: 50px; height: 20px }</style>";
        for (int i = 0; i < n; ++i) html += "<div class=f>x</div>";
        Page page(html);
    };
    CHECK(best_ms(8000, lay) < best_ms(1000, lay) * 24 + 20); // quadratic: 64
}

// The index of named elements lives until one of them comes or goes
void test_window_names() {
    Page p("<div id=box><b id=foo>x</b></div><form id=f><input name=q></form><p id=t>text</p>");
    CHECK(p.expect("const t = document.getElementById('t'), box = document.getElementById('box'), o = [foo.textContent, f.q.name]; t.textContent = 'a'; o.push(foo.localName); box.textContent = 'y'; o.push(typeof foo, window.foo, 'foo' in window);"
                   "box.innerHTML = '<i id=foo></i><i id=foo></i>'; o.push(foo.length); foo[0].remove(); o.push(foo.localName); f.innerHTML = '<input name=r>'; o.push(f.q, f.r.name); foo.id = 'bar'; o.push(typeof foo, bar.localName); o.join()",
                   "x,q,b,undefined,,false,2,i,,r,undefined,i"));
    std::map<int, std::unique_ptr<Page>> pages;
    const auto ask = [&](int n) {
        auto& page = pages[n];
        if (!page) page = std::make_unique<Page>("<p id=t>x</p>");
        if (page->eval("document.getElementById('big') ? 1 : 0") == "0")
            page->eval("const d = document.createElement('div'); d.id = 'big'; d.innerHTML = '<i></i>'.repeat(" + std::to_string(n) + "); document.body.append(d)");
        page->eval("{ const t = document.getElementById('t'); let n = 0; for (let i = 0; i < 400; i++) { t.textContent = 'y' + i; if (window.nothing) n++; } }");
    };
    CHECK(best_ms(32000, ask) < best_ms(2000, ask) * 4 + 5); // once for the whole page in each round: 16
}

void test_dense_grid() {
    Page p("<style>p { margin: 0 } #g { display: grid; grid-template-columns: repeat(3, 10px); grid-auto-rows: 10px; grid-auto-flow: dense } .w { grid-column: span 2 } .e { grid-column: 3 }</style>"
           "<div id=g><p class=w></p><p class=w></p><p></p><p></p><p class=e></p><p class=w></p><p></p><p></p></div>");
    CHECK(p.expect("[...g.children].map(e => { const a = e.getBoundingClientRect(), o = g.getBoundingClientRect(); return (a.left - o.left) / 10 + ',' + (a.top - o.top) / 10; }).join(' ')",
                   "0,0 0,1 2,0 2,1 2,2 0,2 0,3 1,3"));
}

void test_first_match() {
    Page p("<div id=r><p class=a><b class=x id=one></b></p><template><b class=x></b></template><p class=x id=two></p><i id=last class=y></i></div><b class=y id=outside></b>");
    CHECK(p.expect("[r.querySelector('.x').id, r.querySelector('p.x').id, r.querySelector('.y').id, r.querySelector('.none'), document.querySelector('template + .x, .y').id,"
                   "r.firstChild.querySelector('.y'), r.querySelector('i').id].join()", "one,two,last,,two,,last"));
}

// The same text in the document and in a shadow tree: it counts in both
void test_shared_sheet_text() {
    Page p("<style>b { color: rgb(1, 2, 3) }</style><b id=l>l</b><div id=h></div><div id=k></div>");
    p.eval("h.attachShadow({ mode: 'open' }).innerHTML = '<style>b { color: rgb(1, 2, 3) }</style><b>s</b>'; k.attachShadow({ mode: 'open' }).innerHTML = '<style>b { width: 7px; display: block }</style><b>s</b>'");
    p.b.update();
    CHECK(p.expect("[getComputedStyle(l).color, getComputedStyle(l).display, getComputedStyle(h.shadowRoot.querySelector('b')).color, getComputedStyle(k.shadowRoot.querySelector('b')).width].join(' ')",
                   "rgb(1, 2, 3) inline rgb(1, 2, 3) 7px"));
}

// Restyles what changed without a look at the whole document
void test_changed_subtrees() {
    const std::string colors = "[a, b, c, d, e].map(x => getComputedStyle(x).color.replace(/[^0-9,]/g, '')).join(' ')";
    Page p("<style>.r { color: rgb(1, 0, 0) } .g { color: rgb(0, 1, 0) } .r .in { color: rgb(0, 0, 1) }</style>"
           "<div id=a><div id=b><div id=c class=in></div></div></div><div id=d><div id=e></div></div>");
    p.eval("var [a, b, c, d, e] = ['a', 'b', 'c', 'd', 'e'].map(x => document.getElementById(x))");
    // One in the other, in any order
    p.eval("c.className = 'g'; a.className = 'r'; b.className = 'g'");
    CHECK(p.expect(colors, "1,0,0 0,1,0 0,1,0 0,0,0 0,0,0"));
    p.eval("a.className = ''; c.className = 'in'; e.className = 'g'; d.className = 'r'");
    CHECK(p.expect(colors, "0,0,0 0,1,0 0,1,0 1,0,0 0,1,0"));
    // Moved, removed and put back since the change
    p.eval("c.className = 'in'; d.append(c); b.className = ''; b.remove()");
    CHECK(p.expect("getComputedStyle(c).color + getComputedStyle(d).color", "rgb(0, 0, 1)rgb(1, 0, 0)"));
    p.eval("b.className = 'r'; a.append(b); b.append(c)");
    CHECK(p.expect(colors, "0,0,0 1,0,0 0,0,1 1,0,0 0,1,0"));
    p.eval("b.className = 'g'; const doc = new DOMParser().parseFromString('<p>', 'text/html'); doc.body.append(b); getComputedStyle(a).color; a.append(document.adoptNode(b)); b.className = ''; c.className = 'g'");
    CHECK(p.expect(colors, "0,0,0 0,0,0 0,1,0 1,0,0 0,1,0"));
    p.eval("e.className = ''; a.style.display = 'none'; c.className = 'r'; getComputedStyle(d).color; a.style.display = ''; c.className = 'g'");
    CHECK(p.expect(colors, "0,0,0 0,0,0 0,1,0 1,0,0 1,0,0"));

    // What is in a slot follows its host, and a text that is in both kinds of trees counts as long as it is in the document
    Page s("<style id=st>i { color: rgb(9, 9, 9) }</style><i id=l>l</i><div id=h><u id=u>u</u></div>");
    s.eval("h.attachShadow({ mode: 'open' }).innerHTML = '<style>i { color: rgb(9, 9, 9) } .on { color: rgb(5, 5, 5) }</style><style>i { color: rgb(9, 9, 9) }</style><p><slot></slot></p>'");
    const std::string both = "getComputedStyle(l).color + getComputedStyle(u).color";
    CHECK(s.expect(both, "rgb(9, 9, 9)rgb(0, 0, 0)"));
    s.eval("h.shadowRoot.querySelector('p').className = 'on'; u.title = 'x'");
    CHECK(s.expect(both, "rgb(9, 9, 9)rgb(5, 5, 5)"));
    s.eval("st.textContent = ''");
    CHECK(s.expect(both, "rgb(0, 0, 0)rgb(5, 5, 5)"));
    s.eval("l.title = 'x'");
    CHECK(s.expect(both, "rgb(0, 0, 0)rgb(5, 5, 5)"));
    s.eval("st.textContent = 'i { color: rgb(9, 9, 9) }'");
    CHECK(s.expect(both, "rgb(9, 9, 9)rgb(5, 5, 5)"));

    // Hidden by the style sheet of the browser, which a page can override
    Page o("<datalist id=x></datalist><datalist id=y style='display: block; height: 7px'></datalist>");
    CHECK(o.expect("getComputedStyle(x).display + y.offsetHeight", "none7"));

    std::map<int, std::unique_ptr<Page>> pages;
    const auto flush = [&](int n) {
        auto& page = pages[n];
        if (!page) {
            std::string html = "<style>p { margin: 0 }</style>";
            for (int i = 0; i < n; ++i) html += "<p>x</p>";
            page = std::make_unique<Page>(html);
        }
        page->eval("var t = document.querySelector('p'); for (let i = 0; i < 1000; i++) { t.title = i; getComputedStyle(t).color; }");
    };
    CHECK(best_ms(16000, flush) < best_ms(1000, flush) * 6 + 20); // in proportion to the page: 16
}

// A restyle that changes nothing visible is no reason for a layout, whatever the element has
void test_same_styles() {
    for (const char* style : {"position: absolute; clip: rect(0, 0, 0, 0)", "clip-path: inset(1px round 2px)", "clip-path: polygon(0 0, 9px 0, 9px 9px)", "filter: blur(2px) opacity(.5)",
                              "container: box / inline-size", "transform: matrix3d(1,0,0,0,0,1,0,0,0,0,1,0,5,0,0,1)", "transform: rotate(3deg)", "background: linear-gradient(red, blue)",
                              "mask-image: linear-gradient(red, transparent)", "box-shadow: 1px 2px red, 0 0 3px blue", "display: grid; grid-template: 'a b' 10px / 1fr repeat(2, 20px)", "grid-area: a",
                              "font-family: a, b, serif", "border: 1px dashed red; outline: 2px dotted", "width: calc(50% + 3px)", "aspect-ratio: 2 / 1",
                              "scroll-snap-type: y mandatory; overflow: auto", "transition: color 1s; animation: none", "columns: 2; column-rule: 1px solid", "line-clamp: 2; -webkit-line-clamp: 2"}) {
        Page p(std::string("<style>.e { ") + style + " } .e::before { content: url(a.png) 'b' counter(n) } .e::after { content: 'c'; " + style + " }</style><div><p class=e id=e>x<b>y</b></p></div>");
        p.eval("e.offsetWidth; var v = 0");
        const LayoutBox* before = p.b.layout_root(); // a new one is made before the old one goes
        p.eval("for (let i = 0; i < 2; i++) { e.style.setProperty('--other', ++v); e.offsetWidth; }");
        CHECK(p.b.layout_root() == before);
        if (p.b.layout_root() != before) std::fprintf(stderr, "  %s\n", style);
        p.eval("e.style.height = '77px'");
        CHECK(p.expect("getComputedStyle(e).height", "77px") && p.b.layout_root() != before);
    }
}

// Many children: the hit is the topmost one, also after they moved
void test_hits() {
    Page p("<style>p { margin: 0; height: 10px; width: 100px } .up { position: relative; top: -10px } #z { position: relative; z-index: 1; height: 30px; margin-bottom: -20px }"
           "#a { position: absolute; left: 200px; top: 5px; width: 50px; height: 4000px } #f { position: fixed; right: 0; top: 0; width: 20px; height: 20px }"
           "#s { position: sticky; top: 0 } #t { transform: translateX(300px) }</style><div id=box></div>");
    p.eval("const ids = { 40: 'z', 60: 'a', 61: 'f', 90: 's', 120: 't' };"
           "box.innerHTML = Array.from({ length: 300 }, (_, i) => `<p id=${ids[i] || 'p' + i} ${i == 20 ? 'class=up' : ''}>`).join('');"
           "var at = (x, y) => (document.elementFromPoint(x, y) || {}).id || ''");
    CHECK(p.expect("[at(5, 5), at(5, 155), at(5, 195), at(5, 205), at(210, 50), at(210, 3), at(395, 5), at(150, 50)].join()", "p0,p15,p20,box,a,box,f,box"));
    CHECK(p.expect("scrollTo(0, 300); [at(5, 105), at(5, 125), document.elementsFromPoint(5, 125).map(e => e.id || e.tagName).join(' ')].join()", "z,z,z p42 box BODY HTML"));
    CHECK(p.expect("scrollTo(0, 2000); [at(5, 5), at(395, 5), at(5, 15), at(210, 50)].join()", "s,f,p203,a"));
    CHECK(p.expect("scrollTo(0, 1100); at(305, t.getBoundingClientRect().top + 5)", "t"));
    p.eval("scrollTo(0, 0); p7.style.transform = 'translate(300px, 100px)'; a.style.transform = 'translateX(50px)'");
    CHECK(p.expect("[at(305, 175), at(5, 75), at(210, 50), at(260, 50)].join()", "p7,box,box,a"));
    p.eval("p7.style.transform = ''; a.style.transform = ''; a.style.left = '150px'; p3.remove()");
    CHECK(p.expect("[at(305, 175), at(5, 35), at(210, 50), at(160, 50)].join()", "box,p4,box,a"));

    std::map<int, std::unique_ptr<Page>> pages;
    const auto ask = [&](int n) {
        auto& page = pages[n];
        if (!page) {
            std::string html = "<style>p { margin: 0; height: 10px }</style>";
            for (int i = 0; i < n; ++i) html += "<p>x</p>";
            page = std::make_unique<Page>(html);
        }
        page->eval("for (let i = 0; i < 2000; i++) document.elementFromPoint(5, i % 300)");
    };
    CHECK(best_ms(16000, ask) < best_ms(1000, ask) * 6 + 20); // in proportion to the page: 16
}

void test_many_listeners() {
    Page p("<div id=box></div>");
    p.eval("var log = [], f = Array.from({ length: 200 }, (_, i) => () => log.push(i)), take = () => { const s = log.join(); log = []; return s; };"
           "var go = () => { box.dispatchEvent(new Event('go')); return take(); };"
           "for (const g of f) { box.addEventListener('go', g); box.addEventListener('go', g); box.addEventListener('other', g); }");
    CHECK(p.expect("go() === f.map((_, i) => i).join()", "true"));
    // One for each phase, and only the named one goes away
    p.eval("box.addEventListener('go', f[3], true); box.removeEventListener('go', f[3]); box.removeEventListener('go', f[199], true); for (let i = 5; i < 199; i++) box.removeEventListener('go', f[i])");
    CHECK(p.expect("go()", "3,0,1,2,4,199"));
    p.eval("box.addEventListener('go', f[1]); box.removeEventListener('go', f[0]); box.addEventListener('go', f[0])");
    CHECK(p.expect("go()", "3,1,2,4,199,0"));
    // While they run, and by their options
    p.eval("var c = new AbortController(); box.addEventListener('go', f[50], { once: true }); box.addEventListener('go', f[51], { signal: c.signal });"
           "box.addEventListener('go', () => { box.removeEventListener('go', f[52]); box.addEventListener('go', f[53]); }, { once: true }); box.addEventListener('go', f[52])");
    CHECK(p.expect("go()", "3,1,2,4,199,0,50,51"));
    CHECK(p.expect("c.abort(); go()", "3,1,2,4,199,0,53"));
    CHECK(p.expect("box.dispatchEvent(new Event('other')); take().split(',').length", "200"));

    const auto listen = [&](int n) {
        p.eval("var g = Array.from({ length: " + std::to_string(n) + " }, () => () => 1); for (const h of g) window.addEventListener('many', h); for (const h of g) window.removeEventListener('many', h)");
    };
    CHECK(best_ms(16000, listen) < best_ms(2000, listen) * 24 + 20); // quadratic: 64
}

void test_range_offsets() {
    Page p("<div id=box>a<b id=b>b</b><!--c--><i id=i>i</i></div>");
    CHECK(p.expect("var r = document.createRange(), o = () => r.startContainer.nodeName + r.startOffset + r.endContainer.nodeName + r.endOffset; r.selectNode(i); var s = o();"
                   "r.setStartBefore(box.firstChild); r.setEndAfter(b); s + ' ' + o()", "DIV3DIV4 DIV0DIV2"));
    CHECK(p.expect("r.selectNode(b); [r.comparePoint(box, 0), r.comparePoint(b, 0), r.comparePoint(i, 0), r.intersectsNode(i), r.intersectsNode(b.firstChild)].join()", "-1,0,1,false,true"));
    CHECK(p.expect("const h = document.createElement('div').attachShadow({ mode: 'open' }); h.innerHTML = '<u></u><s></s>'; r.selectNode(h.lastChild); o()", "#document-fragment1#document-fragment2"));

    const auto select = [&](int n) {
        p.eval("box.innerHTML = '<p></p>'.repeat(" + std::to_string(n) + "); for (const e of box.children) r.selectNode(e)");
    };
    CHECK(best_ms(16000, select) < best_ms(2000, select) * 24 + 20); // quadratic: 64
}

} // namespace

void run_growth_tests() {
    test_same_styles();
    test_hits();
    test_many_listeners();
    test_range_offsets();
    test_observed_once();
    test_mutation_observers();
    test_floats();
    test_window_names();
    test_dense_grid();
    test_first_match();
    test_shared_sheet_text();
    test_changed_subtrees();
}
