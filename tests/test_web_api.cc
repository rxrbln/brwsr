// Regression tests for the web APIs that the pages of tests/top100_sites.txt need
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "core/defaults.h"
#include "css/rules.h"
#include "html/parser.h"
#include "js/js_engine.h"

#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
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

// Web IDL: the proxy of a function is a function too
void test_proxies_as_callbacks() {
    Page p("<html><body></body></html>");
    CHECK(p.expect("var o = [], P = (name, f = () => {}) => new Proxy(function() { o.push(name + ' ' + [...arguments].map((a) => a && a.type || typeof a)); return f(); }, {});"
                   "setTimeout(P('timeout'), 1, 1); const iv = setInterval(P('interval', () => clearInterval(iv)), 1); setTimeout(new Proxy(P('twice'), {}), 1); requestAnimationFrame(P('frame'));"
                   "document.body.onclick = P('handler', () => false); document.body.addEventListener('click', P('listener')); document.body.addEventListener('click', { handleEvent: P('object') });"
                   "onclick = P('window'); const e = new MouseEvent('click', { bubbles: true, cancelable: true }); document.body.dispatchEvent(e); o.push(e.defaultPrevented);"
                   "const c = new AbortController(); c.signal.onabort = P('attribute'); c.signal.addEventListener('abort', P('target')); c.abort(); o.splice(0).join()",
                   "handler click,listener click,object click,window click,true,attribute abort,target abort"));
    for (int i = 0; i < 5; ++i) p.js.tick_timers(20.0);
    for (int i = 0; i < 3; ++i) { std::this_thread::sleep_for(std::chrono::milliseconds(20)); p.js.run_animation_frame(); }
    CHECK(p.expect("o.sort().join()", "frame number,interval ,timeout number,twice "));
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
    const std::string want = "1,a,2,head,outer,3,4,b,5,6,error Error: x,c,d,7,e,8,9,job,inner job";
    if (res != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", res.c_str(), want.c_str());
    CHECK(res == want);
    for (int i = 0; i < 20; ++i) b.tick_frame(false, 1.0f / 60.0f);
    CHECK(b.js_engine().eval("log = []; { const w = f.contentWindow, s = w.document.createElement('script'); s.textContent = 'parent.log.push(document !== parent.document)'; w.document.body.append(s); } log.join()", &res) && res == "true");

    brwsr::Browser c(400, 300, true);
    CHECK(c.load_html("<meta http-equiv=Content-Security-Policy content=\"script-src 'nonce-n'\"><body><script nonce=n>var log = []; for (const n of ['', 'n']) { const s = document.createElement('script'); s.nonce = n;"
                      "s.textContent = 'log.push(1)'; document.body.append(s); log.push(n + '.'); }</script></body>", brwsr::Url::parse("https://example.com/")));
    CHECK(c.js_engine().eval("log.join()", &res) && res == ".,1,n.");
}

// Every element has the interface that its name and namespace give it, and the attributes of it as properties
void test_element_interfaces() {
    brwsr::Browser b(400, 300, true);
    CHECK(b.load_html("<body><form id=f><label id=l for=i>L</label><input id=i type=number min=1 max=10 step=3 value=1><textarea id=t>hello</textarea><select id=s><option>a<option id=o>b</select></form>"
                      "<svg id=g><path id=p /><foreignObject><div id=fd></div></foreignObject></svg><math id=m><mi id=mi>x</mi></math><div id=v><p id=vp></p></div></body>", brwsr::Url::parse("https://example.com/")));
    const auto same = [&](const char* code, const char* want) {
        std::string res, err;
        if (!b.js_engine().eval(code, &res, &err)) res = err;
        if (res != want) std::fprintf(stderr, "  %s\n  got:  %s\n  want: %s\n", code, res.c_str(), want);
        CHECK(res == want);
    };
    same("var c = (n) => document.createElement(n); [c('li') instanceof HTMLLIElement, c('h2') instanceof HTMLHeadingElement, l instanceof HTMLLabelElement, l instanceof HTMLTableElement,"
         "p instanceof SVGPathElement, p instanceof SVGGeometryElement, g instanceof SVGGraphicsElement, fd instanceof HTMLDivElement, mi instanceof MathMLElement, mi instanceof HTMLElement].join()",
         "true,true,true,false,true,true,true,true,true,false");
    same("[mi.namespaceURI, fd.namespaceURI, p.namespaceURI].map(s => s.slice(-7)).join()", "/MathML,9/xhtml,000/svg");
    // Fixed when an element is made, wherever it goes then
    same("var S = 'http://www.w3.org/2000/svg', ng = document.createElementNS(S, 'g'), na = document.createElement('a'), ns = document.createElementNS(S, 'svg');"
         "ng.innerHTML = '<path/>'; na.tagName; ns.append(ng, na); document.body.append(ns);"
         "[ng instanceof SVGElement, ng.firstChild.namespaceURI === S, na.namespaceURI === S, na instanceof HTMLAnchorElement, ng.cloneNode().namespaceURI === S].join()", "true,true,false,true,true");
    same("var S = 'http://www.w3.org/2000/svg', M = 'http://www.w3.org/1998/Math/MathML'; [document.createElementNS(S, 'circle') instanceof SVGCircleElement, document.createElementNS(S, 'x') instanceof SVGElement,"
         "document.createElementNS(M, 'mfrac') instanceof MathMLElement].join()", "true,true,true");
    // Custom elements made with new, as routers do
    same("class T extends HTMLElement { constructor() { super(); this.x = this.localName; } connectedCallback() { this.on = true; } } customElements.define('t-t', T); var tt = new T; v.append(tt); var got = [tt.x, tt.on, v.lastChild === tt]; tt.remove(); got.join()", "t-t,true,true");
    same("[() => new HTMLElement, () => customElements.define('t-t', class extends HTMLElement {}), () => customElements.define('t-u', T), () => customElements.define('Tx', class extends HTMLElement {}), () => customElements.define('t-v', {})]"
         ".map(f => { try { f(); return 'none'; } catch (e) { return e.name; } }).join()", "TypeError,NotSupportedError,NotSupportedError,SyntaxError,TypeError");
    same("[v, c('table'), p, window, document, navigator, location, new Event('x'), v.classList, v.childNodes, tt].map(o => Object.prototype.toString.call(o).slice(8, -1)).join() + String(v) + HTMLLIElement.name",
         "HTMLDivElement,HTMLTableElement,SVGPathElement,Window,HTMLDocument,Navigator,Location,Event,DOMTokenList,NodeList,HTMLElement[object HTMLDivElement]HTMLLIElement");
    // Token lists
    same("var k = c('link'); k.rel = 'preload x'; [k.relList.length, k.relList[1], k.relList.contains('x'), k.relList === k.relList, k.relList instanceof DOMTokenList, k.classList.length].join()", "2,x,true,true,true,0");
    same("k.relList.add('y', 'x'); k.relList.remove('preload'); k.relList.toggle('z'); k.relList.replace('y', 'w'); k.rel + '|' + k.className + '|' + [...k.relList]", "x w z||x,w,z");
    same("k.relList = 'a b'; k.sizes = '16x16'; k.rel + k.sizes.length + k.relList.supports('modulepreload') + k.relList.supports('nothing')", "a b1truefalse");
    same("try { k.classList.supports('x') } catch (e) { e.name }", "TypeError");
    // Reflection
    same("var a = c('a'); a.ariaLabel = 'n'; a.role = 'tab'; [a.outerHTML, a.ariaHidden, (a.ariaLabel = null, a.outerHTML)].join()", "<a aria-label=\"n\" role=\"tab\"></a>,,<a role=\"tab\"></a>");
    same("var m = c('meta'); m.httpEquiv = 'refresh'; m.name = 'n'; m.media = 'print'; [m.outerHTML, m.httpEquiv].join()", "<meta http-equiv=\"refresh\" name=\"n\" media=\"print\">,refresh");
    same("[i.max, i.step, i.pattern === '', i.maxLength, i.size, t.rows, t.cols, f.enctype, f.noValidate, l.htmlFor, a.spellcheck].join()", "10,3,true,-1,20,2,20,application/x-www-form-urlencoded,false,i,true");
    same("try { i.maxLength = -2 } catch (e) { e.name }", "IndexSizeError");
    // Forms
    same("[l.control === i, i.labels.length, i.valueAsNumber, (i.stepUp(), i.value), (i.stepUp(9), i.value), (i.stepDown(), i.value)].join()", "true,1,1,4,10,7");
    same("var d = c('input'); d.type = 'date'; d.value = '2020-02-28'; d.stepUp(2); [d.value, d.valueAsNumber, d.valueAsDate.getUTCDate()].join()", "2020-03-01,1583020800000,1");
    same("try { var x = c('input'); x.valueAsNumber = 1 } catch (e) { [t.textLength, e.name].join() }", "5,InvalidStateError");
    same("t.setRangeText('ELL', 1, 4, 'end'); [t.value, t.selectionEnd].join()", "hELLo,4");
    same("s.add(new Option('c'), 1); [s.item(1).text, s.namedItem('o') === o, s.options.length].join()", "c,true,3");
    same("var n = 0; f.addEventListener('invalid', () => n++, true); var r = [f.checkValidity()]; i.required = true; i.value = ''; r.push(f.checkValidity(), n, i.checkValidity(), n); r.join()", "true,false,1,false,2");
    // Nodes and events
    same("v.append('a', 'b', '', c('b'), '', 'c'); v.normalize(); v.childNodes.length + v.textContent", "4abc");
    same("var w = document.createTextNode('abc'); w.replaceData(1, 9, 'x'); w.insertData(0, '-'); w.appendData('y'); w.deleteData(1, 1); try { w.deleteData(9, 1) } catch (e) { [w.data, w.substringData(1, 1), e.name].join() }", "-xy,x,IndexSizeError");
    same("var q = [v.checkVisibility(), c('p').checkVisibility()]; v.style.display = 'none'; q.push(vp.checkVisibility()); v.style.display = ''; v.style.opacity = 0; q.push(vp.checkVisibility(), vp.checkVisibility({ checkOpacity: true })); q.join()", "true,false,false,true,false");
    same("var e = new MouseEvent('x', { cancelable: true, bubbles: true, shiftKey: true }), z; vp.addEventListener('x', y => { z = [y.srcElement === vp, y.returnValue, y.cancelBubble]; y.returnValue = false; y.cancelBubble = true; }); v.addEventListener('x', () => z.push('up'));"
         "vp.dispatchEvent(e); [...z, e.defaultPrevented, e.getModifierState('Shift'), e.getModifierState('Alt')].join()", "true,true,false,true,true,false");
}

// Request and Response share the Body of the Fetch Standard
void test_fetch_body() {
    Page p("<html><body></body></html>");
    p.eval("globalThis.out = [];"
           "const say = (n, v) => Promise.resolve(v).then(x => out.push(n + '=' + x), e => out.push(n + '!' + e.name));"
           "const form = new FormData(); form.append('a', '1\\r\\n2'); form.append('q\"', ''); form.append('f', new Blob(['\\u00e4'], { type: 'x/y' }), 'n.txt');"
           "const post = (body, more) => new Request('/r?q', Object.assign({ method: 'post', body }, more));"
           "(async () => {"
           " const j = post('{\"a\":[1]}'), copy = j.clone();"
           " await say('url', j.url + ' ' + j.method + ' ' + j.headers.get('content-type') + ' ' + j.destination + '|' + j.bodyUsed);"
           " await say('json', j.json().then(v => v.a[0])); await say('used', j.bodyUsed); await say('again', j.text()); await say('copy', copy.text());"
           " await say('form', post(form).formData().then(async f => JSON.stringify([f.get('a'), f.get('q\"'), f.get('f').name, f.get('f').type, await f.get('f').text()])));"
           " await say('query', post(new URLSearchParams('x=1&y=%20')).formData().then(f => [...f].join('|')));"
           " await say('noform', post('x').formData());"
           " await say('buffer', post(new Uint8Array([1, 2, 3]).subarray(1)).arrayBuffer().then(b => new Uint8Array(b).join()));"
           " const from = post('moved'), to = new Request(from, { headers: { b: '2', A: '1' } });"
           " await say('moved', to.text().then(t => t + ' ' + from.bodyUsed + ' ' + [...to.headers].join('|')));"
           " const s = new ReadableStream({ start(c) { c.enqueue(new Uint8Array([104])); c.enqueue(new Uint8Array([105])); c.close(); } });"
           " const r = new Response(s), twin = r.clone(); await say('stream', Promise.all([r.text(), twin.text()]));"
           " const half = new Response('ab'); const reader = half.body.getReader(); await reader.read(); reader.releaseLock(); await say('read', half.text());"
           " await say('badjson', new Response('<html>').json()); await say('nobody', new Response().json());"
           " await say('null', [new Response().body, new Request('/').body, new Response('').body === null]);"
           " await say('ctor', [new Response('x').headers.get('content-type'), new Response('x').statusText === '', Response.json([1]).headers.get('content-type'), Response.error().status, Response.redirect('/z').headers.get('location')]);"
           "})()");
    CHECK(p.expect("out.slice(0, 5).join('\\n')", "url=https://example.com/r?q POST text/plain;charset=UTF-8 |false\njson=1\nused=true\nagain!TypeError\ncopy={\"a\":[1]}"));
    CHECK(p.expect("out.slice(5, 9).join('\\n')", "form=[\"1\\r\\n2\",\"\",\"n.txt\",\"x/y\",\"\xc3\xa4\"]\nquery=x,1|y, \nnoform!TypeError\nbuffer=2,3"));
    CHECK(p.expect("out.slice(9, 14).join('\\n')", "moved=moved true a,1|b,2\nstream=hi,hi\nread!TypeError\nbadjson!SyntaxError\nnobody!SyntaxError"));
    CHECK(p.expect("out.slice(14).join('\\n')", "null=,,false\nctor=text/plain;charset=UTF-8,true,application/json,0,https://example.com/z"));
    CHECK(p.expect("[() => new Request('/', { body: 'x' }), () => new Request('http://['), () => new Request('/', { method: 'TRACE' }), () => new Response('x', { status: 204 }),"
                   " () => new Response('', { status: 99 }), () => new Headers({ 'a b': '1' })].map(f => { try { f(); return 'none'; } catch (e) { return e.name; } }).join()",
                   "TypeError,TypeError,TypeError,TypeError,RangeError,TypeError"));
    CHECK(p.expect("const h = new Headers(new Map([['X', ' 1 ']])); h.append('x', '2'); h.append('Set-Cookie', 'a'); h.append('set-cookie', 'b'); [...h].join('|') + h.getSetCookie().length",
                   "set-cookie,a|set-cookie,b|x,1, 22"));
}

// Streams of bytes and their readers with a buffer of the page; the values are those of Chromium
void test_byte_streams() {
    Page p("<html><body></body></html>");
    p.eval((std::string(R"JS(globalThis.out = [];
const say = (n, v) => Promise.resolve(v).then(x => out.push(n + '=' + x), e => out.push(n + '!' + (e && e.name || e)));
const show = (s) => (s.value === undefined ? 'nothing' : s.value.constructor.name + '[' + [...new Uint8Array(s.value.buffer, s.value.byteOffset, s.value.byteLength)] + ']@' + s.value.byteOffset + '/' + s.value.buffer.byteLength) + ' ' + s.done;
const U = (...v) => new Uint8Array(v), into = (T, bytes, at, n) => new T(new ArrayBuffer(bytes), at, n), raised = (f) => { try { f(); return 'none'; } catch (e) { return e.name; } };
const turns = async () => { for (let i = 0; i < 50; i++) await 0; }; // no timers here
const bytes = (more, strategy) => { let c; const s = new ReadableStream({ type: 'bytes', start(x) { c = x; }, ...more }, strategy); return [s, c]; };
(async () => {
  let [s, c] = bytes(), r = s.getReader({ mode: 'byob' });
  const mine = into(Uint8Array, 8, 2, 4), first = r.read(mine);
  await say('moved', [mine.byteLength, mine.buffer.detached, c.byobRequest.view.byteLength, c.byobRequest === c.byobRequest, c.desiredSize, s.locked]);
  c.enqueue(U(1, 2, 3, 4, 5, 6)); await say('read', first.then(show)); await say('rest', r.read(into(Uint8Array, 8)).then(show));
  const wide = r.read(into(Uint32Array, 8)); c.enqueue(U(1, 2, 3)); c.enqueue(U(4, 5)); await say('elements', wide.then(show));
  const least = r.read(into(Uint8Array, 8), { min: 4 }); c.enqueue(U(6)); c.enqueue(U(7, 8, 9)); await say('least', least.then(show));
  const ask = r.read(into(Uint8Array, 4)), q = c.byobRequest; q.view.set([9, 8]); q.respond(2); await say('respond', ask.then(show)); await say('over', [q.view, c.byobRequest, raised(() => q.respond(1))]);
  const other = r.read(into(Uint8Array, 4)), v = c.byobRequest.view; v[0] = 7; c.byobRequest.respondWithNewView(new Uint8Array(v.buffer.transfer(), 0, 1)); await say('view', other.then(show));
  const last = r.read(into(Uint8Array, 4)); c.close(); c.byobRequest.respond(0); await say('end', last.then(show)); await say('closed', r.closed); await say('after', r.read(into(DataView, 4)).then(show));
  await say('empty', r.read(new Uint8Array(0))); await say('much', r.read(into(Uint8Array, 2), { min: 3 })); await say('nothing', r.read());
  [s, c] = bytes({ autoAllocateChunkSize: 4, pull(x) { x.byobRequest.view[0] = 5; x.byobRequest.respond(1); } }); await say('auto', s.getReader().read().then(show));
  [s, c] = bytes(); r = s.getReader(); const open = r.read(), shut = r.closed; r.releaseLock(); await say('released', open); await say('lost', shut); await say('gone', r.read()); await say('free', s.locked);
  c.enqueue(U(1, 2)); r = s.getReader(); await say('next', r.read().then(show));
  const taken = U(1); c.enqueue(taken); await say('given', [taken.byteLength, raised(() => c.enqueue(taken)), raised(() => c.enqueue('x')), c.desiredSize]);
)JS") + R"JS(  [s, c] = bytes(); const [a, b] = s.tee(), ra = a.getReader({ mode: 'byob' }), rb = b.getReader(), pa = ra.read(into(Uint8Array, 3)), pb = rb.read();
  await turns(); c.enqueue(U(1, 2, 3, 4)); await say('tee', Promise.all([pa.then(show), pb.then(show)])); c.close(); await say('teerest', Promise.all([ra.read(into(Uint8Array, 2)).then(show), rb.read().then(show)]));
  [s, c] = bytes(); r = s.getReader({ mode: 'byob' }); const odd = r.read(into(Uint16Array, 4)); c.enqueue(U(1)); await say('within', raised(() => c.close())); await say('odd', odd);
  const plain = new ReadableStream({ start(x) { x.enqueue(1); x.close(); } }), twice = new ReadableStream(); twice.getReader();
  await say('throws', [raised(() => plain.getReader({ mode: 'byob' })), raised(() => plain.getReader({ mode: 'x' })), raised(() => twice.getReader()), raised(() => new ReadableStream({ type: 'bytes' }, { size() {} })),
    raised(() => new ReadableStreamDefaultController()), raised(() => new ReadableStream({ pull: 1 })), raised(() => new ReadableStream({}, { highWaterMark: -1 })), raised(() => new ReadableStream({ start() { throw new SyntaxError(); } }))]);
  await say('names', [new ReadableStream().getReader() instanceof ReadableStreamDefaultReader, new ReadableStreamBYOBReader(bytes()[0]) instanceof ReadableStreamBYOBReader, bytes()[1].constructor.name, String(bytes()[1])]);
  let pulls = 0; const calm = new ReadableStream({ pull(x) { x.enqueue(++pulls); } }, { highWaterMark: 3 }); await turns(); await say('pulls', pulls);
  let why; const stopped = new ReadableStream({ cancel(x) { why = x; } }); r = stopped.getReader(); const waits = r.read(); await r.cancel('enough'); await say('cancel', waits.then(x => [x.done, why])); await say('locked', stopped.cancel());
  const list = async (stream) => { const l = [], d = stream.getReader(); for (let x; !(x = await d.read()).done;) l.push(x.value); return l; };
  const copy = new ReadableStream({ start(x) { x.enqueue('a'); x.close(); } }).pipeThrough(new TransformStream({ transform(x, t) { t.enqueue(x + x); }, flush(t) { t.enqueue('!'); t.terminate(); } })); await say('pipe', list(copy));
  const body = new Response('hello').body.getReader({ mode: 'byob' }); await say('body', body.read(into(Uint8Array, 3)).then(show)); await say('body2', body.read(into(Uint8Array, 3)).then(show)); await say('body3', body.read(into(Uint8Array, 3)).then(show));
  const blob = new Blob(['ab']).stream().getReader({ mode: 'byob' }); await say('blob', blob.read(into(Uint8Array, 3), { min: 3 }).then(show)); await say('blob2', blob.read(into(Uint8Array, 3)).then(show));
  const used = new Response('x'); await used.text(); await say('used', [used.body.locked, used.bodyUsed]);
  out.push('finished');
})().catch(e => out.push('failed ' + e));)JS").c_str());
    const char* const want[] = {
                            "moved=0,true,4,true,0,true",
                            "read=Uint8Array[1,2,3,4]@2/8 false",
                            "rest=Uint8Array[5,6]@0/8 false",
                            "elements=Uint32Array[1,2,3,4]@0/8 false",
                            "least=Uint8Array[5,6,7,8,9]@0/8 false",
                            "respond=Uint8Array[9,8]@0/4 false",
                            "over=,,TypeError",
                            "view=Uint8Array[7]@0/4 false",
                            "end=Uint8Array[]@0/4 true",
                            "closed=undefined",
                            "after=DataView[]@0/4 true",
                            "empty!TypeError",
                            "much!RangeError",
                            "nothing!TypeError",
                            "auto=Uint8Array[5]@0/4 false",
                            "released!TypeError",
                            "lost!TypeError",
                            "gone!TypeError",
                            "free=false",
                            "next=Uint8Array[1,2]@0/2 false",
                            "given=0,TypeError,TypeError,-1",
                            "tee=Uint8Array[1,2,3]@0/3 false,Uint8Array[1,2,3]@0/3 false",
                            "teerest=Uint8Array[4]@0/2 false,Uint8Array[4]@0/1 false",
                            "within=TypeError",
                            "odd!TypeError",
                            "throws=TypeError,TypeError,TypeError,RangeError,TypeError,TypeError,RangeError,SyntaxError",
                            "names=true,true,ReadableByteStreamController,[object ReadableByteStreamController]",
                            "pulls=3",
                            "cancel=true,enough",
                            "locked!TypeError",
                            "pipe=aa,!",
                            "body=Uint8Array[104,101,108]@0/3 false",
                            "body2=Uint8Array[108,111]@0/3 false",
                            "body3=Uint8Array[]@0/3 true",
                            "blob=Uint8Array[97,98]@0/3 true",
                            "blob2=Uint8Array[]@0/3 true",
                            "used=true,true",
                            "finished",
    };
    int at = 0;
    for (const char* line : want) CHECK(p.expect(("out[" + std::to_string(at++) + "]").c_str(), line));
}

// cancel() of a transformer, which Chromium 140 does not have: the order is that of node 26
void test_transform_cancel() {
    Page p("<html><body></body></html>");
    p.eval("var log = []; const note = (n, p) => p.then(() => log.push(n), (e) => log.push(n + ' ' + e));"
           "const make = (more) => new TransformStream({ cancel(r) { log.push('cancel ' + r + arguments.length); }, flush() { log.push('flush'); }, ...more });"
           "(async () => { let t = make(), w = t.writable.getWriter(); note('done', t.readable.cancel('gone')); note('write', w.write(1)); await w.closed.catch((e) => log.push('closed ' + e));"
           "t = make(); let r = t.readable.getReader(); await note('abort', t.writable.abort('off')); await note('read', r.read());"
           "t = make({ cancel() { throw 'bad'; } }); w = t.writable.getWriter(); await note('cancel', t.readable.cancel('x')); await note('closed', w.closed);"
           "t = make(); w = t.writable.getWriter(); r = t.readable.getReader(); await note('close', w.close()); await note('late', r.cancel('y')); log.push('end'); })();");
    for (int i = 0; i < 10; ++i) p.js.tick_timers(1.0);
    CHECK(p.expect("log.join('|')", "cancel gone1|done|write gone|closed gone|cancel off1|abort|read off|cancel bad|closed bad|flush|close|late|end"));
}

// Libraries look for CSS properties with `name in element.style`
void test_style_names() {
    Page p("<html><body><div id='d' style='color: red; --x: 1'></div></body></html>");
    CHECK(p.expect("const s = document.getElementById('d').style, names = ['transform', 'backgroundColor', 'background-color', 'cssFloat', 'float', 'webkitLineClamp', 'WebkitLineClamp', 'cssText', 'setProperty', '0', '--x'];"
                   " names.filter(n => !(n in s)).join() + '|' + names.filter(n => s[n] === undefined).join()", "--x|--x"));
    CHECK(p.expect("['nonsense', 'OTransform', 'msTransform', '7'].map(n => (n in s) + ' ' + s[n]).join()", "false undefined,false undefined,false undefined,false undefined"));
    CHECK(p.expect("s.cssFloat = 'left'; s.float + s.getPropertyValue('float') + s[0]", "leftleftcolor"));
    CHECK(p.expect("const c = getComputedStyle(document.body); ['transform' in c, 'nonsense' in c, c.nonsense, CSS.supports('mask-image', 'none'), CSS.supports('nonsense', '1')].join()", "true,false,,true,false"));
    CHECK(p.expect("try { getComputedStyle({}); } catch (e) { e.name }", "TypeError"));
}

void test_document_members() {
    Page p("<!doctype html><html><body><a name='n'></a><embed></body></html>");
    CHECK(p.expect("[document.scrollingElement === document.documentElement, document.anchors.length, document.embeds.length, document.children[0].localName, document.contentType, document.prerendering].join()",
                   "true,1,1,html,text/html,false"));
    CHECK(p.expect("document.dir = 'rtl'; document.documentElement.getAttribute('dir') + document.dir", "rtlrtl"));
    // :root is the element of any document, as in a feed
    CHECK(p.expect("{ const x = new DOMParser().parseFromString('<feed><entry/><x><entry/></x><entry/></feed>', 'application/xml'), f = document.createDocumentFragment(), e = document.createElement('div'); f.append(e);"
                   "[x.querySelectorAll(':root > entry').length, x.documentElement.matches(':root'), x.querySelector('x').matches(':root'), e.matches(':root'), document.documentElement.matches(':root'), document.body.matches(':root')].join() }",
                   "2,true,false,false,true,false"));
    CHECK(p.expect("const d = document.implementation.createHTMLDocument('x'), x = new DOMParser().parseFromString('<r/>', 'text/xml');"
                   " [d.scrollingElement === d.documentElement, d.children.length, d.charset, d.contentType, x.contentType].join()", "true,1,UTF-8,text/html,application/xml"));
    CHECK(p.expect("['createElement', 'createTextNode', 'createComment'].map(f => d[f]('i').ownerDocument === d).join() + (d.createDocumentFragment().ownerDocument === d)"
                   " + (d.createElement('b').appendChild(d.createTextNode('t')).ownerDocument === d) + (document.createElement('i').ownerDocument === document)", "true,true,truetruetruetrue"));
    CHECK(p.expect("document.body.appendChild(d.createElement('i')).ownerDocument === document", "true"));
}

// HTML 8.1.8.1: a handler is called among the listeners where it was first set
void test_order_of_handlers() {
    Page p("<html><body><button id='b' onclick=\"R.push('attr')\"></button></body></html>");
    p.eval(R"JS(
        var R=[]; const P=(n)=>()=>{R.push(n)}; const t=(n,f)=>{R=[];try{f()}catch(e){R.push(String(e))}out.push(n+': '+R.join())}; var out=[];
        const click=(e)=>e.dispatchEvent(new Event('click')), el=()=>document.createElement('p');
        t('parsed first',()=>{b.addEventListener('click',P('l'));click(b)});
        t('value replaced',()=>{b.onclick=P('on');click(b)});
        t('null and again',()=>{b.onclick=null;click(b);b.onclick=P('on');click(b)});
        t('after',()=>{const e=el();e.addEventListener('click',P('1'));e.onclick=P('on');e.addEventListener('click',P('2'));click(e);e.onclick=P('new');click(e)});
        t('setAttribute after',()=>{const e=el();e.addEventListener('click',P('1'));e.setAttribute('onclick','R.push("a")');e.addEventListener('click',P('2'));click(e);e.setAttribute('onclick','R.push("b")');click(e)});
        t('null then attribute',()=>{const e=el();e.onclick=P('on');e.onclick=null;e.setAttribute('onclick','R.push("a")');click(e)});
        t('function then attribute',()=>{const e=el();e.onclick=P('on');e.setAttribute('onclick','R.push("a")');click(e);R.push(typeof e.onclick)});
        t('remove attribute',()=>{const e=el();e.setAttribute('onclick','R.push("a")');e.removeAttribute('onclick');click(e);R.push(e.onclick);e.onclick=P('on');e.removeAttribute('onclick');click(e)});
        t('function, attribute, remove',()=>{const e=el();e.setAttribute('onclick','R.push("a")');e.onclick=P('on');e.removeAttribute('onclick');click(e);R.push(e.onclick)});
        t('stop',()=>{const e=el();e.addEventListener('click',(x)=>{R.push('1');x.stopImmediatePropagation()});e.onclick=P('on');click(e)});
        t('removed in listener',()=>{const e=el();e.addEventListener('click',()=>{R.push('1');e.onclick=null});e.onclick=P('on');click(e)});
        t('changed in listener',()=>{const e=el();e.addEventListener('click',()=>{R.push('1');e.onclick=P('new')});e.onclick=P('on');click(e)});
        t('set in listener',()=>{const e=el();e.addEventListener('click',()=>{R.push('1');e.onclick=P('new')});click(e)});
        t('capture',()=>{const e=el();e.onclick=P('on');e.addEventListener('click',P('c'),true);click(e)});
        t('object',()=>{const e=el();e.onclick={handleEvent(){R.push('he')}};R.push(typeof e.onclick);click(e);e.onclick=5;R.push(e.onclick)});
        t('document',()=>{document.addEventListener('click',P('1'));document.onclick=P('on');click(document);document.onclick=null});
        t('window',()=>{addEventListener('resize',P('1'));onresize=P('on');addEventListener('resize',P('2'));dispatchEvent(new Event('resize'))});
        t('body for window',()=>{addEventListener('hashchange',P('1'));document.body.onhashchange=P('on');addEventListener('hashchange',P('2'));dispatchEvent(new Event('hashchange'))});
        t('body attribute for window',()=>{addEventListener('offline',P('1'));document.body.setAttribute('onoffline','R.push("a")');addEventListener('offline',P('2'));dispatchEvent(new Event('offline'))});
        t('media',()=>{const e=document.createElement('video');e.addEventListener('play',P('1'));e.onplay=P('on');e.dispatchEvent(new Event('play'))});
        t('xhr',()=>{const e=new XMLHttpRequest;e.addEventListener('load',P('1'));e.onload=P('on');e.dispatchEvent(new Event('load'))});
    )JS");
    CHECK(p.expect("out.map(s => s.split(': ')[1]).join('|')",
                   "attr,l|on,l|l,l,on|1,on,2,1,new,2|1,a,2,1,b,2|a|a,function|,on||1|1|1,new|1|c,on|object,|1,on|1,on,2|1,on,2|1,a,2|1,on|1,on"));
}

// HTML 8.1.8.2: a global object has its handlers itself, whatever way they are set
void test_handlers_of_window() {
    Page p("<html><body></body></html>");
    p.eval("var R = []; const f = n => () => { R.push(n); }, go = t => dispatchEvent(new Event(t)); window.ononline = f(1); onoffline = f(2); self['onresize'] = f(3); globalThis.onscroll = f(4);"
           "const k = 'onblur'; window[k] = f(5); document.body.onfocus = f(6); ['online', 'offline', 'resize', 'scroll', 'blur', 'focus'].forEach(go);");
    CHECK(p.expect("R.join()", "1,2,3,4,5,6"));
    CHECK(p.expect("[Object.hasOwn(window, 'onload'), Object.hasOwn(window, 'ononline'), window.onload, window.onfocus === document.body.onfocus, Object.keys(window).filter(n => /on_|since/.test(n)).length].join()",
                   "true,true,,true,0"));
}

// Consent tools replace setAttribute() and write the attribute through its accessor from there
void test_replaced_attribute_methods() {
    Page p("<html><body><iframe id='f'></iframe><a id='a'></a><input id='i'></body></html>");
    p.eval("var calls = 0; Element.prototype.setAttribute = function(k, v) { calls++; this[k] = v; }; Element.prototype.getAttribute = Element.prototype.hasAttribute = () => { throw 'called'; };");
    CHECK(p.expect("const f = document.getElementById('f'), a = document.getElementById('a'), i = document.getElementById('i');"
                   "f.srcdoc = '<p>'; a.title = 't'; a.target = '_top'; i.placeholder = 'x'; [f.srcdoc, a.title, a.target, i.placeholder, calls].join()", "<p>,t,_top,x,0"));
    CHECK(p.expect("a.setAttribute('rel', 'next'); a.rel + calls", "next1"));
}

void test_database_names() {
    Page p("<html><body></body></html>");
    p.eval("var names; const open = indexedDB.open('names', 1); open.onupgradeneeded = () => { const db = open.result; db.createObjectStore('b'); db.createObjectStore('a'); names = db.objectStoreNames; };");
    for (int i = 0; i < 20; ++i) p.js.tick_timers(10.0);
    CHECK(p.expect("[Object.keys(names), [...names], names.length, names.contains('b'), names.contains('c'), names.item(1), names.item(2), names instanceof DOMStringList, Array.isArray(names)].join('|')",
                   "0,1|a,b|2|true|false|b||true|false"));
}

// new Text() and its like make nodes, as document.createTextNode() does
void test_node_constructors() {
    Page p("<html><body></body></html>");
    CHECK(p.expect("const f = new DocumentFragment(); f.append(new Text('a<'), new Comment('b'), new Text()); const kinds = [f.nodeType, f.firstChild.nodeType, f.childNodes[1].nodeType, f.childNodes.length, f.getRootNode() === f, f.ownerDocument === document].join();"
                   "document.body.append(f); kinds + document.body.innerHTML + f.childNodes.length", "11,3,8,3,true,truea&lt;<!--b-->0"));
    CHECK(p.expect("const d = new Document(); d.append(d.createElement('r')); [d.nodeType, d.documentElement.localName, d.contentType, d instanceof HTMLDocument, d.constructor === Document].join()", "9,r,application/xml,false,true"));
    CHECK(p.expect("class Part extends DocumentFragment { get size() { return this.childNodes.length; } } const part = new Part(); part.append('x', 'y'); part.size + String(part instanceof Part)", "2true"));
    CHECK(p.expect("[ShadowRoot, HTMLDocument, XMLDocument].map(c => { try { new c(); return 'made'; } catch (e) { return e.name; } }).join()", "TypeError,TypeError,TypeError"));
}

// HTML 7.2.2.3: a name counts from the moment its element is in the document
void test_names_of_new_elements() {
    Page p("<html><body><p id=first></p></body></html>");
    p.eval("var add = (tag, name, value) => { const e = document.createElement(tag); e.setAttribute(name, value); document.body.append(e); return e; }, has = (...names) => names.map((n) => n in window).join();");
    CHECK(p.expect("has('first', 'second')", "true,false"));
    CHECK(p.expect("var e = add('p', 'id', 'second'); [has('second'), second === e, typeof second].join()", "true,true,object"));
    CHECK(p.expect("e.id = 'third'; has('second', 'third')", "false,true"));
    CHECK(p.expect("var form = add('form', 'name', 'data'); add('p', 'name', 'no'); has('data', 'no')", "true,false"));
    CHECK(p.expect("form.removeAttribute('name'); has('data')", "false"));
    CHECK(p.expect("form.innerHTML = '<div><img name=deep></div>'; has('deep')", "true"));
    CHECK(p.expect("form.remove(); e.remove(); has('deep', 'third', 'first')", "false,false,true"));
    CHECK(p.expect("add('p', 'id', 'first'); first.length", "2"));
}

void test_navigator() {
    Page p("<html><body></body></html>");
    CHECK(p.expect("[menubar.visible, menubar === window.menubar, String(toolbar), external.AddSearchProvider(), String(external), crossOriginIsolated, originAgentCluster, 'set' in Object.getOwnPropertyDescriptor(window, 'originAgentCluster'),"
                   "(menubar = 5, menubar), (() => { try { new BarProp; } catch (e) { return e.name; } })()].join()", "true,true,[object BarProp],,[object External],false,true,true,5,TypeError"));
    CHECK(p.expect("const d = navigator.userAgentData; [navigator.javaEnabled(), JSON.stringify(d) === JSON.stringify({ brands: d.brands, mobile: d.mobile, platform: d.platform }), Object.keys(d.toJSON())].join()",
                   "false,true,brands,mobile,platform"));
}

// Schedulers put timers of their own into the window that wait for a message
void test_replaced_timers() {
    Page p("<html><body><iframe id='f'></iframe></body></html>");
    p.eval("var o = [], calls = 0, wait = [], ch = new MessageChannel(); ch.port1.onmessage = () => { for (const f of wait.splice(0)) f(); };"
           "window.setTimeout = window.setInterval = window.queueMicrotask = window.requestAnimationFrame = (f) => { calls++; wait.push(f); ch.port2.postMessage(0); return {}; };"
           "window.clearTimeout = window.clearInterval = window.cancelAnimationFrame = window.fetch = () => { calls++; }");
    p.eval("addEventListener('message', (e) => o.push(e.data)); postMessage('window', '*'); setTimeout(() => o.push('timer'), 0); AbortSignal.timeout(1).onabort = () => o.push('abort');"
           "new MutationObserver(() => o.push('mutation')).observe(document.body, { attributes: true }); document.body.id = 'b'; const w = document.getElementById('f').contentWindow;"
           "w.setTimeout(() => o.push('frame'), 0); w.clearTimeout(w.setTimeout(() => o.push('cleared'), 0)); requestIdleCallback(() => o.push('idle')); cancelIdleCallback(requestIdleCallback(() => o.push('cancelled')))");
    for (int i = 0; i < 5; ++i) p.js.tick_timers(20.0);
    CHECK(p.expect("o.sort().join() + ' ' + calls", "abort,frame,idle,mutation,timer,window 1"));
}

// Web IDL 3.7.2: Image(), Audio() and Option() make elements of their interfaces, only with `new`. The results are Chromium's
void test_element_factories() {
    Page p("<html><body></body></html>");
    CHECK(p.expect("[[Image, HTMLImageElement], [Audio, HTMLAudioElement], [Option, HTMLOptionElement]].map(([F, C]) => { let e = ''; try { F(); } catch (x) { e = x.name; }"
                   " const d = Object.getOwnPropertyDescriptor(window, F.name); return [F.prototype === C.prototype, F === C, F.length, new F() instanceof F, d.enumerable, d.writable, e].join(); }).join('|')",
                   "true,false,0,true,false,true,TypeError|true,false,0,true,false,true,TypeError|true,false,0,true,false,true,TypeError"));
    CHECK(p.expect("[new Image(10.7, '20'), new Image(undefined, 5), new Image(-1), new Audio('x'), new Audio(), new Option('a', 'b', true, false), new Option()].map(e => e.outerHTML).join('')",
                   "<img width=\"10\" height=\"20\"><img width=\"0\" height=\"5\"><img width=\"0\"><audio preload=\"auto\" src=\"x\"></audio><audio preload=\"auto\"></audio><option value=\"b\" selected=\"\">a</option><option></option>"));
    CHECK(p.expect("class X extends Image { foo() { return this.width; } } [new Option('a', undefined, false, true).selected, new Option('a', 'b', true).selected, new X(3).foo()].join()", "true,false,3"));
}

// The prototype of an interface names it; those of ECMAScript stay as that standard says
void test_interface_tags() {
    Page p("<html><body></body></html>");
    CHECK(p.expect("['Event', 'Element', 'HTMLDivElement', 'Headers', 'DOMException'].filter(n => { const d = Object.getOwnPropertyDescriptor(window[n].prototype, Symbol.toStringTag);"
                   "  return !d || d.value !== n || d.writable || d.enumerable || !d.configurable; }).join()", ""));
    // Those that are made on demand, too; a second name of a class is no interface
    CHECK(p.expect("['CanvasRenderingContext2D', 'Path2D', 'ImageData', 'IDBRequest', 'IDBDatabase', 'ReadableStream', 'CompressionStream', 'AudioContext', 'WebGLRenderingContext', 'Cache', 'RTCPeerConnection', 'MediaSource', 'TextDecoder', 'URL', 'DOMMatrix', 'DOMRect']"
                   ".filter(n => window[n].prototype[Symbol.toStringTag] !== n || window[n].name !== n).join()", ""));
    CHECK(p.expect("class U extends URL { get own() { return this.host; } } const why = f => { try { f(); return 'ok'; } catch (e) { return e.name; } };"
                   " [String(document.createElement('canvas').getContext('2d')), new U('https://a.b/').own, why(() => URL('https://a.b/'))].join()", "[object CanvasRenderingContext2D],a.b,TypeError"));
    CHECK(p.expect("['Int8Array', 'Uint8Array', 'Uint8ClampedArray', 'Int16Array', 'Uint16Array', 'Int32Array', 'Uint32Array', 'Float32Array', 'Float64Array', 'BigInt64Array', 'BigUint64Array',"
                   "  'Object', 'Array', 'Date', 'Error', 'TypeError', 'RegExp'].filter(n => Object.hasOwn(window[n].prototype, Symbol.toStringTag)).join()", ""));
    CHECK(p.expect("(() => { const get = Object.getOwnPropertyDescriptor(Object.getPrototypeOf(Uint8Array.prototype), Symbol.toStringTag).get;"
                   "  return [get.call(new Uint8Array(1)), get.call(new Float64Array(1)), get.call([]), new Uint8Array(1)[Symbol.toStringTag]].join(); })()", "Uint8Array,Float64Array,,Uint8Array"));
}

// HTML 4.10.7 and 4.10.10: selectedness is a state of the option, the attribute only its default
// HTML 4.10.5: indeterminate, and one choice in a group of radio buttons
void test_checked_state() {
    Page p("<!doctype html><html><head><style>:indeterminate{color:rgb(1, 2, 3)}</style></head><body><input type=checkbox id=c><progress id=g></progress>"
           "<form id=f><input type=radio name=r id=r1><input type=radio name=r id=r2 checked></form><input type=radio name=r id=r3 form=f><input type=radio name=r id=r4></body></html>");
    p.eval("var $ = (i) => document.getElementById(i), on = () => ['r1', 'r2', 'r3', 'r4'].filter((i) => $(i).checked).join('+'), match = () => [...document.querySelectorAll(':indeterminate')].map((e) => e.id).join('+');");
    CHECK(p.expect("[$('c').indeterminate, $('c').indeterminate = true, $('c').hasAttribute('indeterminate'), $('c').checked, match()].join()", "false,true,false,false,c+g+r4"));
    CHECK(p.expect("$('c').indeterminate = false; $('g').value = 1; match()", "r4"));
    // the others of the group lose their mark; form= counts, the one outside of the form has its own group
    CHECK(p.expect("const o = [on()]; for (const i of ['r1', 'r4', 'r3', 'r2']) { $(i).checked = true; o.push(on()); } o.join()", "r2,r1,r1+r4,r3+r4,r2+r4"));
    CHECK(p.expect("$('r2').checked = false; [on(), match()].join()", "r4,r1+r2+r3"));

    brwsr::Browser b(300, 200, true);
    b.load_html("<style>:indeterminate{color:rgb(1, 2, 3)}</style><input type=checkbox id=c><input type=radio name=r id=r checked>", brwsr::Url::parse("https://example.test/"));
    std::string res;
    const char* const look = "[c, r].map((e) => getComputedStyle(e).color).join('|')";
    CHECK(b.js_engine().eval("c.indeterminate = true; " + std::string(look), &res) && res == "rgb(1, 2, 3)|rgb(0, 0, 0)");
    CHECK(b.js_engine().eval("c.indeterminate = r.checked = false; " + std::string(look), &res) && res == "rgb(0, 0, 0)|rgb(1, 2, 3)");
}

void test_svg_names() {
    Page p("<!doctype html><html><body><div id=d><svg viewBox='0 0 1 1' foo=1 xlink:href=a><linearGradient gradientUnits=x /><foreignObject><p tabIndex=1><br></p></foreignObject></svg></div></body></html>");
    CHECK(p.expect("['foo', 'blink', 'center', 'x-y', 'xmp', 'b'].map(n => document.createElement(n).constructor.name).join()", "HTMLUnknownElement,HTMLUnknownElement,HTMLElement,HTMLElement,HTMLPreElement,HTMLElement"));
    p.eval("var d = document.getElementById('d'), s = d.firstChild, g = s.firstChild, S = (n) => new XMLSerializer().serializeToString(n);");
    const char* svg = "viewBox=\"0 0 1 1\" foo=\"1\" xlink:href=\"a\"><linearGradient gradientUnits=\"x\"></linearGradient><foreignObject><p tabindex=\"1\"><br></p></foreignObject></svg>";
    CHECK(p.expect("d.innerHTML", (std::string("<svg ") + svg).c_str()));
    CHECK(p.expect("d.innerHTML = d.innerHTML; d.innerHTML", (std::string("<svg ") + svg).c_str()));
    CHECK(p.expect("[s.getAttributeNames().join('+'), s.attributes[0].name, s.getAttributeNode('viewBox').nodeName, s.getAttribute('viewBox'), s.hasAttribute('viewBox')].join()", "viewBox+foo+xlink:href,viewBox,viewBox,0 0 1 1,true"));
    CHECK(p.expect("const q = s.querySelector('p'); [g.localName, g.tagName, g.nodeName, q.tagName, q.parentNode.localName, s.querySelectorAll('linearGradient, [viewBox]').length, s.getElementsByTagName('linearGradient').length].join()",
                   "linearGradient,linearGradient,linearGradient,P,foreignObject,1,1"));
    CHECK(p.expect("const n = document.createElementNS('http://www.w3.org/2000/svg', 'svg'); n.setAttribute('viewBox', '1'); n.setAttributeNS(null, 'refX', '2'); n.outerHTML", "<svg viewBox=\"1\" refX=\"2\"></svg>"));
    CHECK(p.expect("S(s)", "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 1 1\" foo=\"1\" xmlns:xlink=\"http://www.w3.org/1999/xlink\" xlink:href=\"a\"><linearGradient gradientUnits=\"x\"/>"
                           "<foreignObject><p xmlns=\"http://www.w3.org/1999/xhtml\" tabindex=\"1\"><br /></p></foreignObject></svg>"));
    CHECK(p.expect("const e = document.createElement('i'); e.title = 'a<\"\\n'; e.append('<&', document.createComment('c')); S(e)", "<i xmlns=\"http://www.w3.org/1999/xhtml\" title=\"a&lt;&quot;&#xA;\">&lt;&amp;<!--c--></i>"));
    CHECK(p.expect("S(new DOMParser().parseFromString('<svg xmlns=\"http://www.w3.org/2000/svg\"><g/></svg>', 'image/svg+xml')) + S(document.implementation.createHTMLDocument('t')).slice(0, 15)",
                   "<svg xmlns=\"http://www.w3.org/2000/svg\"><g/></svg><!DOCTYPE html>"));
    CHECK(p.expect("try { S({}); } catch (e) { e.name }", "TypeError"));
}

// DOM 2.9: target and relatedTarget as the tree of each listener sees them; the wanted values are those of Chromium
void test_retargeting() {
    brwsr::Browser b(600, 400, true);
    b.load_html("<!DOCTYPE html><div id=h></div><div id=k></div>", brwsr::Url::parse("https://example.com/"));
    const auto run = [&](const char* code) {
        std::string out, err;
        return b.js_engine().eval(code, &out, &err) ? out : "error: " + err;
    };
    const auto same = [&](const char* code, const char* want) {
        const std::string got = run(code);
        if (got != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", got.c_str(), want);
        return got == want;
    };
    CHECK(same(R"JS((()=>{const h=document.getElementById("h");const o=[];const S=h.attachShadow({mode:'open'});S.innerHTML='<section id=s tabindex=-1><button id=b>x</button></section><input id=i>';const d=S.getElementById('s'),b=S.getElementById('b'),i=S.getElementById('i');
for(const t of ['focusin','focusout','click','keydown','input','blur','focus','pointerdown'])for(const [n,x] of [['doc',document],['host',h],['root',S],['win',window]])x.addEventListener(t,e=>o.push(t+' '+n+' target='+(e.target.id||e.target.nodeName)+' rel='+(e.relatedTarget&&(e.relatedTarget.id||e.relatedTarget.nodeName))+' path='+e.composedPath().length+' ph='+e.eventPhase+' comp='+e.composed),t=='blur'||t=='focus');
d.focus();o.push('-- active '+document.activeElement.id+' '+S.activeElement.id);b.focus();o.push('--');i.focus();o.push('--');i.blur();o.push('--');b.click();o.push('--');d.dispatchEvent(new FocusEvent('focusin',{bubbles:true,composed:true}));o.push('--');d.dispatchEvent(new Event('click',{bubbles:true}));return o.join('\n')})())JS", R"(
focus win target=h rel=null path=7 ph=1 comp=true
focus doc target=h rel=null path=7 ph=1 comp=true
focus host target=h rel=null path=7 ph=2 comp=true
focus root target=s rel=null path=7 ph=1 comp=true
focusin root target=s rel=null path=7 ph=3 comp=true
focusin host target=h rel=null path=7 ph=2 comp=true
focusin doc target=h rel=null path=7 ph=3 comp=true
focusin win target=h rel=null path=7 ph=3 comp=true
-- active h s
blur root target=s rel=b path=2 ph=1 comp=true
focusout root target=s rel=b path=2 ph=3 comp=true
focus root target=b rel=s path=3 ph=1 comp=true
focusin root target=b rel=s path=3 ph=3 comp=true
--
blur root target=b rel=i path=3 ph=1 comp=true
focusout root target=b rel=i path=3 ph=3 comp=true
focus root target=i rel=b path=2 ph=1 comp=true
focusin root target=i rel=b path=2 ph=3 comp=true
--
blur win target=h rel=null path=7 ph=1 comp=true
blur doc target=h rel=null path=7 ph=1 comp=true
blur host target=h rel=null path=7 ph=2 comp=true
blur root target=i rel=null path=7 ph=1 comp=true
focusout root target=i rel=null path=7 ph=3 comp=true
focusout host target=h rel=null path=7 ph=2 comp=true
focusout doc target=h rel=null path=7 ph=3 comp=true
focusout win target=h rel=null path=7 ph=3 comp=true
--
click root target=b rel=null path=8 ph=3 comp=true
click host target=h rel=null path=8 ph=2 comp=true
click doc target=h rel=null path=8 ph=3 comp=true
click win target=h rel=null path=8 ph=3 comp=true
--
focusin root target=s rel=null path=7 ph=3 comp=true
focusin host target=h rel=null path=7 ph=2 comp=true
focusin doc target=h rel=null path=7 ph=3 comp=true
focusin win target=h rel=null path=7 ph=3 comp=true
--
click root target=s rel=undefined path=2 ph=3 comp=false)" + 1));
}

// Slots, closed trees and what is left when the event is over
void test_event_paths() {
    Page p("<!doctype html><html><body><div id=h><b id=l>x</b></div></body></html>");
    p.eval("var S = h.attachShadow({mode: 'closed'}), T, o = []; S.innerHTML = '<div id=w><slot id=sl></slot></div><i id=in></i>'; const q = S.getElementById('w'); T = q.attachShadow({mode: 'open'}); T.innerHTML = '<p id=pp><slot id=s2></slot></p>';"
           "var n = (x) => x === window ? 'win' : x && (x.id || x.nodeName), names = (e) => e.composedPath().map(n).join(' '), at = (x, t, c) => x.addEventListener(t, (e) => o.push(n(e.currentTarget) + e.eventPhase + ':' + n(e.target) + ' ' + names(e)), c), take = () => o.splice(0).join(' | ');");
    // Through the slot of a closed tree, in which there is an open one; the page sees neither
    CHECK(p.expect("for (const x of [l, S, T, document]) at(x, 'a'); l.dispatchEvent(new Event('a', {bubbles: true})); take()",
                   "l2:l l h BODY HTML #document win | #document-fragment3:l l sl s2 pp #document-fragment w #document-fragment h BODY HTML #document win | "
                   "#document-fragment3:l l sl s2 pp #document-fragment w #document-fragment h BODY HTML #document win | #document3:l l h BODY HTML #document win"));
    // Out of a closed tree only when composed, and the host is a target
    CHECK(p.expect("const inner = S.getElementById('in'); for (const x of [inner, h, document]) at(x, 'c'); at(h, 'c', true); var e = new Event('c', {composed: true}); inner.dispatchEvent(e); take() + ' / ' + [e.target, e.composedPath().length, e.eventPhase]",
                   "h2:h h BODY HTML #document win | in2:in in #document-fragment h BODY HTML #document win | h2:h h BODY HTML #document win / [object HTMLDivElement],0,0"));
    CHECK(p.expect("inner.dispatchEvent(e = new Event('c', {bubbles: true})); take() + ' / ' + e.target", "in2:in in #document-fragment / null"));
    CHECK(p.expect("var seen = []; for (const x of [inner, h]) x.addEventListener('g', (e) => seen.push(window.event === e, window.event === undefined)); inner.dispatchEvent(new Event('g', {composed: true, bubbles: true})); [seen, window.event].join()", "false,true,true,false,"));
    // relatedTarget: nobody outside hears of a move inside, others get the host
    CHECK(p.expect("var r = []; for (const x of [S, h, document]) x.addEventListener('mouseover', (e) => r.push(n(x) + ' ' + n(e.target) + ' ' + n(e.relatedTarget))); const move = (a, b) => { a.dispatchEvent(new MouseEvent('mouseover', {bubbles: true, composed: true, relatedTarget: b})); return r.splice(0).join(); };"
                   "[move(inner, q), move(inner, document.body), move(document.body, inner), move(h, inner)].join(' | ')",
                   "#document-fragment in w | #document-fragment in BODY,h h BODY,#document h BODY | #document BODY h | "));
    CHECK(p.expect("const d = document.createElement('div'), c = d.appendChild(document.createElement('p')); at(d, 'z'); at(document, 'z'); c.dispatchEvent(new Event('z', {bubbles: true})); take()", "DIV3:P P DIV"));
    CHECK(p.expect("const two = new Event('z', {bubbles: true}); d.dispatchEvent(two); const first = two.target === d; c.dispatchEvent(two); o = []; [first, two.target === c].join()", "true,true"));
    // The state of the root
    CHECK(p.expect("[h.shadowRoot, S.mode, S.host === h, S.delegatesFocus, S.activeElement, T.mode, q.shadowRoot === T, Object.hasOwn(S, 'mode'), T.adoptedStyleSheets.length].join()", ",closed,true,false,,open,true,false,0"));
    CHECK(p.expect("document.body.focus(); [l.assignedSlot, q.firstChild.assignedSlot === T.getElementById('s2')].join()", ",true"));
}

// DOM 4.2.3, 4.4, 5: what is no node, and what does not fit at its place
void test_node_arguments() {
    Page p("<!doctype html><html><head></head><body><p id=a>x<b id=b></b></p><i id=c></i></body></html>");
    p.eval("var $ = (i) => document.getElementById(i), a = $('a'), b = $('b'), c = $('c'), fails = (f) => { try { f(); return 'none'; } catch (e) { return e instanceof DOMException ? e.name : e.constructor.name; } },"
           "all = (...f) => f.map(fails).join(), r = document.createRange(), attr = a.getAttributeNode('id'), text = () => document.createTextNode('t'), frag = (...n) => { const f = document.createDocumentFragment(); f.append(...n); return f; }; 0");
    CHECK(p.expect("['x', 5, {}, null, undefined, {nodeType: 1}, window].map(v => all(() => a.appendChild(v), () => a.insertBefore(v, null), () => a.removeChild(v), () => a.replaceChild(v, b), () => a.replaceChild(b, v),"
                   "() => document.adoptNode(v), () => document.importNode(v), () => a.compareDocumentPosition(v), () => r.selectNode(v), () => r.setStart(v, 0), () => r.insertNode(v), () => r.surroundContents(v), () => r.intersectsNode(v),"
                   "() => r.isPointInRange(v, 0), () => document.createTreeWalker(v), () => getSelection().containsNode(v), () => a.insertAdjacentElement('beforeend', v))).join('|').split(/[,|]/).filter(n => n !== 'TypeError').length", "0"));
    CHECK(p.expect("all(() => a.appendChild(), () => a.insertBefore(b), () => a.insertBefore(b, 'x'), () => a.contains('x'), () => a.contains(), () => document.contains(5), () => a.isSameNode({}), () => a.isEqualNode('x'), () => Node.prototype.appendChild.call({}, b))",
                   "TypeError,TypeError,TypeError,TypeError,TypeError,TypeError,TypeError,TypeError,TypeError"));
    CHECK(p.expect("[a.contains(null), a.contains(undefined), a.isSameNode(null), a.isEqualNode(null), a.insertBefore(b, undefined) === b, a.contains(b), document.contains(a), a.compareDocumentPosition(b), a.innerHTML].join()",
                   "false,false,false,false,true,true,true,20,x<b id=\"b\"></b>"));
    // Nodes that do not fit
    CHECK(p.expect("all(() => b.appendChild(a), () => a.appendChild(document), () => a.firstChild.appendChild(c), () => a.appendChild(attr), () => a.appendChild(document.doctype), () => a.insertBefore(b, c), () => a.removeChild(c), () => a.replaceChild(b, c), () => a.removeChild(attr))",
                   "HierarchyRequestError,HierarchyRequestError,HierarchyRequestError,HierarchyRequestError,HierarchyRequestError,NotFoundError,NotFoundError,NotFoundError,NotFoundError"));
    for (const char* doc : {"document", "document.implementation.createHTMLDocument('t')"})
        CHECK(p.expect(("var d = " + std::string(doc) + ", h = d.documentElement; all(() => d.appendChild(text()), () => d.appendChild(document.createElement('p')), () => d.append('x'), () => d.insertBefore(d.createComment('k'), h), () => d.insertBefore(frag(text()), h),"
                       "() => d.insertBefore(document.implementation.createDocumentType('html', '', ''), h), () => d.replaceChild(frag(document.createElement('i'), document.createElement('u')), h), () => d.replaceChild(text(), h), () => d.replaceChild(h, d.doctype), () => d.appendChild(frag()))"
                       " + [...d.childNodes].map(n => n.nodeType)").c_str(), "HierarchyRequestError,HierarchyRequestError,HierarchyRequestError,none,HierarchyRequestError,HierarchyRequestError,HierarchyRequestError,HierarchyRequestError,HierarchyRequestError,none10,8,1"));
    CHECK(p.expect("h.remove(); var o = d.appendChild(document.createElement('o')); d.doctype.remove(); const t = document.implementation.createDocumentType('o:x', 'p', 's'); d.insertBefore(t, o);"
                   "[d.doctype === t, t.name, t.publicId, t.systemId, t.nodeType, t.parentNode === d, fails(() => d.appendChild(document.implementation.createDocumentType('y', '', ''))), d.replaceChild(h, o) === o, d.documentElement === h].join()",
                   "true,o:x,p,s,10,true,HierarchyRequestError,true,true"));
    CHECK(p.expect("const x = document.implementation.createDocument('urn:n', 'root', document.implementation.createDocumentType('root', '', 'r.dtd'));"
                   "[x.doctype.systemId, x.documentElement.localName, x.childNodes.length, new XMLSerializer().serializeToString(x), all(() => document.implementation.createDocumentType('a b', '', ''), () => document.implementation.createDocumentType('a'), () => document.implementation.createDocument('', '', 'x'))].join('|')",
                   "r.dtd|root|2|<!DOCTYPE root SYSTEM \"r.dtd\"><root xmlns=\"urn:n\"/>|InvalidCharacterError,TypeError,TypeError"));
    // Another document
    CHECK(p.expect("var e = document.implementation.createHTMLDocument('e'), m = e.createElement('div'); m.innerHTML = '<s>1</s>'; e.body.append(m); const k = document.importNode(m), l = document.importNode(m, true);"
                   "[k.ownerDocument === document, k.childNodes.length, l.innerHTML, m.parentNode === e.body, document.adoptNode(m) === m, m.parentNode, m.ownerDocument === document, m.firstChild.ownerDocument === document, e.body.childNodes.length].join()",
                   "true,0,<s>1</s>,true,true,,true,true,0"));
    CHECK(p.expect("all(() => document.adoptNode(document), () => document.importNode(e), () => document.adoptNode(m.attachShadow({mode: 'open'})), () => document.importNode(m.shadowRoot)) + (document.adoptNode(attr) === attr)",
                   "NotSupportedError,NotSupportedError,HierarchyRequestError,NotSupportedErrortrue"));
    CHECK(p.expect("r.selectNodeContents(a); all(() => r.compareBoundaryPoints(0, {}), () => r.compareBoundaryPoints(4, r), () => r.comparePoint(m, 0), () => r.comparePoint(a, 9), () => r.surroundContents(document), () => r.setStart(a, 9))"
                   " + [r.isPointInRange(m, 0), r.isPointInRange(a, 1), r.intersectsNode(m), r.intersectsNode(b), r.compareBoundaryPoints(0, r)]",
                   "TypeError,NotSupportedError,WrongDocumentError,IndexSizeError,InvalidNodeTypeError,IndexSizeErrorfalse,true,false,true,0"));
}

// HTML 4.10.5.4: the value of a button, a hidden field or a checkbox is its attribute
void test_input_values() {
    Page p("<html><body><form id=f><input id=c type=checkbox name=c checked><input id=r type=radio name=r value=1 checked><input id=h type=hidden name=h value=x><input id=t name=t value=y></form></body></html>");
    CHECK(p.expect("[c.value, r.value, h.value, t.value].join()", "on,1,x,y"));
    CHECK(p.expect("c.value = 'two'; h.value = 'z'; t.value = 'typed'; [c, h, t].map(i => i.value + ' ' + i.getAttribute('value')).join()", "two two,z z,typed y"));
    CHECK(p.expect("[...new FormData(f)].join(';')", "c,two;r,1;h,z;t,typed"));
    CHECK(p.expect("c.removeAttribute('value'); [...new FormData(f)][0].join()", "c,on"));
    CHECK(p.expect("t.type = 'hidden'; const hidden = [t.value, t.getAttribute('value')]; t.type = 'text'; t.setAttribute('value', 'new'); [...hidden, t.value].join()", "typed,typed,new"));
    CHECK(p.expect("t.value = 'kept'; t.type = 'search'; const kept = t.value; t.type = 'file'; const file = t.value; t.removeAttribute('type'); [kept, file, t.value].join()", "kept,,new"));
    CHECK(p.expect("const b = document.createElement('input'); b.type = 'submit'; const before = b.value; b.value = 'Go'; [before, b.outerHTML].join()", ",<input type=\"submit\" value=\"Go\">"));
}

// HTML 4.10.10: the options of a <select> can be in other elements; results as in Chromium
void test_options_inside_elements() {
    Page p(R"HTML(<form id=f><select id=s name=s><div><option>a</option><span><option>b</option></span></div><optgroup disabled id=g><div><option>c</option></div></optgroup><div><optgroup><option>d</option></optgroup></div></select></form><select id=m name=m multiple><div><option selected>x</option></div><optgroup><optgroup id=i><option selected>y</option></optgroup></optgroup></select>)HTML");
    p.eval(R"JS(var o=[]; const st=()=>o.push(s.selectedIndex+s.value+Array.from(s.options,x=>+x.selected).join(''));
st(); s.value='b'; st(); s.selectedIndex=3; st(); s.options[0].selected=true; st(); s.options[0].disabled=true; f.reset(); st(); o.push(s.options[2].matches(':disabled'), new FormData(f).get('s')); s.querySelector('div').remove(); st(); s.options[1].setAttribute('selected',''); st();
o.push(m.options.length, m.selectedOptions.length, m.innerHTML); const k=document.createElement('select'); k.innerHTML='<div><option>1</option><option selected>2</option></div>'; o.push(k.value, k.options[1].index, k.length);)JS");
    CHECK(p.expect("o.join('|')", R"(0a1000|1b0100|3d0001|0a1000|1b0100|false|b|0c10|1d01|2|2|<div><option selected="">x</option></div><optgroup></optgroup><optgroup id="i"><option selected="">y</option></optgroup>|2|1|2)"));
}

// HTML 4.10.7: <selectedcontent> shows a copy of the choice
void test_selected_content() {
    Page p("<form id=f><select id=s><button><selectedcontent id=c>old</selectedcontent></button><option><i>1</i>a</option><div><option>b</option></div><option>c</option></select></form>");
    p.eval(R"JS(var o = []; const mo = new MutationObserver(() => {}), st = (n) => o.push(n + '=' + c.innerHTML + '/' + mo.takeRecords().map(r => r.addedNodes.length + '-' + r.removedNodes.length).join());
        st('parsed'); mo.observe(c, { childList: true }); s.value = 'b'; st('value'); s.selectedIndex = 2; st('index'); s.options[1].selected = true; st('selected'); f.reset(); st('reset');
        s.options[0].text = 'new'; st('text'); s.selectedIndex = -1; st('none'); s.value = 'zz'; st('unknown'); s.value = 'b'; st('b');)JS");
    CHECK(p.expect("o.join('|')", "parsed=<i>1</i>a/|value=b/1-2|index=c/1-1|selected=b/1-1|reset=<i>1</i>a/2-1|text=<i>1</i>a/|none=/0-2|unknown=/|b=b/1-0"));
    // What the tree tells comes in a microtask
    p.eval("o = []; s.options[1].remove(); st('removed');");
    CHECK(p.expect("st('later'); o.join('|')", "removed=b/|later=new/"));
    p.eval("s.options[1].setAttribute('selected', ''); s.multiple = true;");
    CHECK(p.expect("c.innerHTML", "new"));
    p.eval("s.multiple = false;");
    CHECK(p.expect("c.innerHTML", "c"));
    // New elements show it at once
    p.eval(R"JS(o = []; const now = () => o.push(s.querySelector('selectedcontent').innerHTML);
        s.innerHTML = '<button><selectedcontent></selectedcontent></button><option>x<option selected>y'; now();
        s.insertAdjacentHTML('beforeend', '<option selected>z'); now();
        s.querySelector('selectedcontent').outerHTML = '<selectedcontent>q</selectedcontent><selectedcontent><selectedcontent></selectedcontent></selectedcontent>'; now(); o.push(s.querySelector('button').innerHTML);
        const d = document.createElement('div'), n = document.createElement('option'); n.textContent = 'n'; n.selected = true; d.append(n); s.append(d); now();
        const k = document.createElement('select'); k.innerHTML = '<option>1<option>2'; const b = document.createElement('button'), sc = document.createElement('selectedcontent'); k.append(b); b.append(sc);
        o.push(sc.textContent); k.value = '2'; o.push(sc.textContent); sc.textContent = ''; document.body.append(k); o.push(sc.textContent, sc.constructor.name);)JS");
    CHECK(p.expect("o.join('|')", "y|z|z|<selectedcontent>z</selectedcontent><selectedcontent>z</selectedcontent>|n||2|2|HTMLSelectedContentElement"));
}

// DOM 4.2.6: one record, and nothing is lost if the new children cannot be there
void test_replace_children() {
    Page p("<p id=q>k</p>");
    p.eval(R"JS(var o = []; const d = document.createElement('div'), mo = new MutationObserver(() => {}), st = () => o.push(d.innerHTML + ' ' + mo.takeRecords().map(r => r.addedNodes.length + '-' + r.removedNodes.length).join());
        d.append('a', 'b'); mo.observe(d, { childList: true }); d.replaceChildren('x', document.createElement('b'), 'y'); st(); d.replaceChildren(d.firstChild); st(); d.replaceChildren(q); st(); o.push(document.body.children.length);
        d.replaceChildren(); d.replaceChildren(); st(); d.append('k'); try { d.replaceChildren('q', d); } catch (e) { o.push(e.name); } try { d.replaceChildren(d); } catch (e) { o.push(e.name); } o.push(d.innerHTML);)JS");
    CHECK(p.expect("o.join('|')", "x<b></b>y 3-2|x 1-3|<p id=\"q\">k</p> 1-1|0| 0-1|HierarchyRequestError|HierarchyRequestError|k"));
}

void test_select() {
    Page p("<html><body><form id=f><select id=s name=s><option disabled>x</option><option value=a>A</option><optgroup><option value=b>B</option></optgroup></select>"
           "<select id=m name=m multiple><option selected>1</option><option>2</option><option selected>3</option></select>"
           "<select id=l size=4><option>1</option></select><select id=e></select></form></body></html>");
    CHECK(p.expect("[s.type, m.type, l.type].join()", "select-one,select-multiple,select-one"));
    CHECK(p.expect("[s.selectedIndex, s.options[0].selected, s.options[1].selected, s.value, m.selectedIndex, l.selectedIndex, e.selectedIndex].join()", "1,false,true,a,0,-1,-1"));
    CHECK(p.expect("s.selectedIndex = 2; [s.value, s.options[1].selected, s.options[2].selected, s.options[2].hasAttribute('selected'), s.querySelector(':checked').value].join()", "b,false,true,false,b"));
    CHECK(p.expect("s.options[1].selected = true; [s.selectedIndex, s.options[2].selected].join()", "1,false"));
    CHECK(p.expect("s.value = 'none'; [s.selectedIndex, s.value, s.selectedOptions.length].join()", "-1,,0"));
    CHECK(p.expect("s.options[2].setAttribute('selected', ''); s.selectedIndex", "-1"));
    CHECK(p.expect("f.reset(); s.value", "b"));
    CHECK(p.expect("s.options[2].removeAttribute('selected'); s.value", "a"));
    CHECK(p.expect("m.options[1].selected = true; m.options[0].selected = false; [...m.selectedOptions].map(o => o.text).join()", "2,3"));
    CHECK(p.expect("JSON.stringify([...new FormData(f)])", "[[\"s\",\"a\"],[\"m\",\"2\"],[\"m\",\"3\"]]"));
    // Each option alone gives the same answer as the list, whatever is beside it
    p.eval("var rows = 0, wrong = []; for (const size of ['', ' size=3', ' multiple']) for (let bits = 0; bits < 729; bits++) { let html = '<select' + size + '>', b = bits;"
           "  for (let i = 0; i < 6; i++, b = b / 3 | 0) html += (i === 1 ? '<optgroup' + (bits % 2 ? ' disabled' : '') + '> ' : i === 4 ? '</optgroup><optgroup></optgroup>' : '') + '<option' + ['', ' disabled', ' selected'][b % 3] + '>' + i + '</option>';"
           "  const d = document.createElement('div'); d.innerHTML = html; const q = d.firstChild, on = [...q.options].filter((o) => o.selected);"
           "  if (on.length > 1 && !q.multiple || (on[0] ? on[0].index ?? [...q.options].indexOf(on[0]) : -1) !== q.selectedIndex) wrong.push(html); rows++; }");
    CHECK(p.expect("rows + ':' + wrong.slice(0, 3).join()", "2187:"));
}

// DOM 4.9.2 and 4.11
void test_attribute_and_text_nodes() {
    Page p("<html><body><p id=p title=old>a</p><b id=b></b></body></html>");
    CHECK(p.expect("var a = document.createAttribute('TITLE'); a.value = 'new'; [a.name, a.nodeType, a.ownerElement, a.namespaceURI].join()", "title,2,,"));
    CHECK(p.expect("var old = p.setAttributeNode(a); [old.value, old.ownerElement, p.title, a.ownerElement === p, p.getAttributeNode('title') === a, p.setAttributeNode(a) === a].join()", "old,,new,true,true,true"));
    CHECK(p.expect("a.value = 'x'; p.title", "x"));
    CHECK(p.expect("try { b.setAttributeNode(a) } catch (e) { e.name }", "InUseAttributeError"));
    CHECK(p.expect("[p.removeAttributeNode(a) === a, p.hasAttribute('title'), a.value, a.ownerElement].join()", "true,false,x,"));
    CHECK(p.expect("try { p.removeAttributeNode(a) } catch (e) { e.name }", "NotFoundError"));
    CHECK(p.expect("['', 'a b', 'a=', 'a>'].map(n => { try { document.createAttribute(n); return 'none' } catch (e) { return e.name } }).filter(n => n !== 'InvalidCharacterError').length", "0"));
    CHECK(p.expect("var x = document.createAttributeNS('http://www.w3.org/1999/xlink', 'xlink:Href'); [x.name, x.localName, x.prefix, x.namespaceURI].join()", "xlink:Href,Href,xlink,http://www.w3.org/1999/xlink"));
    CHECK(p.expect("var t = p.firstChild; p.append('b', document.createComment('c'), 'd'); [t.wholeText, p.lastChild.wholeText, 'wholeText' in document.createComment('')].join()", "ab,d,false"));
    CHECK(p.expect("[document.createTextNode('a\\u{1F600}').length, document.createComment('').length, 'length' in CharacterData.prototype].join()", "3,0,true"));
    CHECK(p.expect("t.data = 'hello'; var r = t.splitText(2); [t.data, r.data, t.nextSibling === r].join()", "he,llo,true"));
    CHECK(p.expect("try { t.splitText(9) } catch (e) { e.name }", "IndexSizeError"));
    // DOM 4.2.7, Lit finds the elements of a page rendered by the server this way
    CHECK(p.expect("p.innerHTML = '<!--a-->x<i></i>y<!--b--><u></u>z'; [...p.childNodes].map(n => (n.previousElementSibling?.localName ?? '-') + (n.nextElementSibling?.localName ?? '-')).join()", "-i,-i,-u,iu,iu,i-,u-"));
    CHECK(p.expect("[document.createComment('').nextElementSibling, 'nextElementSibling' in document, 'nextElementSibling' in document.createDocumentFragment()].join()", ",false,false"));
}

// The wanted values are those of Chromium
void test_performance() {
    static const char* const kCode = R"JS(var err = (f) => { try { f(); return 'none'; } catch (e) { return e.name; } }, P = performance;
var R = [
 (() => { const m = P.mark('a', { startTime: 5, detail: { x: 1 } }); return [m instanceof PerformanceMark, m instanceof PerformanceEntry, m.name, m.entryType, m.startTime, m.duration, m.detail.x, P.mark('b', { startTime: 9e5 }).detail].join(); })(),
 (() => { const m = P.measure('m', { start: 'a', end: 12, detail: 7 }); return [m instanceof PerformanceMeasure, m.startTime, m.duration, m.detail].join(); })(),
 (() => { P.mark('a', { startTime: 20 }); return [P.measure('n', 'a').startTime, P.measure('o', { start: 3, duration: 4 }).duration, P.measure('q', { end: 9, duration: 4 }).startTime, P.measure('r').startTime].join(); })(),
 [err(() => P.measure('m', 'none')), err(() => P.mark('x', { startTime: -1 })), err(() => P.mark('loadEventEnd')), err(() => P.measure('m', 'loadEventEnd')), err(() => P.measure('m', { detail: 1 })), err(() => P.measure('m', { start: 1 }, 'a')), err(() => P.measure('m', { start: 1, end: 2, duration: 1 })), err(() => P.mark())].join(),
 P.getEntriesByType('mark').slice(0, 2).map((e) => e.name + e.startTime).join() + '|' + P.getEntriesByName('a').length + '|' + P.getEntriesByName('a', 'measure').length,
 (() => { P.clearMarks('a'); P.clearMeasures(); return P.getEntriesByType('mark').map((e) => e.name).join() + P.getEntriesByType('measure').length; })(),
 (() => { const n = P.getEntriesByType('navigation'); return [n.length, n[0] instanceof PerformanceNavigationTiming, n[0].type, n[0].initiatorType, n[0].startTime, n[0].duration, n[0].loadEventEnd, n[0].name === location.href, P.timing.loadEventEnd, P.navigation.type].join(); })(),
 [err(() => new PerformanceObserver()), err(() => new PerformanceObserver(() => 0).observe()), err(() => new PerformanceObserver(() => 0).observe({ entryTypes: ['mark'], type: 'mark' })), err(() => new PerformanceObserver(() => 0).observe({ entryTypes: ['none'] })), err(() => { const o = new PerformanceObserver(() => 0); o.observe({ type: 'mark' }); o.observe({ entryTypes: ['mark'] }); })].join(),
];
var seen = [], ob = new PerformanceObserver((l, o) => { seen.push(l.getEntries().map((e) => e.name).join('+') + (o === ob) + l.getEntriesByType('mark').length); });
ob.observe({ type: 'mark', buffered: true }); P.mark('c'); P.measure('no'); ob.observe({ type: 'measure' }); P.measure('yes'); R.push(seen.length); R.join(' ; '))JS";
    brwsr::Browser b(400, 300, true);
    b.load_html(std::string("<!doctype html><body><script>") + kCode + "</script></body>", brwsr::Url::parse("https://example.com/app/"));
    const auto eval = [&](const char* code) {
        std::string res, err;
        return b.js_engine().eval(code, &res, &err) ? res : "error: " + err;
    };
    const auto same = [](const std::string& got, const char* want) {
        if (got != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", got.c_str(), want);
        return got == want;
    };
    CHECK(same(eval("R.join(' ; ')"),
               "true,true,a,mark,5,0,1, ; true,5,7,7 ; 20,4,5,0 ; SyntaxError,TypeError,SyntaxError,InvalidAccessError,TypeError,TypeError,TypeError,TypeError ; a5,a20|2|0 ; b0 ; "
               "1,true,navigate,navigation,0,0,0,true,0,0 ; TypeError,TypeError,TypeError,none,InvalidModificationError ; 0"));
    for (int i = 0; i < 4; ++i) b.tick_frame(false, 0.02f);
    CHECK(same(eval("seen.join()"), "yes+c+btrue2"));
    CHECK(same(eval("var n = performance.getEntriesByType('navigation')[0], t = performance.timing; [n.domInteractive > 0, n.domInteractive <= n.domContentLoadedEventStart, n.domContentLoadedEventStart <= n.domContentLoadedEventEnd,"
                    "n.domContentLoadedEventEnd <= n.domComplete, n.domComplete <= n.loadEventStart, n.loadEventStart <= n.loadEventEnd, n.duration === n.loadEventEnd, t.loadEventEnd >= t.navigationStart, t.domComplete > 1e12].join()"),
               "true,true,true,true,true,true,true,true,true"));
    // Scripts take the getters from the prototypes
    CHECK(same(eval("[Object.keys(n).length, Object.getOwnPropertyDescriptor(PerformanceEntry.prototype, 'startTime').get.call(n), Object.keys(PerformanceEntry.prototype).join('+'), 'transferSize' in PerformanceResourceTiming.prototype,"
                    "n.toJSON().type, JSON.parse(JSON.stringify(n)).entryType, err(() => PerformanceEntry.prototype.name)].join()"),
               "0,0,toJSON+name+entryType+startTime+duration,true,navigate,navigation,TypeError"));
}

// HR Time 5: each window has its own clock and timeline
void test_performance_of_frames() {
    brwsr::Browser b(400, 300, true);
    b.load_html("<!doctype html><body><script>var seen = [], from = []; new PerformanceObserver((l) => l.getEntries().forEach((e) => seen.push('page ' + e.name))).observe({ type: 'mark' }); performance.mark('outer');</script>"
                "<iframe id=f srcdoc=\"<script>new PerformanceObserver((l) => l.getEntries().forEach((e) => parent.seen.push('frame ' + e.name))).observe({ entryTypes: ['mark', 'navigation'] });"
                "parent.from.push(performance.now() < parent.performance.now(), performance.mark('inner') instanceof PerformanceMark, new PerformanceMark('x').startTime <= performance.now(), performance.measure('m', 'inner').startTime >= 0);</script>\"></iframe>",
                brwsr::Url::parse("https://example.com/app/"));
    for (int i = 0; i < 4; ++i) b.tick_frame(false, 0.02f);
    const auto is = [&](const char* code, const std::string& want) {
        std::string res, err;
        if (!b.js_engine().eval(code, &res, &err)) res = "error: " + err;
        if (res != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", res.c_str(), want.c_str());
        return res == want;
    };
    CHECK(is("var P = performance, F = f.contentWindow.performance, names = (p) => p.getEntries().filter((e) => e.entryType !== 'paint').map((e) => e.entryType + ' ' + e.name).join(); from.join()", "true,true,true,true"));
    CHECK(is("names(P)", "navigation https://example.com/app/,visibility-state visible,mark outer"));
    CHECK(is("names(F)", "navigation about:srcdoc,visibility-state visible,mark inner,measure m"));
    CHECK(is("seen.sort().join()", "frame about:srcdoc,frame inner,page outer"));
    CHECK(is("[F instanceof f.contentWindow.Performance && !(F instanceof Performance), F.timeOrigin > P.timeOrigin, Math.abs(F.timeOrigin + F.now() - P.timeOrigin - P.now()) < 50, F.timing !== P.timing, F.timing.navigationStart >= P.timing.navigationStart].join()", "true,true,true,true,true"));
    CHECK(is("var n = F.getEntriesByType('navigation')[0]; [n.domInteractive > 0, n.domInteractive <= n.domContentLoadedEventStart, n.domContentLoadedEventStart <= n.domContentLoadedEventEnd, n.domContentLoadedEventEnd <= n.domComplete,"
             "n.domComplete <= n.loadEventStart, n.loadEventStart <= n.loadEventEnd, n.duration === n.loadEventEnd, F.timing.loadEventEnd >= F.timing.domInteractive].join()", "true,true,true,true,true,true,true,true"));
    CHECK(is("F.clearMarks(); [F.getEntriesByType('mark').length, P.getEntriesByType('mark').length].join()", "0,1"));
    CHECK(is("[() => new PerformanceEntry('a', 'b'), () => new PerformanceNavigationTiming(), () => Performance.prototype.now.call({}), () => Performance.prototype.timeOrigin].map((f) => { try { f(); return 'none'; } catch (e) { return e.name; } }).join()",
             "TypeError,TypeError,TypeError,TypeError"));
}

// Paint Timing 4.1: a background is a paint, a text is content
void test_paint_entries() {
    brwsr::Browser b(400, 300, true);
    b.load_html("<!doctype html><body><div id=d style='width:9px;height:9px'></div><script>var seen = []; new PerformanceObserver((l) => l.getEntries().forEach((e) => seen.push(e.name))).observe({ type: 'paint', buffered: true });"
                "var list = () => performance.getEntriesByType('paint').map((e) => [e.name, e instanceof PerformancePaintTiming, e.startTime > 0, e.duration].join(' ')).join();</script></body>", brwsr::Url::parse("https://example.com/app/"));
    const auto is = [&](const char* code, const std::string& want) {
        b.update();
        for (int i = 0; i < 4; ++i) b.tick_frame(false, 0.02f);
        std::string res, err;
        if (!b.js_engine().eval(code, &res, &err)) res = "error: " + err;
        if (res != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", res.c_str(), want.c_str());
        return res == want;
    };
    CHECK(is("var before = list(); d.style.background = 'red'; before", ""));
    CHECK(is("before = list(); d.textContent = 'x'; before", "first-paint true true 0"));
    CHECK(is("before = list(); d.textContent = 'y'; before", "first-paint true true 0,first-contentful-paint true true 0"));
    CHECK(is("[performance.getEntriesByType('paint').length, seen, PerformanceObserver.supportedEntryTypes].join()", "2,first-paint,first-contentful-paint,mark,measure,navigation,paint,resource,visibility-state"));
    b.load_html("<!doctype html><body>text</body>", brwsr::Url::parse("https://example.com/b"));
    CHECK(is("performance.getEntriesByType('paint').map((e) => e.name).join()", "first-paint,first-contentful-paint"));
}

// Clicks by scripts do what the element does, before and after the event (DOM 2.9); the values are those of Chromium
void test_script_clicks() {
    brwsr::Browser b(800, 600, true);
    CHECK(b.load_html(R"HTML(<!doctype html><form id=f action="#x"><input type=checkbox id=c><input type=checkbox id=c2><input type=radio name=r id=r1 checked><input type=radio name=r id=r2><button id=b>b</button><button id=bb type=button>b</button><input type=reset id=rs><input type=submit id=s><label id=l for=c>l</label><label id=l2>t<input type=checkbox id=c3></label><input id=tt value=a><label id=l3><button id=b3 type=button>x</button><span id=sp>s</span></label><input type=checkbox id=dis disabled><label id=l4 for=dis>d</label><button id=db disabled>q</button></form><details id=d><summary id=su>s</summary>x</details><a id=a href="#y"><i id=ai>i</i></a>
<script>
var R=[];const log=(e)=>R.push(e.type+':'+(e.target.id||e.target.localName)+(e.type=='click'&&e.target.type=='checkbox'?e.target.checked:'')+(e.isTrusted?'T':''));
for(const k of ['click','input','change','submit','reset','toggle'])document.addEventListener(k,log,true);f.addEventListener('submit',e=>{R.push('by '+(e.submitter&&e.submitter.id));e.preventDefault()});
const t=(n,fn)=>{R.push('['+n+']');try{fn()}catch(e){R.push(e.name)}};
t('c',()=>{c.click();R.push(c.checked)});t('prevent',()=>{const p=e=>{R.push('in '+c2.checked);e.preventDefault()};c2.addEventListener('click',p);c2.click();R.push(c2.checked)});
t('disp',()=>{c.dispatchEvent(new MouseEvent('click',{bubbles:true,cancelable:true}));R.push(c.checked)});t('event',()=>{c.dispatchEvent(new Event('click',{bubbles:true}));R.push(c.checked)});
t('radio',()=>{r2.click();R.push(r1.checked,r2.checked);r2.click()});t('radioprev',()=>{const p=e=>e.preventDefault();r1.addEventListener('click',p);r1.click();R.push(r1.checked,r2.checked);r1.removeEventListener('click',p)});
t('submit',()=>b.click());t('button',()=>bb.click());t('inputsubmit',()=>s.click());t('reset',()=>{tt.value='z';rs.click();R.push(tt.value,c.checked)});
t('label',()=>{l.click();R.push(c.checked)});t('label2',()=>{l2.click();R.push(c3.checked)});t('c3',()=>{c3.click();R.push(c3.checked)});t('labelspan',()=>sp.click());t('labelbutton',()=>b3.click());
t('labelprev',()=>{const p=e=>e.preventDefault();l.addEventListener('click',p);l.click();l.removeEventListener('click',p);R.push(c.checked)});
t('dis',()=>{dis.click();l4.click();db.click();R.push(dis.checked)});t('disd',()=>{dis.dispatchEvent(new MouseEvent('click',{bubbles:true}));R.push(dis.checked)});t('subdisp',()=>b.dispatchEvent(new MouseEvent('click',{bubbles:true,cancelable:true})));
t('details',()=>{su.click();R.push(d.open)});t('a',()=>{ai.click();R.push(location.hash)});t('detached',()=>{const x=document.createElement('input');x.type='checkbox';x.onclick=()=>R.push('dc'+x.checked);x.onchange=()=>R.push('dch');x.oninput=()=>R.push('din');x.click();R.push(x.checked)});
t('nested',()=>{let n=0;const h=()=>{if(n++<3)bb.click()};bb.addEventListener('click',h);bb.click();R.push(n);bb.removeEventListener('click',h)});t('detsub',()=>{const g=document.createElement('form'),h=document.createElement('button');g.append(h);g.addEventListener('submit',e=>{R.push('detsub');e.preventDefault()});h.click()});
var S=R.join(' ').replace(/ \[/g,'\n[');
</script>
<details id=d1 name=n open><summary id=s1><b id=bo>s</b><a id=sa>t</a></summary>x</details><details id=d2 name=n><summary id=s2 style="display:block;height:20px;width:100px;margin:0">s</summary><p id=px>x</p></details></body>)HTML", brwsr::Url::parse("https://example.com/")));
    std::string res, err;
    CHECK(b.js_engine().eval("S", &res, &err));
    const std::string want = R"([c] click:ctrue input:cT change:cT true
[prevent] click:c2true in true false
[disp] click:cfalse input:cT change:cT false
[event] click:cfalse false
[radio] click:r2 input:r2T change:r2T false true click:r2
[radioprev] click:r1 false true
[submit] click:b submit:fT by b
[button] click:bb
[inputsubmit] click:s submit:fT by s
[reset] click:rs reset:fT a false
[label] click:l click:ctrueT input:cT change:cT true
[label2] click:l2 click:c3trueT input:c3T change:c3T true
[c3] click:c3false input:c3T change:c3T false
[labelspan] click:sp click:b3T
[labelbutton] click:b3
[labelprev] click:l true
[dis] click:l4 false
[disd] click:distrue input:disT change:disT true
[subdisp] click:b submit:fT by b
[details] click:su true
[a] click:ai #y
[detached] dctrue true
[nested] click:bb 1
[detsub])";
    if (res != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", res.c_str(), want.c_str());
    CHECK(res == want);
    const auto same = [&](const char* code, const char* expected) {
        if (!b.js_engine().eval(code, &res, &err)) res = err;
        if (res != expected) std::fprintf(stderr, "  %s\n  got: %s\n", code, res.c_str());
        return res == expected;
    };
    // One <details> of a name is open, and there is one event for all changes of a turn
    b.js_engine().tick_timers(16.0);
    CHECK(same("R = []; bo.click(); bo.click(); bo.click(); s2.click(); s2.click(); s2.click(); [d1.open, d2.open].join()", "false,true"));
    b.js_engine().tick_timers(16.0);
    CHECK(same("R.filter(x => /toggle/.test(x)).map(x => x.slice(0, 9)).join()", "toggle:d1,toggle:d2"));
    // The user's click and keyboard
    b.update();
    const auto box = b.layout_root()->find_box(b.document()->get_element_by_id("s2"))->border_box;
    const int x = static_cast<int>(box.x) + 5, y = static_cast<int>(box.y + b.chrome_height()) + 5;
    for (const auto type : {brwsr::EventType::MouseDown, brwsr::EventType::MouseUp}) {
        brwsr::InputEvent ev;
        ev.type = type;
        ev.x = x;
        ev.y = y;
        b.handle_event(ev);
    }
    CHECK(same("String(d2.open)", "false"));
    // The button inside of an element gets the click on what it shows from outside
    CHECK(same("document.body.insertAdjacentHTML('beforeend', '<form id=f2><x-b id=xb><i id=in>t</i></x-b></form>'); xb.attachShadow({ mode: 'open' }).innerHTML = '<label><input type=checkbox><slot></slot></label>';"
               "in_ = document.getElementById('in'); in_.click(); String(xb.shadowRoot.querySelector('input').checked)", "true"));
    CHECK(same("[...xb.shadowRoot.styleSheets].length + ' ' + (xb.shadowRoot.append(Object.assign(document.createElement('style'), { textContent: 'i { top: 1px }' })), xb.shadowRoot.styleSheets[0].cssRules[0].selectorText)", "0 i"));
}

// The XMLHttpRequest Standard, with a class of the page that replaces its members; the values are those of Chromium
void test_xml_http_request() {
    brwsr::Browser b(400, 300, true);
    CHECK(b.load_html(R"HTML(<!doctype html><script>var DONE=0;var R=[];const u='data:text/plain,abc',J='data:application/json,{"a":1}';
const t=(n,f)=>{try{const v=f();R.push(n+'='+String(v))}catch(e){R.push(n+'!'+e.name)}};
const x=new XMLHttpRequest;t('send0',()=>x.send());t('hdr0',()=>x.setRequestHeader('a','b'));t('txt0',()=>'['+x.responseText+']'+'['+x.response+']'+x.status);
t('bad',()=>x.open('GET','http://['));t('badm',()=>x.open('G T','/'));t('trace',()=>x.open('TRACE','/'));
t('ro',()=>{'use strict';x.status=5;return x.status});t('ro2',()=>{x.readyState=3;return x.readyState});
t('rt',()=>{x.responseType='foo';return '['+x.responseType+']'});t('rt2',()=>{x.responseType='json';return x.responseType+x.response});t('rtt',()=>x.responseText);t('rxml',()=>x.responseXML);
t('hdrname',()=>{x.open('GET',u);x.setRequestHeader('a b','c')});t('all',()=>'['+x.getAllResponseHeaders()+']'+x.getResponseHeader('x'));
class S extends XMLHttpRequest{constructor(){super();this.s=[]}get readyState(){return super.readyState}set readyState(v){this.s.push('set'+v)}get status(){return 7}set status(v){this.s.push('st'+v)}get responseText(){return 'mine'}}
const ev=(x,n)=>{const l=[];for(const k of ['readystatechange','loadstart','progress','load','loadend','error','abort','timeout'])x.addEventListener(k,e=>l.push(k+(k=='readystatechange'?x.readyState:k=='loadstart'||k=='error'?'':e.loaded+'/'+e.total+e.lengthComputable)));x.onload=e=>l.push('on'+e.target.status);return l};
const go=(n,x,f)=>new Promise(ok=>{const l=ev(x);x.addEventListener('loadend',()=>{t(n,()=>l.join()+'|'+x.status+x.statusText+'|'+(x.responseType&&x.responseType!='text'?x.response instanceof Blob?'{}':JSON.stringify(x.response):x.responseText));ok()});f(x)});
(async()=>{
await go('sub',new S,x=>{x.open('GET',u);x.setRequestHeader('a','b');x.send();R.push('own'+x.s.join())});
await go('json',new XMLHttpRequest,x=>{x.open('GET',J);x.responseType='json';x.send();});
await go('blob',new XMLHttpRequest,x=>{x.open('GET',J);x.responseType='blob';x.send();});
await go('abort',new XMLHttpRequest,x=>{x.open('GET',u);x.send();x.abort();t('ab',()=>x.readyState)});
await go('empty',new XMLHttpRequest,x=>{x.open('GET','data:,');x.send()});
await go('err',new XMLHttpRequest,x=>{x.open('GET','blob:nothing');x.send()});
t('late',()=>{const y=new XMLHttpRequest,l=ev(y);y.open('GET',u,false);y.send();const a=l.join()+y.responseText;try{y.responseType='json'}catch(e){return a+e.name}return a});
t('syncerr',()=>{const y=new XMLHttpRequest;y.open('GET','blob:nothing',false);y.send()});
t('synctype',()=>{const y=new XMLHttpRequest;y.open('GET',u,false);y.responseType='json'});
t('reopen',()=>{const y=new XMLHttpRequest,l=ev(y);y.open('GET',u);y.open('GET',u);return l.join()});
t('mime',()=>{const y=new XMLHttpRequest;y.open('GET',u,false);y.overrideMimeType('text/x');y.send();y.overrideMimeType('a')});
t('xml',()=>{const y=new XMLHttpRequest;y.open('GET','data:text/xml,<a><b/></a>',false);y.send();return y.responseXML.documentElement.localName});
DONE=1})();
</script>)HTML", brwsr::Url::parse("https://example.com/")));
    std::string res, err;
    for (int i = 0; i < 400 && (!b.js_engine().eval("String(DONE)", &res, &err) || res != "1"); ++i) {
        b.js_engine().tick_timers(4.0);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(b.js_engine().eval("R.join('\\n')", &res, &err));
    const std::string want = R"(send0!InvalidStateError
hdr0!InvalidStateError
txt0=[][]0
bad!SyntaxError
badm!SyntaxError
trace!SecurityError
ro!TypeError
ro2=0
rt=[]
rt2=jsonnull
rtt!InvalidStateError
rxml!InvalidStateError
hdrname!SyntaxError
all=[]null
own
sub=readystatechange1,loadstart,readystatechange2,readystatechange3,progress3/3true,readystatechange4,load3/3true,on7,loadend3/3true|7OK|mine
json=readystatechange1,loadstart,readystatechange2,readystatechange3,progress7/7true,readystatechange4,load7/7true,on200,loadend7/7true|200OK|{"a":1}
blob=readystatechange1,loadstart,readystatechange2,readystatechange3,progress7/7true,readystatechange4,load7/7true,on200,loadend7/7true|200OK|{}
abort=readystatechange1,loadstart,readystatechange4,abort0/0false,loadend0/0false|0|
ab=0
empty=readystatechange1,loadstart,readystatechange2,readystatechange4,load0/0false,on200,loadend0/0false|200OK|
err=readystatechange1,loadstart,readystatechange4,error,loadend0/0false|0|
late=readystatechange1,readystatechange4,load3/3true,on200,loadend3/3trueabcInvalidStateError
syncerr!NetworkError
synctype!InvalidAccessError
reopen=readystatechange1
mime!InvalidStateError
xml=a)";
    if (res != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", res.c_str(), want.c_str());
    CHECK(res == want);
    CHECK(b.js_engine().eval("{ const x = new XMLHttpRequest(), log = []; x.onload = null; x.addEventListener('a', () => log.push(2)); x.onload = () => log.push(1); x.addEventListener('load', () => log.push(3));"
                             "x.onload = () => log.push(4); x.dispatchEvent(new Event('load')); x.onload = null; x.dispatchEvent(new Event('load')); [log, x.onload, Object.keys(x).length].join('|') }", &res, &err));
    CHECK(res == "4,3,3||0");
}

// Scopes of on<type> attributes and onerror; the values are those of Chromium
void test_event_handler_scopes() {
    brwsr::Browser b(400, 300, true);
    CHECK(b.load_html(R"HTML(<!doctype html><title>doc</title><body onerror="R.push('body', typeof source, typeof lineno, error && error.name, typeof title, String(event).slice(0, 12)); return true"><form id=f name=fo title=form><input id=i name=nm onclick="R.push(typeof nm, type, this === i, form === f, URL === document.URL, typeof forms, event.type, typeof after, typeof remove)"><input name=title2><button type=button id=b2 onclick="R.push(title2.name, name, title, action === f.action, typeof elements)"></button></form><div id=d title=T onclick="title = 'x'; own = 5; var loc = 6; R.push(title, id, tagName, typeof loc)"></div><link id=l rel=x media=print onload="media = 'all'; return false"><p id=p onclick="'use strict'; R.push(this === undefined, arguments.length)"></p><div id=bad onclick="}); R.push('broken'); (function(){"></div>
<script>var R = [];
i.dispatchEvent(new Event('click')); d.dispatchEvent(new Event('click')); b2.dispatchEvent(new Event('click')); R.push(d.title, window.title, window.own, window.loc);
{ const e = new Event('load', { cancelable: true }); R.push(l.dispatchEvent(e), l.media); p.dispatchEvent(new Event('click')); }
R.push(d.onclick.name, d.onclick.length, d.onclick.toString().replace(/\n/g, '~'), d.onclick === d.onclick);
{ const say = (e) => { e.preventDefault(); }; window.addEventListener('error', say); R.push(bad.onclick); bad.dispatchEvent(new Event('click')); window.removeEventListener('error', say); }
R.push('|'); window.dispatchEvent(new ErrorEvent('error', { message: 'made', lineno: 3, error: new Error('mine'), cancelable: true }));
R.push('|'); for (const C of [Element, Document, DocumentFragment, CharacterData, DocumentType]) R.push(Object.keys(C.prototype[Symbol.unscopables]).filter(k => /^(after|append|before|prepend|remove|replace.*|slot)$/.test(k)).sort().join('+'));
R.push('|', typeof Notification, typeof navigator.geolocation.getCurrentPosition, 'geolocation' in navigator);
{ const old = window.onerror; window.onerror = (m, s, l, c, e) => { R.push('on', m, e.message); return true; }; setTimeout(() => { setTimeout(() => { window.onerror = null; document.body.onerror = old; throw new Error('second'); }, 0); setTimeout(() => { navigator.permissions.query({ name: 'nonsense' }).catch((e) => { R.push(e.name); window.DONE = 1; }); }, 20); throw new Error('first'); }, 0); }
</script>
)HTML", brwsr::Url::parse("https://example.com/")));
    std::string res, err;
    for (int i = 0; i < 400 && (!b.js_engine().eval("String(window.DONE)", &res, &err) || res != "1"); ++i) {
        b.js_engine().tick_timers(4.0);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(b.js_engine().eval("R.join(' ').replace(/ +/g, ' ').replace(/ \\| /g, '\\n|\\n')", &res, &err));
    const std::string want = R"(object text true true true object click undefined undefined x d DIV number title2 true object x 5 false all false 1 onclick 1 function onclick(event) {~title = 'x'; own = 5; var loc = 6; R.push(title, id, tagName, typeof loc)~} true body string number SyntaxError undefined Uncaught Syn
|
body string number Error undefined made
|
after+append+before+prepend+remove+replaceChildren+replaceWith+slot append+prepend+replaceChildren append+prepend+replaceChildren after+before+remove+replaceWith after+before+remove+replaceWith
|
function function true on Uncaught Error: first first body string number Error undefined Uncaught Err TypeError)";
    if (res != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", res.c_str(), want.c_str());
    CHECK(res == want);
}

// HTML 4.13.5 and 4.13.7; the values are those of Chromium
void test_element_internals() {
    brwsr::Browser b(400, 300, true);
    CHECK(b.load_html(R"HTML(<body><style>b-b:state(on) { color: rgb(1, 2, 3); } b-b:disabled { top: 5px; } b-b:enabled { top: 6px; }</style>
<form id=f><fieldset id=fs><b-b name=n id=b1></b-b></fieldset><label id=l>t <b-b id=b2 name=m></b-b></label><b-b id=b0></b-b></form><n-n id=n1></n-n><t-t id=t1></t-t><script>
var R = [], t = (f) => { try { const v = f(); return v && v.nodeType ? v.localName + '#' + v.id : String(v); } catch (e) { return e.name; } }, take = () => R.splice(0).join();
addEventListener('error', (e) => { R.push('ERR ' + e.message.replace(/^Uncaught /, '')); e.preventDefault(); });
class B extends HTMLElement {
  static formAssociated = true; static observedAttributes = ['disabled'];
  constructor() { super(); this.i = this.attachInternals(); this.attachShadow({ mode: 'closed' }); }
  log(x) { R.push((this.id || '?') + ' ' + x); }
  connectedCallback() { this.log('con'); } disconnectedCallback() { this.log('dis'); } attributeChangedCallback(n, a, b) { this.log(n + ' ' + b); }
  formAssociatedCallback(x) { this.log('in ' + (x && x.id)); } formDisabledCallback(x) { this.log('off ' + x); } formResetCallback() { this.log('reset'); }
}
customElements.define('b-b', B); customElements.define('n-n', class extends HTMLElement { constructor() { super(); this.i = this.attachInternals(); } });
var i = b1.i, fd = () => JSON.stringify([...new FormData(f)].map(([k, v]) => [k, v instanceof File ? 'F:' + v.name : v]));
</script></body>)HTML", brwsr::Url::parse("https://example.com/")));
    const auto same = [&](const char* code, const char* want) {
        std::string res, err;
        if (!b.js_engine().eval(code, &res, &err)) res = err;
        if (res != want) std::fprintf(stderr, "  %s\n  got:  %s\n  want: %s\n", code, res.c_str(), want);
        CHECK(res == want);
    };
    same("take()", "b1 con,b1 in f,b2 con,b2 in f,b0 con,b0 in f");
    same("fs.disabled = true; R.push(getComputedStyle(b1).top, getComputedStyle(b2).top, getComputedStyle(n1).top, i.willValidate); fs.disabled = false; b1.setAttribute('disabled', ''); b1.removeAttribute('disabled'); take()",
         "b1 off true,5px,6px,auto,false,b1 off false,b1 disabled ,b1 off true,b1 disabled null,b1 off false");
    same("var x = document.createElement('b-b'); x.id = 'x'; f.append(x); x.remove(); document.body.append(x); x.setAttribute('form', 'f'); x.remove(); take()", "x con,x in f,x dis,x in null,x con,x in f,x dis,x in null");
    same("[t(() => i.form), i.labels.length, t(() => b2.i.labels[0]), t(() => l.control), i.shadowRoot instanceof ShadowRoot, i, n1.i.shadowRoot, f.elements.length].join()",
         "form#f,0,label#l,b-b#b2,true,[object ElementInternals],,4");
    same("['form', 'validity', 'validationMessage', 'willValidate', 'labels'].map((k) => t(() => n1.i[k])).join() + t(() => n1.i.setFormValue('a')) + t(() => n1.i.setValidity({})) + t(() => n1.i.checkValidity())",
         "NotSupportedError,NotSupportedError,NotSupportedError,NotSupportedError,NotSupportedErrorNotSupportedErrorNotSupportedErrorNotSupportedError");
    same("class D extends HTMLElement { static disabledFeatures = ['internals', 'shadow']; } customElements.define('d-d', D);"
         "[() => b1.attachInternals(), () => document.createElement('div').attachInternals(), () => document.createElement('u-u').attachInternals(), () => new ElementInternals, () => new CustomStateSet,"
         "() => new D().attachInternals(), () => new D().attachShadow({ mode: 'open' })].map(t).join()",
         "NotSupportedError,NotSupportedError,NotSupportedError,TypeError,TypeError,NotSupportedError,NotSupportedError");
    // What is sent
    same("R.push(fd()); i.setFormValue('v1'); b2.i.setFormValue(''); b0.i.setFormValue('noname'); R.push(fd()); var e = new FormData(); e.append('p', '1'); e.append('q', new File(['x'], 'y')); b0.i.setFormValue(e); e.append('r', 2);"
         "i.setFormValue(null); b2.i.setFormValue(new File([''], 'z')); R.push(fd()); b2.setAttribute('disabled', ''); R.push(fd()); b2.removeAttribute('disabled'); R.push(t(() => i.setFormValue())); take()",
         "[],[[\"n\",\"v1\"],[\"m\",\"\"]],[[\"m\",\"F:z\"],[\"p\",\"1\"],[\"q\",\"F:y\"]],b2 disabled ,b2 off true,[[\"p\",\"1\"],[\"q\",\"F:y\"]],b2 disabled null,b2 off false,TypeError");
    // Validity
    same("b1.addEventListener('invalid', (ev) => R.push('invalid ' + ev.cancelable + ev.bubbles)); [i.validity, i.validity.valid, i.validity === i.validity, t(() => i.setValidity({ valueMissing: true })), i.setValidity({ valueMissing: true }, 'msg'),"
         "i.validity.valueMissing, i.validity.valid, i.validity.customError, i.validationMessage, i.checkValidity(), i.reportValidity(), f.checkValidity(), take()].join()",
         "[object ValidityState],true,true,TypeError,,true,false,false,msg,false,false,false,invalid truefalse,invalid truefalse,invalid truefalse");
    same("[t(() => i.setValidity({ customError: true }, 'm2', document.body)), t(() => i.setValidity({ customError: true }, 'm3', b1)), i.validationMessage, i.setValidity({}), i.validity.valid, i.validationMessage, f.checkValidity(),"
         "(b1.setAttribute('readonly', ''), i.willValidate), (b1.removeAttribute('readonly'), i.willValidate)].join()",
         "NotFoundError,NotFoundError,msg,,true,,true,false,true");
    // States
    same("var s = i.states; [s, s.size, s === i.states, (s.add('on'), s.has('on')), getComputedStyle(b1).color, b1.matches(':state(on)'), b1.matches(':state(off)'), (s.add('--x'), s.size), [...s].join('/'), s.delete('on'), s.delete('on'),"
         "getComputedStyle(b1).color, b1.matches(':state( --x )'), (s.clear(), s.size), t(() => b1.matches(':state()')), s instanceof Set].join()",
         "[object CustomStateSet],0,true,true,rgb(1, 2, 3),true,false,2,on/--x,true,false,rgb(0, 0, 0),true,0,SyntaxError,false");
    same("[i.role, (i.role = 'button', i.role), i.ariaLabel, (i.ariaLabel = 5, i.ariaLabel), b1.getAttribute('role'), b1.ariaLabel, (i.ariaLabel = null, i.ariaLabel)].join()", ",button,,5,,,");
    same("f.reset(); take()", "b1 reset,b2 reset,b0 reset");
    same("l.addEventListener('click', (ev) => R.push('label ' + ev.target.localName)); b2.addEventListener('click', () => R.push('b2')); l.click(); take()", "label label,b2,label b-b");
    // Errors in the methods of the page are reported, and what failed is not defined
    same("class T extends HTMLElement { constructor() { super(); throw new Error('boom'); } connectedCallback() { R.push('T con'); } } customElements.define('t-t', T); R.push(t1 instanceof T, t1.matches(':defined'));"
         "var c = document.createElement('t-t'); R.push(c.localName, c instanceof T, c instanceof HTMLUnknownElement); take()", "ERR Error: boom,true,false,ERR Error: boom,t-t,false,true");
    same("class A extends HTMLElement { static observedAttributes = ['a']; attributeChangedCallback() { throw new Error('ac'); } disconnectedCallback() { throw new Error('dc'); } } customElements.define('a-a', A);"
         "var a = new A(); a.setAttribute('a', 1); document.body.append(a); a.remove(); take()", "ERR Error: ac,ERR Error: dc");
}

// HTML 8.1.6.5: import() in any script, also in functions that are compiled when they are called first
// ECMAScript 16.2: module code is strict, has no `this` and sees nothing of a loader
void test_module_code() {
    brwsr::Browser b(200, 100, true);
    b.load_html("<script type=module>const f = function () { return this; }; var got = [this, f(), typeof exports, typeof module, typeof require, typeof __filename].join(); try { undeclared = 1; } catch (e) { got += e.name; } window.got = got;</script>"
                "<script>import(URL.createObjectURL(new Blob(['export const a = 1; export default 2;'], { type: 'text/javascript' }))).then(m => window.ns = [Object.prototype.toString.call(m), Object.getPrototypeOf(m), Object.keys(m).sort(), 'hasOwnProperty' in m].join());</script>",
                brwsr::Url::parse("https://example.com/"));
    const auto run = [&](const char* code) { std::string out; b.js_engine().eval(code, &out); return out; };
    for (int i = 0; i < 20 && run("typeof ns") != "string"; ++i) b.js_engine().tick_timers(20.0);
    CHECK(run("got") == ",,undefined,undefined,undefined,undefinedReferenceError");
    CHECK(run("ns") == "[object Module],,a,default,false");
}

void test_dynamic_import() {
    Page p("<html><head><base href='/base/'></head><body><b id=b onclick=\"got('click', import('./click.js'))\"></b></body></html>");
    std::vector<std::string> urls;
    p.js.set_module_fetcher([&](std::string_view url, brwsr::JsModuleText& out) {
        std::string& code = out.code;
        urls.emplace_back(url);
        code = "export default 'm'; export const where = import.meta.url; export const next = () => import('./next.js');";
        return url.find("missing") == std::string_view::npos;
    });
    const auto run = [&](const std::string& code, const char* url) {
        std::string err;
        const bool ok = p.js.eval(code, nullptr, &err, url);
        if (!ok) std::fprintf(stderr, "  %s\n", err.c_str());
        for (int i = 0; i < 4; ++i) p.js.tick_timers(20.0);
        return ok;
    };
    p.eval("var seen = {}, got = (k, v) => v.then(m => { seen[k] = m.default + ' ' + m.where; return m; }, e => { seen[k] = e.name; });");
    std::string fill = "var fill = [";
    for (int i = 0; i < 20000; ++i) fill += "function () { return " + std::to_string(i) + " + 1; },";
    CHECK(run(fill + "0]; function late(s) { return import(s); } setTimeout(() => got('late', late('./late.js')).then(m => got('next', m.next())), 1);", "https://cdn.example.com/js/app.js"));
    CHECK(p.expect("seen.late", "m https://cdn.example.com/js/late.js"));
    CHECK(p.expect("seen.next", "m https://cdn.example.com/js/next.js"));
    CHECK(run("got('inline', import('./in.js')); got('root', import('/r.js')); got('eval', eval(\"import('./ev.js')\")); got('fn', new Function(\"return import('./fn.js')\")()); b.click();", ""));
    CHECK(p.expect("[seen.inline, seen.root, seen.eval, seen.fn, seen.click].join()",
                   "m https://example.com/base/in.js,m https://example.com/r.js,m https://example.com/base/ev.js,m https://example.com/base/fn.js,m https://example.com/base/click.js"));
    urls.clear();
    CHECK(run("got('bare', import('fs')); got('dots', import('.x')); got('missing', import('./missing.js')); got('sym', import(Symbol())); got('throws', import({ toString() { throw new RangeError('x'); } }))", ""));
    CHECK(p.expect("[seen.bare, seen.dots, seen.missing, seen.sym, seen.throws, typeof require, typeof __rv_dyn_import].join()", "TypeError,TypeError,TypeError,TypeError,RangeError,undefined,undefined"));
    CHECK(urls == std::vector<std::string>{"https://example.com/base/missing.js"});

    brwsr::Browser b(200, 100, true);
    CHECK(b.load_html("<script>var got = ''; import(URL.createObjectURL(new Blob([\"export default 'blob'\"], { type: 'text/javascript' }))).then(m => got = m.default, e => got = e.message);</script>", brwsr::Url::parse("https://example.com/")));
    for (int i = 0; i < 4; ++i) b.tick_frame(false, 0.02f);
    std::string res;
    CHECK(b.js_engine().eval("got", &res) && res == "blob");
}

// Libraries look for the names of CommonJS: a module does not have them, and no `this`
void test_module_names() {
    Page p("<html><body></body></html>");
    p.js.set_module_fetcher([&](std::string_view, brwsr::JsModuleText& out) {
        std::string& code = out.code;
        code = "export const a = 1; export default class D {} export { f as g }; function f() { return exports; } var exports = 'own';"
               "!function (t, e) { typeof exports === 'object' && typeof module === 'object' ? module.exports = e() : t ? t.lib = 1 : globalThis.lib = e() }(this, () => 'umd');"
               "globalThis.seen = [typeof this, typeof module, typeof require, typeof __filename, typeof __dirname].join();";
        return true;
    });
    p.eval("var names; import('./m.js').then(m => { names = Object.keys(m).filter(k => k !== '__esModule').sort().join() + m.a + m.g() + m.default.name; }, e => { names = String(e.stack); });");
    for (int i = 0; i < 4; ++i) p.js.tick_timers(20.0);
    CHECK(p.expect("names", "a,default,g1ownD"));
    CHECK(p.expect("seen + lib", "undefined,undefined,undefined,undefined,undefinedumd"));
}

// Two changed elements with slots below an element that changed as well
void test_restyle_inside_changed_host() {
    brwsr::Browser b(400, 300, true);
    CHECK(b.load_html("<body><div id=h><i>x</i><b slot=n>y</b></div><script>var s = h.attachShadow({mode: 'open'}); s.innerHTML = '<div><p><slot></slot></p><p><slot name=n></slot></p></div>';"
                      "var [p, q] = s.querySelectorAll('p'), c = (e) => getComputedStyle(e).color; c(p); h.style.color = 'red'; p.style.color = 'lime'; q.style.color = 'blue';"
                      "var R = [c(h), c(p), c(q), c(h.firstChild), c(h.lastChild), c(p.parentNode)].join(' ');</script></body>", brwsr::Url::parse("https://example.com/")));
    std::string res;
    CHECK(b.js_engine().eval("R", &res) && res == "rgb(255, 0, 0) rgb(0, 255, 0) rgb(0, 0, 255) rgb(0, 255, 0) rgb(0, 0, 255) rgb(255, 0, 0)");
}

// The values are those of Chromium
void test_type_property() {
    brwsr::Browser b(400, 300, true);
    CHECK(b.load_html("<body onerror=\"R.push(this === window, typeof title, error.name); return true\"><div id=bad onclick='foo('></div><input id=i>"
                      "<script>var R = []; R.push(String(bad.onclick)); R.push(String(bad.onclick)); bad.dispatchEvent(new Event('click')); const e = document.createElement('input');"
                      "for (const t of ['', 'zzz', 'TEXT', 'image', 'Number', 'week', 'datetime']) { e.setAttribute('type', t); R.push(e.type); } e.type = 'bogus'; R.push(i.type, e.type, e.getAttribute('type'));"
                      "for (const h of ['<button>', '<button type=zz>', '<button type=RESET>', '<textarea>', '<select>', '<select multiple>', '<fieldset>', '<output>', '<object type=a/b>', '<a type=x>', '<div>', '<ol type=A>', '<style>']) {"
                      "const d = document.createElement('div'); d.innerHTML = h; R.push(String(d.firstChild.type)); }</script>", brwsr::Url::parse("https://example.com/")));
    std::string res;
    CHECK(b.js_engine().eval("R.join(' ')", &res));
    const std::string want = "true undefined SyntaxError null null text text text image number week text text text bogus submit submit reset textarea select-one select-multiple fieldset output a/b x undefined A ";
    if (res != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", res.c_str(), want.c_str());
    CHECK(res == want);
}

// HTML 4.10.3: the controls of a form by index, id and name; the values are those of Chromium
void test_form_named_properties() {
    brwsr::Browser b(400, 300, true);
    CHECK(b.load_html("<form id=f action=/go><input name=q value=1><input name=action value=mine><input type=radio name=r value=a><input type=radio name=r value=b checked><input type=image name=pic>"
                      "<img name=q id=im><select id=s name=t></select><button name=submit></button><fieldset id=fs></fieldset></form><input form=f name=out><input name=no>"
                      "<script>var R = []; const t = (v) => R.push(v && v.nodeType ? v.localName + '#' + (v.id || v.name) : v instanceof RadioNodeList ? 'list' + v.length + v.value : typeof v);"
                      "for (const n of ['q', 'action', 'r', 'pic', 'im', 's', 't', 'submit', 'fs', 'out', 'no', 'method', '0', '1', '99', '01', 'elements']) t(f[n]);"
                      "R.push(f.length, 'q' in f, 'no' in f, 'zz' in f, f.hasOwnProperty('q'), f.getAttribute('action'), Object.getPrototypeOf(f) === HTMLFormElement.prototype);"
                      "f.q.name = 'q2'; t(f.q2); f.out.removeAttribute('form'); t(f.out); f.t.remove(); t(f.t); f.append(document.createElement('textarea')); f.lastChild.name = 'late'; t(f.late);"
                      "const g = document.createElement('form'); g.innerHTML = '<input name=x>'; t(g.x); g.firstChild.name = 'y'; t(g.y); with (f) t(late); R.push([...new FormData(f).keys()].join('+')); HTMLFormElement.prototype.submit.name;"
                      "</script>", brwsr::Url::parse("https://example.com/")));
    std::string res;
    CHECK(b.js_engine().eval("R.join(' ')", &res));
    const std::string want = "input#q input#action list2b undefined img#im select#s select#s button#submit fieldset#fs input#out undefined string input#q input#action undefined undefined object 8 true false false true /go true input#q2 undefined undefined textarea#late input#x input#y textarea#late q2+action+r+late";
    if (res != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", res.c_str(), want.c_str());
    CHECK(res == want);
}

// Web IDL: the options are converted in the order of their names, then the address is parsed
void test_worker_options() {
    Page p("<html><body></body></html>");
    p.eval("var log = [], spy = (o) => new Proxy(o, { get(t, k) { log.push(k); return t[k]; } }), fails = (...a) => { try { new Worker(...a); return 'none'; } catch (e) { return e.name + (e instanceof DOMException ? '!' : ''); } }; 0");
    CHECK(p.expect("fails('http://[', spy({})) + ' ' + log.splice(0).join()", "SyntaxError! credentials,name,type"));
    CHECK(p.expect("fails('http://[', spy({ type: 'x' })) + ' ' + log.splice(0).join()", "TypeError credentials,name,type"));
    CHECK(p.expect("fails('http://[', spy({ credentials: 'x' })) + ' ' + log.splice(0).join()", "TypeError credentials"));
    CHECK(p.expect("var tested = false; fails('http://[', { get type() { tested = true; return 'module'; } }) + tested", "SyntaxError!true"));
    CHECK(p.expect("[fails(), fails('http://[', 5), fails('http://[', null), fails('http://[', { name: Symbol() }), fails(Symbol()), fails('http://[', { type: { toString: () => 'classic' }, credentials: 'omit' }),"
                   "fails({ toString() { throw new RangeError(); } }, spy({})), log.length].join()",
                   "TypeError,TypeError,SyntaxError!,TypeError,TypeError,SyntaxError!,RangeError,0"));
}

// A Worker says of the browser what its page says, and both say what core/defaults.h has
void test_navigator_of_workers() {
    for (const bool touch : {false, true}) {
        brwsr::Browser b(400, 300, true, touch ? brwsr::DeviceProfile::Mobile : brwsr::DeviceProfile::Desktop);
        CHECK(b.load_html(R"HTML(<script>var got = '', names = ['appCodeName', 'appName', 'appVersion', 'platform', 'product', 'userAgent', 'language', 'languages', 'onLine', 'hardwareConcurrency', 'deviceMemory', 'userAgentData'];
const all = "async (n, names) => JSON.stringify([...names.map((k) => [k, n[k]]), await n.userAgentData.getHighEntropyValues([]), Intl.DateTimeFormat().resolvedOptions().locale])";
const w = new Worker(URL.createObjectURL(new Blob(["(" + all + ")(navigator, " + JSON.stringify(names) + ").then((s) => postMessage([s, Object.keys(Object.getPrototypeOf(navigator)).join()]))"])));
w.onmessage = async (e) => { const more = e.data[1].split(',').filter((k) => !names.includes(k));
  got = [e.data[0] === await (0, eval)(all)(navigator, names), names.every((k) => navigator[k] !== undefined), more.filter((k) => !(k in navigator)).join(), navigator.userAgent, navigator.platform, navigator.userAgentData.platform,
    navigator.languages, navigator.language, navigator.hardwareConcurrency, navigator.deviceMemory, navigator.vendor, navigator.userAgentData.brands.some((b) => b.brand === 'Chromium' && b.version === ')HTML"
            BRWSR_CHROME_MAJOR R"HTML('), navigator.appCodeName, navigator.product, navigator.productSub, navigator.vendorSub].join('|'); };</script>)HTML", brwsr::Url::parse("https://example.com/")));
        std::string res;
        for (int i = 0; i < 300 && res.empty(); ++i) {
            b.tick_frame(false, 1.0f / 60.0f);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            b.js_engine().eval("got", &res);
        }
        const std::string want = std::string("true|true||") + (touch ? std::string(brwsr::kUserAgentMobile) + "|" BRWSR_MOBILE_NAVIGATOR_PLATFORM "|" BRWSR_MOBILE_UADATA_PLATFORM
                                                                     : std::string(brwsr::kUserAgentDesktop) + "|" BRWSR_NAVIGATOR_PLATFORM "|" BRWSR_UADATA_PLATFORM) +
                                 "|" BRWSR_LANGUAGES "|" BRWSR_LANGUAGE "|" BRWSR_CPU_CORES "|" BRWSR_MEMORY_GB "|" BRWSR_VENDOR "|true|Mozilla|Gecko|20030107|";
        if (res != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", res.c_str(), want.c_str());
        CHECK(res == want);
    }
}

// Scripts of Workers as blob: addresses; what they send comes into `got`
void test_worker_scope() {
    Page p("<html><body></body></html>");
    p.eval("var got = [], blob = (s) => URL.createObjectURL(new Blob([s], { type: 'text/javascript' })), run = (s, o) => { const w = new Worker(blob(s), o); w.onmessage = (e) => got.push(e.data);"
           "w.onerror = (e) => { got.push('error ' + e.message); e.preventDefault(); }; return w; };");
    const auto result = [&](const char* start, const char* want) {
        p.eval("got.length = 0");
        p.eval(start);
        for (int i = 0; i < 12; ++i) p.js.tick_timers(20.0);
        return p.expect("got.join('|')", want);
    };
    CHECK(result("run('const has = (l) => l.split(\" \").filter((n) => n in self).join(); postMessage(has(\"window document parent top localStorage HTMLElement Element Node Window alert history screen DOMParser MediaSource CSS\"));"
                 "var mine = 1; createImageBitmap; WebGLRenderingContext; indexedDB; ReadableStream; if (mine !== 1 || typeof has !== \"function\") postMessage(\"lost\"); postMessage(has(\"CanvasRenderingContext2D HTMLElement MediaSource\"));"
                 "postMessage(\"XMLHttpRequest OffscreenCanvas indexedDB caches TextDecoder FileReader ImageData WebSocket BroadcastChannel MessageChannel Worker crypto structuredClone performance onmessage importScripts\".split(\" \").filter((n) => !(n in self)).join())')",
                 "||"));
    CHECK(result("run('postMessage([self instanceof DedicatedWorkerGlobalScope, String(self), self === globalThis, name, typeof navigator.userAgent, String(navigator), location.protocol, self.origin].join())', { name: 'n1' })",
                 "true,[object DedicatedWorkerGlobalScope],true,n1,string,[object WorkerNavigator],blob:,https://example.com"));
    CHECK(result("run('indexedDB; postMessage(Object.keys(self).filter((n) => n[0] < \"a\").join() + crossOriginIsolated + (typeof Blob))')", "falsefunction"));
    CHECK(result("run('setTimeout(() => postMessage(\"timer\"), 30); Promise.resolve().then(() => postMessage(\"micro\")); postMessage(\"script\")')", "script|micro|timer"));
    CHECK(result("run('importScripts(\"' + blob('var a = 1; function f() { return a + 1; }') + '\"); postMessage(f()); try { importScripts(\"blob:x\"); } catch (e) { postMessage(e.name); }')", "2|NetworkError"));
    CHECK(result("run('onmessage = (e) => { e.ports[0].postMessage(e.data + 1); }').postMessage(1, [(() => { const c = new MessageChannel(); c.port1.onmessage = (e) => got.push('port ' + e.data); return c.port2; })()])", "port 2"));
    CHECK(result("run('const w = new Worker(URL.createObjectURL(new Blob([\"postMessage(7)\"]))); w.onmessage = (e) => postMessage(e.data + 1);')", "8"));
    CHECK(result("run('postMessage(1); close(); postMessage(2); setTimeout(() => postMessage(3), 0)')", "1|2"));
    CHECK(result("run('postMessage(1); throw new Error(\"bad\")'); run('self.onerror = () => true; throw 1'); run('onmessage = () => x.y').postMessage(0); new Worker('blob:none').onerror = (e) => { got.push(e.constructor.name); setTimeout(() => got.sort(), 100); }",
                 "1|Event|error Uncaught Error: bad|error Uncaught ReferenceError: x is not defined"));
    CHECK(result("const w = run('onmessage = () => postMessage(1)'); w.postMessage(0); w.terminate(); w.postMessage(0)", ""));
    CHECK(result("run('const c = new OffscreenCanvas(3, 2), x = c.getContext(\"2d\"); postMessage([x.canvas === c, x.canvas.width, x.getImageData(0, 0, x.canvas.width, x.canvas.height).data.length].join())')", "true,3,24"));
    CHECK(result("run('const c = new OffscreenCanvas(2, 2), x = c.getContext(\"2d\"); x.fillStyle = \"#102030\"; x.fillRect(0, 0, 2, 2); postMessage(x.getImageData(1, 1, 1, 1).data.join()); c.convertToBlob().then((b) => postMessage(b.type + (b.size > 50)))')",
                 "16,32,48,255|image/pngtrue"));
    CHECK(result("run('fetch(\"' + blob('text') + '\").then((r) => r.text()).then((t) => { postMessage(t); const x = new XMLHttpRequest(); x.open(\"GET\", \"data:,xhr\"); x.onload = () => postMessage(x.responseText); x.send(); })')", "text|xhr"));
}

// The values are those of Chromium, except for the charset of the type, which the File API asks for
void test_file_reader_sync() {
    Page p("<html><body></body></html>");
    p.eval(R"JS(var got = null; const w = new Worker(URL.createObjectURL(new Blob([`
        const r = new FileReaderSync(), out = [], b = new Blob(['a\u00e4\u20ac'], { type: 'text/x' });
        const say = (f) => { try { const v = f(); out.push(v instanceof ArrayBuffer ? 'buffer ' + new Uint8Array(v).join() : v); } catch (e) { out.push(e.name); } };
        say(() => r.readAsText(b)); say(() => r.readAsText(b, 'iso-8859-1')); say(() => r.readAsText(b, 'nonsense')); say(() => r.readAsArrayBuffer(b)); say(() => r.readAsBinaryString(b)); say(() => r.readAsDataURL(b));
        say(() => r.readAsDataURL(new Blob(['x']))); say(() => r.readAsDataURL(new Blob([], { type: 'a/b' }))); say(() => r.readAsText(new File(['f'], 'n'))); say(() => r.readAsText(b.slice(0, 1)));
        say(() => r.readAsText(new Blob([new Uint8Array([0xff, 0xfe, 0x41, 0])]))); say(() => r.readAsText(new Blob([new Uint8Array([0xe4])], { type: 'text/plain;charset=latin1' })));
        say(() => r.readAsText('x')); say(() => r.readAsText()); say(() => FileReaderSync()); say(() => String(r) + FileReaderSync.length + r.readAsText.length + Object.getOwnPropertyNames(FileReaderSync.prototype).sort());
        postMessage(out);`]))); w.onmessage = (e) => { got = e.data; }; 0)JS");
    for (int i = 0; i < 12; ++i) p.js.tick_timers(20.0);
    CHECK(p.expect("typeof FileReaderSync + (got && got.length)", "undefined16"));
    const char* want[] = {"aä€", "aÃ¤â‚¬", "aä€", "buffer 97,195,164,226,130,172", "a\u00c3\u00a4\u00e2\u0082\u00ac", "data:text/x;base64,YcOk4oKs", "data:application/octet-stream;base64,eA==", "data:a/b;base64,", "f", "a",
                          "A", "ä", "TypeError", "TypeError", "TypeError", "[object FileReaderSync]01constructor,readAsArrayBuffer,readAsBinaryString,readAsDataURL,readAsText"};
    for (size_t i = 0; i < std::size(want); ++i) CHECK(p.expect(("got[" + std::to_string(i) + "]").c_str(), want[i]));
}

void test_canvas_to_blob() {
    Page p("<html><body><canvas id=c width=3 height=2></canvas></body></html>");
    p.eval("var o = []; c.toBlob((b) => o.push(b.type, b.size > 50)); document.createElement('canvas').toBlob((b) => o.push(b && b.type)); const z = document.createElement('canvas'); z.width = 0; z.toBlob((b) => o.push(b));");
    p.js.tick_timers(20.0);
    CHECK(p.expect("o.join()", "image/png,true,image/png,"));
}

void test_event_fields() {
    Page p("<html><body><div id=a><b id=b></b></div></body></html>");
    CHECK(p.expect("JSON.stringify(new MouseEvent('click', { clientX: 3 })) + Object.keys(new Event('x'))", "{\"isTrusted\":false}isTrusted"));
    CHECK(p.expect("const e = new PointerEvent('p', { clientX: 3.5, ctrlKey: 1, button: 2 }); [e.clientX, e.pageX, e.ctrlKey, e.which, e.width, e.pointerType, e.isPrimary, e.view, 'type' in e, String(e)].join()",
                   "3.5,3.5,true,3,1,,false,,true,[object PointerEvent]"));
    CHECK(p.expect("[() => new Event(), () => Event.prototype.type, () => document.dispatchEvent({ type: 'x' }), () => { const e = document.createEvent('Event'); document.dispatchEvent(e); }, () => document.createEvent('x')]"
                   ".map((f) => { try { f(); return 'none'; } catch (e) { return e.name; } }).join()", "TypeError,TypeError,TypeError,InvalidStateError,NotSupportedError"));
    CHECK(p.expect("var o = []; a.addEventListener('t', (e) => { o.push(e.eventPhase, e.target.id, e.currentTarget.id, e.composedPath().length > 3, e.isTrusted); e.target = 1; try { b.dispatchEvent(e); } catch (x) { o.push(x.name); }"
                   "e.preventDefault(); e.stopPropagation(); o.push(e.cancelBubble); }); const t = document.createEvent('CustomEvent'); t.initCustomEvent('t', true, true, 5);"
                   "o.push(b.dispatchEvent(t), t.eventPhase, t.currentTarget, t.target.id, t.cancelBubble, t.defaultPrevented, t.detail); o.join()",
                   "3,b,a,true,false,InvalidStateError,true,false,0,,b,false,true,5"));
    CHECK(p.expect("const m = document.createEvent('MouseEvents'); m.initMouseEvent('c', true, true, window, 1, 2, 3, 4, 5, false, true, false, false, 1, null); [m.type, m.view === window, m.screenY, m.clientY, m.altKey, m.button].join()",
                   "c,true,3,5,true,1"));
    p.eval("var got = []; document.addEventListener('click', (e) => got.push(e.isTrusted, e.constructor.name, e.composed)); b.click(); const x = new XMLHttpRequest(); x.onload = (e) => { got.push(e.isTrusted, JSON.stringify(e));"
           "const y = new EventTarget(); y.addEventListener('load', (f) => got.push(f.isTrusted, f === e)); setTimeout(() => y.dispatchEvent(e)); }; x.open('GET', 'data:,a'); x.send();");
    for (int i = 0; i < 5; ++i) p.js.tick_timers(20.0);
    CHECK(p.expect("got.join()", "false,PointerEvent,true,true,{\"isTrusted\":true},false,true"));
    p.eval("got = []; addEventListener('error', (e) => { got.push(e.isTrusted, e.message.includes('bad'), e.error.message, e instanceof ErrorEvent); e.preventDefault(); }); setTimeout(() => { throw new Error('bad'); });"
           "const c = new AbortController(); c.signal.onabort = (e) => got.push(e.type, e instanceof Event); c.abort();");
    for (int i = 0; i < 3; ++i) p.js.tick_timers(20.0);
    CHECK(p.expect("got.join()", "abort,true,true,true,bad,true"));
    // createEvent(): the values are those of Chromium
    CHECK(p.expect("['KeyEvents', 'PointerEvent', 'InputEvent', 'TextEvent', 'SVGEvents', 'uievents', 'DeviceMotionEvent', 'constructor'].map((n) => { try { const e = document.createEvent(n);"
                   " return e.constructor.name + e.type; } catch (x) { return x.name; } }).join()",
                   "NotSupportedError,NotSupportedError,NotSupportedError,TextEvent,Event,UIEvent,DeviceMotionEvent,NotSupportedError"));
    CHECK(p.expect("const te = document.createEvent('TextEvent'); te.initTextEvent('a', true, false, window, 'zz'); const ui = document.createEvent('UIEvents'); ui.initUIEvent('u', true, true, window, 3);"
                   "[te.type, te.bubbles, te.data, te.view === window, ui.detail, ui.cancelable, ui.isTrusted].join()", "a,true,zz,true,3,true,false"));
    CHECK(p.expect("const dm = new DeviceMotionEvent('m', { interval: 3, acceleration: { x: 1 } }), dorient = new DeviceOrientationEvent('o', { alpha: 1.5 });"
                   "[dm.acceleration.x, dm.acceleration.y, String(dm.acceleration), dm.rotationRate, dm.interval, dorient.alpha, dorient.beta, dorient.absolute].join()",
                   "1,,[object DeviceMotionEventAcceleration],,3,1.5,,false"));
    // Only EventTarget has the three methods, and a page that replaces them there sees all targets
    CHECK(p.expect("['addEventListener', 'removeEventListener', 'dispatchEvent'].map((k) => [Node.prototype, Document.prototype, Window.prototype, document, a, document.implementation.createHTMLDocument('')].filter((o) => Object.hasOwn(o, k)).length + '' + Object.hasOwn(EventTarget.prototype, k)).join()", "0true,0true,0true"));
    CHECK(p.expect("{ const P = EventTarget.prototype, old = P.addEventListener, seen = []; P.addEventListener = function(t) { seen.push(this === window ? 'window' : this === document ? 'document' : this.nodeName || this.constructor.name); return old.apply(this, arguments); };"
                   "for (const t of [window, document, a, new Text(''), new XMLHttpRequest(), new AbortController().signal]) t.addEventListener('zz', () => {}); P.addEventListener = old; seen.join() }",
                   "window,document,DIV,#text,XMLHttpRequest,AbortSignal"));
    // A node in no document has nothing around it
    CHECK(p.expect("var up = []; for (const x of [document, window]) x.addEventListener('z', () => up.push(x)); const lone = document.createElement('p'), inner = lone.appendChild(document.createElement('i'));"
                   "lone.addEventListener('z', (e) => up.push(e.composedPath().length)); inner.dispatchEvent(new Event('z', { bubbles: true })); up.join()", "2"));
}

void test_css_items() {
    const auto items = brwsr::css_items("/* a{} */ @import url(x;y.css); a[title='}']{ color: red; b{} } <!-- @media (a) { p{ x:y } ");
    CHECK((items.size()) == 3u);
    if (items.size() != 3) return;
    CHECK((std::string(items[0].head)) == "@import url(x;y.css)");
    CHECK(!items[0].has_block);
    CHECK((std::string(items[1].head)) == "a[title='}']");
    CHECK((items[1].block) == " color: red; b{} ");
    CHECK((std::string(items[2].head)) == "@media (a)");
    CHECK((items[2].block) == " p{ x:y } "); // closed at the end
    CHECK(brwsr::css_items("a{\"").front().has_block);
    CHECK(brwsr::css_items(" ;; /*").empty());
}

// Also in groups and nested, where a selector can begin with a combinator
void test_invalid_rules_inside() {
    Page p("<html><head><style id=s>@layer b{:-moz-x{top:1px} .d:bar{top:1px} a{top:0} > b{top:0}} @media all{::-moz-foo{top:0} b{top:0} &.c{top:0}} "
           "u{> i{top:0} :bar{top:0} & .x{top:0} + p, ~ q{top:0} @media all{:bar{top:0} > s{top:0}}} @scope (.k){> i{top:0} :bar{top:0} :scope{top:0}}</style></head><body></body></html>");
    CHECK(p.expect("var names = (r) => [...r.cssRules].map((x) => x.cssRules && x.cssRules.length ? (x.selectorText || '') + '(' + names(x) + ')' : x.selectorText).join('|'); names(document.getElementById('s').sheet)",
                   "(a)|(b|&.c)|u(& > i|& .x|& + p, & ~ q|(& > s))|(> i|:scope)"));
    CHECK(p.expect("const g = document.getElementById('s').sheet.cssRules, no = (r, t) => { try { r.insertRule(t); return 'in'; } catch (e) { return e.name; } };"
                   "[no(g[0], ':bar{}'), no(g[0], '> i{}'), no(g[2], ':bar{}'), no(g[2], '> i{}'), no(g[0], 'i{}')].join()", "SyntaxError,SyntaxError,SyntaxError,in,in"));
}

// Web IDL 3.9: lists of nodes are no arrays, their elements and names can not be written
void test_lists_of_nodes() {
    Page p("<html><body><div id=d><p id=a></p><p name=b></p><p id=item></p></div><form id=f><input name=x><input type=radio name=r value=1><input type=radio name=r value=2 checked></form>"
           "<select id=s><option>1<option>2</select></body></html>");
    p.eval("var d = document.getElementById('d'), c = d.children, n = d.childNodes, q = d.querySelectorAll('p'), f = document.getElementById('f'), s = document.getElementById('s'), all = [c, n, q, f.elements, s.options, document.getElementsByName('r')];"
           "var fails = (g) => { try { return String(g()); } catch (e) { return e.name; } }, strict = (o, k, v) => { 'use strict'; o[k] = v; }; 0");
    CHECK(p.expect("all.map((l) => Array.isArray(l) || l instanceof Array || l.map !== undefined || Object.hasOwn(l, 'length')).join()", "false,false,false,false,false,false"));
    CHECK(p.expect("all.map(String).join()", "[object HTMLCollection],[object NodeList],[object NodeList],[object HTMLFormControlsCollection],[object HTMLOptionsCollection],[object NodeList]"));
    CHECK(p.expect("all.map((l) => l.length + Object.keys(l).join('')).join()", "3012,3012,3012,3012,201,201"));
    CHECK(p.expect("Object.getOwnPropertyNames(c).join() + ' ' + ('a' in c) + (c.a === d.firstChild) + (c.b === c[1]) + (c.item === HTMLCollection.prototype.item) + (c.namedItem('b') === c[1])", "0,1,2,a,b truetruetruetruetrue"));
    CHECK(p.expect("{ const o = []; for (const k in q) o.push(k); o.sort().join() }", "0,1,2,entries,forEach,item,keys,length,values"));
    CHECK(p.expect("[NodeList.prototype.forEach === Array.prototype.forEach, HTMLCollection.prototype[Symbol.iterator] === Array.prototype.values, HTMLCollection.prototype.forEach,"
                   "Object.getPrototypeOf(NodeList.prototype) === Object.prototype, Reflect.get(NodeList.prototype, 'length', q)].join()", "true,true,,true,3"));
    CHECK(p.expect("[() => new NodeList(), () => new HTMLCollection(), () => NodeList.prototype.length, () => q.item(), () => strict(q, 0, 1), () => strict(c, 'a', 1), () => strict(q, 'length', 0), () => q.push(1),"
                   "() => Array.prototype.push.call(q, 1)].map(fails).join()", "TypeError,TypeError,TypeError,TypeError,TypeError,TypeError,TypeError,TypeError,TypeError"));
    CHECK(p.expect("[[].concat(q).length, [...q].length, Array.from(c).length, Array.prototype.slice.call(n, 1).length, [].map.call(q, (e) => e.localName).join(''), JSON.stringify(q), q.item(9), q.item('1') === q[1]].join()",
                   "1,3,3,2,ppp,{\"0\":{},\"1\":{},\"2\":{}},,true"));
    // A name goes to the first element that has it, and leaves with it
    CHECK(p.expect("var e = document.createElement('i'), a = c.a; e.id = 'a'; d.prepend(e); const r = [c.a === e, c.length]; e.remove(); r.push(c.a === a, c.length); a.id = 'z'; r.push(c.a, c.z === a, q.length); r.join()", "true,4,true,3,,true,3"));
    CHECK(p.expect("{ const g = f.elements.r; [g instanceof RadioNodeList, String(g), g.length, g.value, f.r.value, f.elements.x === f[0]].join() }", "true,[object RadioNodeList],2,2,2,true"));
    // Its setter checks the button with that value, other names become own properties
    CHECK(p.expect("const g = f.elements.r, seen = () => o.push(f[1].checked, f[2].checked), o = []; g.value = '1'; seen(); g['val' + 'ue'] = '2'; seen(); Reflect.set(g, 'value', 1); seen(); strict(g, 'value', '2'); seen();"
                   "g.value = 'none'; o.push(g.value, Object.hasOwn(g, 'value')); g.zz = 6; o.push(g.zz, Object.hasOwn(g, 'zz')); o.join()", "true,false,false,true,true,false,false,true,2,false,6,true"));
    CHECK(p.expect("const t = s.options; t[2] = new Option('3'); t.add(new Option('4')); const m = [t.length, s.length, t.item(3).text, t.selectedIndex, t.constructor === HTMLOptionsCollection]; t.length = 1; m.push(s.length); m.join()", "4,4,4,0,true,1"));
}

void test_names_are_read_once() {
    Page p("<html><body></body></html>");
    CHECK(p.expect("var n = 0, tag = { toString() { n++; return 'b'; } }, fails = (f) => { try { return f().localName; } catch (e) { return e.name; } };"
                   "[fails(() => document.createElement(tag)), n, fails(() => document.createElementNS('http://www.w3.org/1999/xhtml', tag)), n, fails(() => document.createElement(null)),"
                   "fails(() => document.createElement('')), fails(() => document.createElement(Symbol()))].join()", "b,1,b,2,null,InvalidCharacterError,TypeError"));
}

// The text of an @import rule is written anew: no comments, always url("")
void test_import_rule_text() {
    Page p("<html><head><style>/*c*/@import url(\"i.css\");\n@import \"j.css\" /*d*/ screen;@import url(k.css) layer(a) print;</style></head><body></body></html>");
    CHECK(p.expect("[...document.styleSheets[0].cssRules].map((r) => r.cssText + r.href + r.media.mediaText).join('|')",
                   "@import url(\"i.css\");i.css|@import url(\"j.css\") screen;j.cssscreen|@import url(\"k.css\") layer(a) print;k.cssprint"));
}

void test_css_rules() {
    Page p("<html><head><style id=s>@import url('a.css') screen; @layer base, x; a{color:red} @media (min-width: 1px) { .a{ color:red } .b{ top:0 } }"
           "@supports (display: grid) { .c{ left:0 } } @layer base { .d{ left:0 } } @container box (width > 1px) { .e{ left:0 } }"
           "@font-face { font-family: F; src: url(f.woff) } @keyframes k { from { top:0 } 50%, to { top:1px } } @unknown { }</style></head><body></body></html>");
    p.eval("var sh = document.getElementById('s').sheet, r = sh.cssRules, fails = (f) => { try { f(); return 'none'; } catch (e) { return e.name; } };");
    CHECK(p.expect("[...r].map((x) => x.constructor.name + x.type).join()",
                   "CSSImportRule3,CSSLayerStatementRule0,CSSStyleRule1,CSSMediaRule4,CSSSupportsRule12,CSSLayerBlockRule0,CSSContainerRule0,CSSFontFaceRule5,CSSKeyframesRule7"));
    CHECK(p.expect("[r[0].href, r[0].media.mediaText, r[1].nameList.length, r[2].selectorText, r[2].style.color].join('|')", "a.css|screen|2|a|red"));
    CHECK(p.expect("[r[3].conditionText, r[3].media.mediaText, r[3].cssRules.length, r[3].cssRules[1].selectorText, r[3].cssRules[0].parentRule === r[3], r[3].cssRules[0].parentStyleSheet === sh].join('|')",
                   "(min-width: 1px)|(min-width: 1px)|2|.b|true|true"));
    CHECK(p.expect("[r[4].conditionText, r[5].name, r[6].containerName, r[6].containerQuery].join('|')", "(display: grid)|base|box|(width > 1px)"));
    CHECK(p.expect("[r[7].style.fontFamily, r[7].style.getPropertyValue('src'), r[8].name, r[8].cssRules[1].keyText, r[8].findRule('from').style.top].join('|')", "F|url(f.woff)|k|50%, 100%|0px"));
    CHECK(p.expect("r[2].cssText + r[3].cssText", "a { color: red; }@media (min-width: 1px) {\n  .a { color: red; }\n  .b { top: 0px; }\n}"));
    CHECK(p.expect("[r[3] instanceof CSSConditionRule, r[3] instanceof CSSGroupingRule, r[3] instanceof CSSRule, r.item(99), r === sh.cssRules, CSSRule.MEDIA_RULE].join()", "true,true,true,,true,4"));
    CHECK(p.expect("[r[3].insertRule('.n{top:1px}', 1), r[3].cssRules.length, r[3].cssRules[1].selectorText, r[3].deleteRule(0), r[3].cssRules[0].selectorText].join('|')", "1|3|.n||.n"));
    CHECK(p.expect("[() => sh.insertRule('a{}', 99), () => sh.insertRule('a{', r.length), () => sh.insertRule('a{} b{}'), () => sh.insertRule('a..b{}'), () => sh.insertRule(''), () => sh.deleteRule(99),"
                   " () => sh.insertRule('@import \"b.css\";', 5), () => sh.replaceSync('')].map(fails).join()",
                   "IndexSizeError,none,SyntaxError,SyntaxError,SyntaxError,IndexSizeError,HierarchyRequestError,NotAllowedError"));
    CHECK(p.expect("const gone = r[r.length - 1]; sh.deleteRule(r.length - 1); [gone.parentStyleSheet, gone.type].join()", ",1"));
    // another text is another sheet, as is the element put in again
    CHECK(p.expect("const el = document.getElementById('s'); el.textContent = 'b{}'; const a = el.sheet; el.remove(); const none = el.sheet; document.head.append(el);"
                   "[a !== sh, a.cssRules.length, none, el.sheet !== a, el.sheet === el.sheet].join()", "true,1,,true,true"));
}

std::string style_of(const Page& p) {
    const brwsr::Node* n = p.doc->get_element_by_id("s");
    return n ? n->style_text() : "";
}

// What scripts change in a sheet counts, and the text of the element stays
void test_css_rules_apply() {
    Page p("<html><head><style id=s>#a{color:rgb(1,1,1)} @media all { #b{color:rgb(1,1,1)} }</style></head><body><p id=a></p><p id=b></p></body></html>");
    p.eval("var s = document.getElementById('s'), sh = s.sheet, color = (id) => getComputedStyle(document.getElementById(id)).color;");
    CHECK(p.expect("sh.insertRule('#a{color:rgb(2,2,2)}', 2); sh.cssRules[1].cssRules[0].style.color = 'rgb(3, 3, 3)'; s.textContent.length", "56"));
    const std::string css = style_of(p);
    CHECK(css.find("#a{color:rgb(2,2,2)}") != std::string::npos);
    CHECK(css.find("rgb(3, 3, 3)") != std::string::npos);
    CHECK(css.find("#a{color:rgb(1,1,1)}") != std::string::npos);
    p.eval("sh.cssRules[0].selectorText = '#c'; sh.deleteRule(2)");
    CHECK(style_of(p).find("#a") == std::string::npos);
    p.eval("s.textContent = '#d{}'");
    CHECK((style_of(p)) == "#d{}");
}

// CSSOM 6.4, 6.6 and 4.2: selectors, conditions and rules have one form. The wanted texts are those of Chromium
void test_css_texts() {
    Page p("<html><body></body></html>");
    p.eval("var rule = (css) => { const s = new CSSStyleSheet(); s.replaceSync(css); return s.cssRules; }, sel = (t) => { const r = rule(t + '{}')[0]; return r ? r.selectorText : 'none'; };"
           "var media = (t) => rule('@media ' + t + '{}')[0].media.mediaText, all = (css) => [...rule(css)].map((r) => r.cssText).join(' | ');");
    static constexpr const char* kSelectors[][2] = {
        {"a>b", "a > b"}, {"a   b , c", "a b, c"}, {"DIV.A", "div.A"}, {"a:BEFORE", "a::before"}, {"a~b+c", "a ~ b + c"}, {"[type=text]", "[type=\"text\"]"},
        {"[a='b' i]", "[a=\"b\" i]"}, {"[a|=b]", "[a|=\"b\"]"}, {"[*|a]", "[*|a]"}, {"*|*", "*"}, {"*.a", ".a"}, {"*:hover", ":hover"}, {"*>*", "* > *"},
        {"li:nth-child( 2n + 1 )", "li:nth-child(2n+1)"}, {"li:nth-child(odd)", "li:nth-child(2n+1)"}, {"li:nth-child(even of .a,.b)", "li:nth-child(2n of .a, .b)"},
        {"li:nth-child( +3n - 2 )", "li:nth-child(3n-2)"}, {"li:nth-child(-n+3)", "li:nth-child(-n+3)"}, {":is(a,b>c)", ":is(a, b > c)"}, {":not( .x )", ":not(.x)"},
        {".a\\\\:b", ".a\\:b"}, {"#\\\\31 0", "#\\31 0"}, {"html:lang( de )", "html:lang(de)"}, {":has(> a)", ":has(> a)"}, {"html>/**/body", "html > body"}, {":NOT(a)", ":not(a)"}};
    for (const auto& [text, want] : kSelectors) CHECK(p.expect((std::string("sel(\"") + text + "\")").c_str(), want));
    static constexpr const char* kMedia[][2] = {
        {"SCREEN and (MIN-WIDTH:10px)", "screen and (min-width: 10px)"}, {"(min-width:1px) and (max-width:2px),print", "(min-width: 1px) and (max-width: 2px), print"},
        {"(width>=40rem)", "(width >= 40rem)"}, {"(400px<=width<=700px)", "(400px <= width <= 700px)"}, {"screen,,print", "screen, not all, print"},
        {"screen and (min-aspect-ratio:16/9)", "screen and (min-aspect-ratio: 16 / 9)"}, {"all and (min-width:1px)", "(min-width: 1px)"}, {"screen and(min-width:1px)", "not all"},
        {"( min-width : 1.50em )", "(min-width: 1.5em)"}, {"not all", "not all"}, {"not (hover)", "not (hover)"}};
    for (const auto& [text, want] : kMedia) CHECK(p.expect((std::string("media('") + text + "')").c_str(), want));
    CHECK(p.expect("all('a{color:red;margin:0 auto!important} @media print{a{color:red}b{}} @media print{@media screen{a{}}}')",
                   "a { color: red; margin: 0px auto !important; } | @media print {\n  a { color: red; }\n  b { }\n} | @media print {\n  @media screen {\n  a { }\n}\n}"));
    CHECK(p.expect("all('a{color:red;&:hover{color:blue}b{}>c{}}')", "a {\n  color: red;\n  &:hover { color: blue; }\n  & b { }\n  & > c { }\n}"));
    CHECK(p.expect("all('@layer a,b;@keyframes k{from{top:0}50%,to{top:1px}}@container n (width>1px){a{}}@scope (.a>.b) to (.c){d{}}')",
                   "@layer a, b; | @keyframes k { \n  0% { top: 0px; }\n  50%, 100% { top: 1px; }\n} | @container n (width > 1px) {\n  a { }\n} | @scope (.a > .b) to (.c) {\n  d { }\n}"));
    CHECK(p.expect("all('@font-face{font-family:\"X Y\";src:url(a.woff) format(\"woff\"),local(Z)}@font-face{}@namespace p url(u);')", "@font-face { font-family: \"X Y\"; src: url(\"a.woff\") format(\"woff\"), local(\"Z\"); } | @font-face { }"));
    // Broken rules are not there, and what they swallow neither
    CHECK(p.expect("all('.c::foo{} .d:bar{} @nothing x{} ; f{} }a{} b{} @layer a b{} @keyframes{} @property x{} @import \"late.css\"; c{--x:(; } d{}')", "b { } | c { --x: (; } d{}); }"));
    CHECK(p.expect("[CSSRule, CSSStyleRule, MediaList].map((C) => { try { new C(); } catch (e) { return e.name; } }).join()", "TypeError,TypeError,TypeError"));
}

void test_adopted_sheets() {
    Page p("<html><body></body></html>");
    CHECK(p.expect("[document, document.createElement('p').attachShadow({ mode: 'open' })].map((o) => ('adoptedStyleSheets' in Object.getPrototypeOf(o)) + '' + Object.hasOwn(o, 'adoptedStyleSheets')).join()", "truefalse,truefalse"));
    p.eval("var c = new CSSStyleSheet({ media: 'print' }); document.adoptedStyleSheets = [c]; c.replaceSync('@import \"x.css\"; a{top:0}'); c.insertRule('b{top:0}', 1);");
    CHECK(p.expect("[c.cssRules.length, c.ownerNode, c.media.mediaText].join()", "2,,print"));
    const auto css = [&] {
        std::string all;
        for (const auto& sheet : p.doc->adopted_sheets) all += sheet->text();
        return all;
    };
    CHECK(css().starts_with("@media print{a{top:0}"));
    p.eval("c.media.mediaText = ''; document.adoptedStyleSheets.push(new CSSStyleSheet())");
    CHECK(css() == "a{top:0}\nb{top:0}\n");
    CHECK(p.expect("const st = document.createElement('style'); document.body.append(st); try { document.adoptedStyleSheets = [st.sheet]; } catch (e) { e.name }", "NotAllowedError"));
    CHECK(p.expect("c.replace('i{}').then((x) => { window.same = x === c; }); c.disabled = true; c.cssRules[0].selectorText", "i"));
    CHECK(css().empty());
    // The list checks what is put into it
    CHECK(p.expect("document.adoptedStyleSheets = []; var l = document.adoptedStyleSheets, put = (f) => { try { return f(); } catch (e) { return e.name; } }; l[0] = c; l.push(new CSSStyleSheet()); l.reverse();"
                   "[put(() => l[1] === c), put(() => l.push(5)), l.length, put(() => { l[0] = {}; }), l.pop() === c, l.splice(0, 1).length, l.length, l === document.adoptedStyleSheets, Array.isArray(l), put(() => { document.adoptedStyleSheets = [c, 1]; })].join()",
                   "true,TypeError,2,TypeError,true,1,0,true,true,TypeError"));
    CHECK(p.doc->adopted_sheets.empty());
}

// One copy for all who adopted it, and each insertRule() costs the same
void test_shared_sheet() {
    brwsr::Browser b(300, 200, true);
    b.load_html("<body></body>", brwsr::Url::parse("https://example.test/"));
    const auto run = [&](const char* code) { std::string res, err; return b.js_engine().eval(code, &res, &err) ? res : err; };
    run("var c = new CSSStyleSheet(), hosts = []; for (let i = 0; i < 300; i++) { const h = document.body.appendChild(document.createElement('div')); h.attachShadow({ mode: 'open' }).innerHTML = '<p>x</p>'; h.shadowRoot.adoptedStyleSheets = [c]; hosts.push(h); }"
           "var color = (i) => getComputedStyle(hosts[i].shadowRoot.firstChild).color, fill = (n) => { for (let i = 0; i < n; i++) c.insertRule('.k' + i + '{top:0}', c.cssRules.length); };");
    CHECK(run("const a = color(0); c.insertRule('p{color:rgb(1,2,3)}'); const b = [color(0), color(299)]; c.cssRules[0].style.color = 'rgb(4, 5, 6)'; b.push(color(0), color(299)); c.disabled = true; b.push(color(7)); c.disabled = false; c.media.mediaText = 'print'; b.push(color(7)); c.media.mediaText = ''; b.push(color(7)); [a, ...b].join(';')") == "rgb(0, 0, 0);rgb(1, 2, 3);rgb(1, 2, 3);rgb(4, 5, 6);rgb(4, 5, 6);rgb(0, 0, 0);rgb(0, 0, 0);rgb(4, 5, 6)");
    CHECK(run("hosts[0].shadowRoot.adoptedStyleSheets = []; c.replaceSync('p{color:rgb(7,7,7)}'); [color(0), color(1)].join(';')") == "rgb(0, 0, 0);rgb(7, 7, 7)");
    CHECK(run("for (const h of hosts) h.shadowRoot.adoptedStyleSheets = []; c.insertRule('p{color:rgb(8,8,8)}', 1); hosts[5].shadowRoot.adoptedStyleSheets = [c, c]; color(5)") == "rgb(8, 8, 8)");
    run("for (const h of hosts) h.shadowRoot.adoptedStyleSheets = [c];");
    const auto ms = [&](const char* code) {
        const auto t0 = std::chrono::steady_clock::now();
        run(code);
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    };
    const double few = std::max(1.0, ms("fill(1000)")), many = ms("fill(8000)"); // 8 times as long, 64 when each sends all
    CHECK(many < 24 * few);
}

// CSSOM 6.1: `disabled` belongs to the sheet; the values are those of Chromium
void test_disabled_sheets() {
    brwsr::Browser b(300, 200, true);
    b.load_html("<!doctype html><style disabled id=s>#a{width:5px}</style><div id=a></div>", brwsr::Url::parse("https://example.test/"));
    std::string res;
    const auto same = [&](const char* code, const char* want) {
        std::string err;
        if (!b.js_engine().eval(code, &res, &err)) res = err;
        if (res != want) std::fprintf(stderr, "  got: %s\n", res.c_str());
        return res == want;
    };
    CHECK(same("var w = () => getComputedStyle(a).width, k = s.sheet, o = [w(), s.disabled]; s.removeAttribute('disabled'); k.disabled = true; o.push(w(), s.disabled, s.hasAttribute('disabled'));"
               "k.insertRule('#a{width:6px}', 1); o.push(w()); s.disabled = false; o.push(w()); o.join()", "5px,false,284px,true,false,284px,6px"));
    CHECK(same("s.textContent = '#a{width:1px}'; [k.ownerNode, s.sheet.ownerNode === s, k.cssRules.length, w()].join()", ",true,2,1px"));
    CHECK(same("const ks = new CSSStyleSheet(); ks.replaceSync('@media print{} @keyframes k{from{top:0}}'); [ks.cssRules[0].media[0], ks.cssRules[0].media[1], ks.cssRules[1][0].keyText].join()", "print,,0%"));
}

void test_document_title() {
    Page p("<!doctype html><html><head><title> a \n b</title></head><body><svg><title>s</title></svg></body></html>");
    CHECK(p.expect("{ const t = document.querySelector('title'); const o = [document.title, t.text]; t.textContent = ' c  d '; o.push(document.title); document.title = ' e '; o.push(document.title, t.text, t.childNodes.length); o.join('|') }", "a b| a \n b|c d|e| e |1"));
    CHECK(p.doc->title() == "e");
    CHECK(p.expect("document.querySelector('head title').remove(); const o = [document.title]; document.title = 'f'; o.push(document.head.innerHTML, document.title); o.join('|')", "|<title>f</title>|f"));
    CHECK(p.expect("const n = document.createElement('title'); n.append('g', document.createElement('i'), 'h'); document.head.prepend(n); document.title", "gh"));
    CHECK(p.expect("document.head.remove(); document.title = 'x'; document.title", ""));
    CHECK(p.expect("const d = document.implementation.createHTMLDocument('q'); d.title += ' r'; [d.title, d.querySelector('title').text, document.implementation.createHTMLDocument().title].join()", "q r,q r,"));
}

// HTML 3.2.7: line ends become <br>, but not in a script
void test_inner_text_lines() {
    Page p("<html><body><p id=a>x</p></body></html>");
    p.eval("var a = document.getElementById('a'), set = (t, e = a) => { e.innerText = t; return e.innerHTML + e.childNodes.length; };");
    CHECK(p.expect("['1\\n2', '\\n', 'a\\r\\nb\\rc\\n', '\\n\\n<i>', '', 'q'].map((t) => set(t)).join('|')", "1<br>23|<br>1|a<br>b<br>c<br>6|<br><br>&lt;i&gt;3|0|q1"));
    CHECK(p.expect("a.innerText = '1\\n2'; [a.innerText, a.textContent, set('x\\ny', document.createElement('script')) === 'x\\ny1'].join()", "12,12,true"));
}

void test_dom_exceptions() {
    Page p("<html><body><div id=a class=x>text</div><canvas id=c></canvas></body></html>");
    p.eval("var why = (...l) => l.map((f) => { try { f(); return 'none'; } catch (e) { return e instanceof DOMException ? e.name : 'no DOMException ' + e; } }).join()");
    CHECK(p.expect("why(() => document.createElement('1x'), () => document.createElement('<b>'), () => document.createElement('x-ä:y'), () => document.createElementNS(null, 'a:b c'), () => a.setAttribute('1 x', 1),"
                   "() => a.setAttribute('', 1), () => a.setAttribute('@click', 1), () => a.toggleAttribute('a=b'))",
                   "InvalidCharacterError,InvalidCharacterError,none,InvalidCharacterError,InvalidCharacterError,InvalidCharacterError,none,InvalidCharacterError"));
    CHECK(p.expect("why(() => a.classList.add(''), () => a.classList.add('ok', 'a b'), () => a.classList.remove('\\t'), () => a.classList.toggle(''), () => a.classList.replace('q', ''), () => a.classList.contains('')) + a.className",
                   "SyntaxError,InvalidCharacterError,InvalidCharacterError,SyntaxError,SyntaxError,nonex"));
    CHECK(p.expect("const r = document.createRange(), x = document.createElement('i'); r.setStart(a.firstChild, 4); why(() => r.setStart(a.firstChild, 5), () => r.setEnd(a, -1), () => r.selectNode(x), () => r.setStartBefore(x)) + r.startOffset",
                   "IndexSizeError,IndexSizeError,InvalidNodeTypeError,InvalidNodeTypeError4"));
    CHECK(p.expect("const n = document.createElement('i'); why(() => a.insertAdjacentElement('x', n), () => a.insertAdjacentHTML('x', ''), () => n.insertAdjacentHTML('afterend', 'q')) + n.insertAdjacentElement('afterend', a)",
                   "SyntaxError,SyntaxError,NoModificationAllowedErrornull"));
    CHECK(p.expect("const g = c.getContext('2d'); g.fillStyle = '#010203'; g.fillRect(0, 0, 9, 9); const d = g.getImageData(3, 3, -2, -2); [why(() => g.getImageData(0, 0, 0, 1), () => new ImageData(0, 1), () => new ImageData(new Uint8ClampedArray(12), 2)),"
                   "d.width, d.data[0], d.data[3], new ImageData(new Uint8ClampedArray(16), 2).height].join()", "IndexSizeError,IndexSizeError,IndexSizeError,2,1,255,2"));
    p.eval("var got = []; const s = crypto.subtle, note = (q) => q.then(() => got.push('done'), (e) => got.push(e instanceof DOMException ? e.name : String(e)));"
           "note(s.generateKey({ name: 'ECDSA', namedCurve: 'P-256' }, true, ['sign'])); note(s.importKey('jwk', {}, { name: 'HMAC', hash: 'SHA-1' }, true, [])); note(s.digest('MD5', new Uint8Array(1))); note(s.digest('SHA-256', new Uint8Array(1)));");
    for (int i = 0; i < 3; ++i) p.js.tick_timers(20.0);
    CHECK(p.expect("got.join()", "NotSupportedError,DataError,NotSupportedError,done"));
}

void test_geometry() {
    Page p("<html><body></body></html>");
    CHECK(p.expect("[new DOMMatrix('matrix(1, 0, 0, 1, -20, 4)').e, new DOMMatrix(' translate(10px, 1in) scale(200%) ') + '', new DOMMatrix('none').isIdentity, new DOMMatrix('translate3d(1px,2px,0)').is2D].join('|')",
                   "-20|matrix(2, 0, 0, 2, 10, 96)|true|false"));
    CHECK(p.expect("[new DOMMatrix('rotate(90deg)'), new DOMMatrix().rotate(180), new DOMMatrix('rotateZ(0deg)').is2D, 'setMatrixValue' in new DOMMatrixReadOnly()].join()",
                   "matrix(0, 1, -1, 0, 0, 0),matrix(-1, 0, 0, -1, 0, 0),true,false"));
    CHECK(p.expect("['translate(1em)', 'foo(1)', 'rotate(1)', 'scale(1,2,3)'].map((s) => { try { new DOMMatrix(s); return 'none'; } catch (e) { return e.name; } }).join()", "SyntaxError,SyntaxError,SyntaxError,SyntaxError"));
    CHECK(p.expect("const r = (m) => Array.from(m.toFloat64Array(), (v) => Math.round(v * 1e6) / 1e6 + 0).join(), a = new DOMMatrix('perspective(100px) rotate3d(1,2,3,40deg) translateZ(5px) skewX(10deg)');"
                   "r(a.multiply(a.inverse())) + r(new DOMMatrix().rotate(90)) + new DOMMatrix([0, 0, 0, 0, 1, 1]).inverse().is2D", "1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,10,1,0,0,-1,0,0,0,0,0,1,0,0,0,0,1false"));
    CHECK(p.expect("const m = new DOMMatrix([1, 2, 3, 4, 5, 6]); m.e = 7; m.scaleSelf(2); const q = m.transformPoint({ x: 1, y: 1 }), c = structuredClone(m); [m, m.m41, q.x, q.y, c instanceof DOMMatrix, String(c) === String(m), JSON.stringify(m).slice(0, 13)].join('|')",
                   "matrix(2, 4, 6, 8, 7, 6)|7|15|18|true|true|{\"a\":2,\"b\":4,"));
    CHECK(p.expect("const b = DOMQuad.fromRect({ x: 5, y: 6, width: -2, height: 3 }).getBounds(); [b.x, b.y, b.width, b.height, new DOMPoint(1, 2).matrixTransform({ e: 4 }).x].join()", "3,6,2,3,5"));
}

void test_element_namespaces() {
    Page p("<html><body><svg id=s><g id=g></g><foreignObject id=f><p id=q>x</p></foreignObject></svg><math id=m><mi id=i></mi></math></body></html>");
    p.eval("var ns = (e) => String(e.namespaceURI).split('/').pop(), g = document.getElementById('g'); g.innerHTML = '<circle id=c></circle>'; var x = document.createElementNS('urn:a', 'a'), z = document.createElementNS(null, 'div');"
           "document.body.append(g.cloneNode(true), document.createElement('svg'));");
    CHECK(p.expect("[s, g, f, q, m, i, g.firstChild, document.body.lastChild.previousSibling, document.body.lastChild, x, x.cloneNode(), z, z.cloneNode()].map(ns).join()",
                   "svg,svg,svg,xhtml,MathML,MathML,svg,svg,xhtml,urn:a,urn:a,null,null"));
    CHECK(p.expect("[g.firstChild instanceof SVGElement, q instanceof HTMLParagraphElement, z instanceof HTMLElement, z instanceof Element, x.lookupNamespaceURI(null), Object.keys(x).length, document.createElementNS('http://www.w3.org/2000/svg', 'rect') instanceof SVGRectElement].join()",
                   "true,true,false,true,urn:a,0,true"));
    p.eval("document.body.append(g); s.remove();");
    CHECK(p.expect("ns(g) + ns(g.firstChild)", "svgsvg"));
}

// DOM 4.9: names with their case, their prefix and their namespace, from the markup and from scripts. The results are Chromium's
void test_qualified_names() {
    Page p("<html><body><p id=h xlink:href=h xml:lang=de></p><svg id=v xmlns='http://www.w3.org/2000/svg' xmlns:xlink='http://www.w3.org/1999/xlink' viewBox='0 0 1 1'>"
           "<use id=u xlink:href='#a' xml:space=preserve foo:bar=1 xlink:foo=2 /></svg><x:y id=xy></x:y></body></html>");
    p.eval("var X = 'http://www.w3.org/1999/xlink', S = 'http://www.w3.org/2000/svg', H = 'http://www.w3.org/1999/xhtml', A = a => a && [a.name, a.localName, a.prefix, a.namespaceURI && a.namespaceURI.slice(-6), a.value].join(),"
           " all = e => Array.from(e.attributes, A).join(';'), E = e => [e.tagName, e.localName, e.prefix, e.namespaceURI && e.namespaceURI.slice(-6)].join(), N = (n, ns) => document.createElementNS(ns === undefined ? S : ns, n),"
           " h = document.getElementById('h'), v = document.getElementById('v'), u = document.getElementById('u'), why = f => { try { f(); return 'ok'; } catch (e) { return e.name; } };");
    CHECK(p.expect("all(h)", "id,id,,,h;xlink:href,xlink:href,,,h;xml:lang,xml:lang,,,de"));
    CHECK(p.expect("all(v)", "id,id,,,v;xmlns,xmlns,,xmlns/,http://www.w3.org/2000/svg;xmlns:xlink,xlink,xmlns,xmlns/,http://www.w3.org/1999/xlink;viewBox,viewBox,,,0 0 1 1"));
    CHECK(p.expect("all(u) + '|' + E(document.getElementById('xy'))", "id,id,,,u;xlink:href,href,xlink,/xlink,#a;xml:space,space,xml,espace,preserve;foo:bar,foo:bar,,,1;xlink:foo,xlink:foo,,,2|X:Y,x:y,,/xhtml"));
    CHECK(p.expect("[u.getAttributeNS(X, 'href'), u.getAttributeNS(null, 'href'), u.getAttributeNS(null, 'xlink:href'), h.getAttributeNS(X, 'href'), h.getAttributeNS('', 'xlink:href'), u.hasAttributeNS(X, 'href')].join()", "#a,,,,h,true"));
    // The plain attribute is another one
    CHECK(p.expect("u.setAttributeNS(X, 'href', '#b'); u.setAttribute('href', '#c'); u.setAttributeNS(null, 'href', '#d'); [u.getAttribute('href'), u.getAttributeNS(X, 'href'), (u.removeAttributeNS(X, 'href'), all(u))].join('|')",
                   "#d|#b|id,id,,,u;xml:space,space,xml,espace,preserve;foo:bar,foo:bar,,,1;xlink:foo,xlink:foo,,,2;href,href,,,#d"));
    CHECK(p.expect("var e = N('use'), f = N('use'), g = N('use'); e.setAttributeNS(X, 'xlink:href', '#1'); f.setAttributeNS(X, 'href', '#1'); g.setAttribute('xlink:href', '#1'); [e, f, g].map(x => x.outerHTML + all(x)).join('|') + g.getAttributeNS(X, 'href')",
                   "<use xlink:href=\"#1\"></use>xlink:href,href,xlink,/xlink,#1|<use xlink:href=\"#1\"></use>href,href,,/xlink,#1|<use xlink:href=\"#1\"></use>xlink:href,xlink:href,,,#1null"));
    CHECK(p.expect("e = document.createElement('p'); e.setAttributeNS('urn:x', 'k:Abc', '1'); e.setAttributeNS('urn:y', 'abc', '2'); all(e) + '|' + all(e.cloneNode()) + '|' + e.outerHTML",
                   "k:Abc,Abc,k,urn:x,1;abc,abc,,urn:y,2|k:Abc,Abc,k,urn:x,1;abc,abc,,urn:y,2|<p k:Abc=\"1\" abc=\"2\"></p>"));
    CHECK(p.expect("[N('a:B', 'urn:x'), N('svg:rect'), N('h:DIV', H), N('DIV', H), document.createElement('a:B'), N('X', null)].map(E).join('|')",
                   "a:B,B,a,urn:x|svg:rect,rect,svg,00/svg|H:DIV,DIV,h,/xhtml|DIV,DIV,,/xhtml|A:B,a:b,,/xhtml|X,X,,"));
    CHECK(p.expect("[N('svg:rect') instanceof SVGRectElement, N('h:div', H) instanceof HTMLDivElement].join()", "true,true"));
    p.eval("var bad = [[null, 'a:b'], ['u', 'xml:a'], ['u', 'xmlns'], ['http://www.w3.org/2000/xmlns/', 'a'], ['', 'a:b'], ['u', 'a b'], ['u', ':a'], ['u', 'a']];");
    CHECK(p.expect("bad.map(([n, q]) => why(() => h.cloneNode().setAttributeNS(n, q, ''))).join()", "NamespaceError,NamespaceError,NamespaceError,NamespaceError,NamespaceError,InvalidCharacterError,InvalidCharacterError,ok"));
    CHECK(p.expect("bad.map(([n, q]) => why(() => N(q, n))).join()", "NamespaceError,NamespaceError,NamespaceError,NamespaceError,NamespaceError,InvalidCharacterError,InvalidCharacterError,ok"));
    CHECK(p.expect("var a = document.createAttributeNS(X, 'xlink:href'); a.value = 'z'; e = N('use'); e.setAttributeNodeNS(a); [A(a), all(e), e.getAttributeNodeNS(X, 'href') === a, e.attributes.getNamedItemNS(X, 'href') === a, e.removeAttributeNode(a) === a, A(a), all(e)].join('|')",
                   "xlink:href,href,xlink,/xlink,z|xlink:href,href,xlink,/xlink,z|true|true|true|xlink:href,href,xlink,/xlink,z|"));
    CHECK(p.expect("var mo = new MutationObserver(() => {}); mo.observe(v, { attributes: true }); v.setAttributeNS(X, 'xlink:href', 1); v.setAttribute('viewBox', ''); v.removeAttributeNS(X, 'href');"
                   " mo.takeRecords().map(r => [r.attributeName, String(r.attributeNamespace).slice(-6)].join()).join('|')", "href,/xlink|viewBox,null|href,/xlink"));
}

void test_xml_names() {
    Page p("<html><body></body></html>");
    p.eval("var P = s => new DOMParser().parseFromString(s, 'text/xml'), out = d => new XMLSerializer().serializeToString(d), E = e => [e.tagName, e.localName, e.prefix, e.namespaceURI].join(), A = e => Array.from(e.attributes, a => [a.name, a.localName, a.prefix, a.namespaceURI, a.value].join()).join(';'),"
           " M = '<r xmlns=\"urn:d\" xmlns:m=\"urn:m\" m:a=\"1\" b=\"2\"><m:c xml:lang=\"x\" m:d=\"3\"/><c/><s:svg xmlns:s=\"http://www.w3.org/2000/svg\"><s:g/></s:svg></r>', d = P(M), R = d.documentElement;");
    CHECK(p.expect("[R, ...R.children].map(E).join('|')", "r,r,,urn:d|m:c,c,m,urn:m|c,c,,urn:d|s:svg,svg,s,http://www.w3.org/2000/svg"));
    CHECK(p.expect("A(R) + '|' + A(R.firstChild)", "xmlns,xmlns,,http://www.w3.org/2000/xmlns/,urn:d;xmlns:m,m,xmlns,http://www.w3.org/2000/xmlns/,urn:m;m:a,a,m,urn:m,1;b,b,,,2|"
                   "xml:lang,lang,xml,http://www.w3.org/XML/1998/namespace,x;m:d,d,m,urn:m,3"));
    CHECK(p.expect("[R.getElementsByTagName('m:c').length, R.getElementsByTagName('c').length, R.getElementsByTagNameNS('urn:m', 'c').length, R.getElementsByTagNameNS('*', 'c').length, R.querySelectorAll('c').length, R.getAttributeNS('urn:m', 'a'), R.getElementsByTagNameNS('http://www.w3.org/2000/svg', '*').length].join()",
                   "1,1,1,2,2,1,2"));
    CHECK(p.expect("out(d) === M && R.children[2] instanceof SVGSVGElement", "true"));
    CHECK(p.expect("[R.lookupNamespaceURI('m'), R.lookupPrefix('urn:m'), R.isDefaultNamespace('urn:d'), R.lastChild.lookupNamespaceURI(null), document.lookupNamespaceURI(null)].join()", "urn:m,m,true,urn:d,http://www.w3.org/1999/xhtml"));
    // Feeds have names like these
    CHECK(p.expect("d = P('<Rss><pubDate Foo=\"x\">1</pubDate><pubdate/></Rss>'); R = d.documentElement; var q = R.firstChild; [R.nodeName, q.tagName, q.localName, d.getElementsByTagName('pubDate').length, d.getElementsByTagName('pubdate').length, d.getElementsByTagName('PUBDATE').length, q.textContent, q.getAttribute('Foo'), out(d)].join('|')",
                   "Rss|pubDate|pubDate|1|1|0|1|x|<Rss><pubDate Foo=\"x\">1</pubDate><pubdate/></Rss>"));
    CHECK(p.expect("d = document.implementation.createDocument('urn:q', 'Root'); d.documentElement.append(d.createElement('Kid')); out(d)", "<Root xmlns=\"urn:q\"><Kid xmlns=\"\"/></Root>"));
    // What scripts put in gets the declarations that it needs
    CHECK(p.expect("d = P('<a/>'); q = d.createElementNS('urn:p', 'p:b'); q.setAttributeNS('urn:k', 'k:c', '1'); q.append(d.createElementNS('urn:p', 'p:d')); d.documentElement.append(q); out(d)",
                   "<a><p:b xmlns:p=\"urn:p\" xmlns:k=\"urn:k\" k:c=\"1\"><p:d/></p:b></a>"));
}

// HTML 8.1.8.1: a handler sees the members of its element, its form and its document before the globals
void test_handler_scope() {
    Page p("<!doctype html><html><head><title>t</title></head><body onerror=\"got.push(typeof title, event === 'one', error, arguments.length); return true\">"
           "<form id=f action=/to name=fo><input id=i name=in value=v title=mine onclick=\"got.push(value, title, action, in2.id, URL === document.URL, own, this === i, event.type); value = 'new'; set = 'global'\"><input id=in2></form>"
           "<img id=m src=/p.png onerror=\"got.push(src, typeof action)\"><p id=p onclick=\"got.push(typeof value, typeof eval)\"></p></body></html>");
    p.eval("var got = [], value = 'global', own = 5, set = '';");
    CHECK(p.expect("i.click(); [got.splice(0).join(), i.value, value, set, 'set' in i].join(' ')",
                   "v,mine,https://example.com/to,in2,true,5,true,click new global global false"));
    CHECK(p.expect("m.dispatchEvent(new Event('error')); p.click(); got.splice(0).join()", "https://example.com/p.png,undefined,string,function"));
    // The window and <body> share some
    CHECK(p.expect("const f1 = () => {}; document.body.onload = f1; window.onresize = f1; [window.onerror === document.body.onerror, window.onerror('one', 2, 3, 4, 5), got.splice(0).join(), window.onload === f1, document.body.onresize === f1, document.body.onclick, typeof onafterprint].join()",
                   "true,true,undefined,true,5,5,true,true,,object"));
    CHECK(p.expect("window.onerror = null; [document.body.onerror, document.body.hasAttribute('onerror')].join()", ",true"));
    // The same source in another element has other names
    CHECK(p.expect("const q = document.createElement('p'); q.setAttribute('onclick', i.getAttribute('onclick')); document.body.append(q); let e1 = 0; window.onerror = (m) => { e1 = m; return true; }; window.action = 'w'; q.click(); got.splice(0).slice(0, 3).join() + ' ' + value", "global,,w new"));
}

// Nothing of ours is seen on the global object, and setters that it inherits run
void test_names_of_window() {
    Page p("<!doctype html><p>x</p>");
    CHECK(p.expect("const ours = (k) => /brwsr|^_(?!_rv_)/.test(String(k)), all = []; for (const k in window) all.push(k);"
                   "[Object.keys(window), Object.getOwnPropertyNames(window), Reflect.ownKeys(window), all].map((l) => l.filter(ours).join()).join()", ",,,"));
    CHECK(p.expect("var n = 0; Object.defineProperty(Object.getPrototypeOf(window), 'zz', { get() { return n; }, set(v) { n += v; }, configurable: true });"
                   "window.zz = 1; zz = 2; globalThis.zz += 4; [n, Object.hasOwn(window, 'zz')].join()", "10,false"));
}

void test_media_query_lists() {
    brwsr::Browser b(600, 400, true);
    b.load_html("<html><body><script>var got = [], m = matchMedia('(min-width: 700px)'), other = matchMedia('(min-width: 10px)'); m.onchange = (e) => got.push('on ' + e.matches);"
                "m.addListener((e) => got.push(e.media, e.type, e instanceof MediaQueryListEvent, e.target === m)); other.addEventListener('change', () => got.push('other'));</script></body></html>",
                brwsr::Url::parse("https://example.com/"));
    const auto run = [&](const char* code) { std::string out; b.js_engine().eval(code, &out); return out; };
    CHECK(run("String(m.matches)") == "false");
    b.resize(800, 400);
    b.resize(900, 400);
    CHECK(run("[innerWidth, outerWidth].join()") == "900,900");
    CHECK(run("[screen.width, screen.height, screen.availWidth, screen.availHeight, outerHeight].join()") == "900,400,900,400,400");
    CHECK(run("screen.orientation.type") == "landscape-primary");
    const std::string got = run("m.matches + ' ' + got.join()");
    if (got != "true on true,(min-width: 700px),change,true,true") std::fprintf(stderr, "  got:  %s\n", got.c_str());
    CHECK(got == "true on true,(min-width: 700px),change,true,true");
}

void test_document_mode_and_pageshow() {
    for (const char* doctype : {"", "<!doctype html>"}) {
        brwsr::Browser b(600, 400, true);
        b.load_html(std::string(doctype) + "<html><body><script>var got = []; for (const t of ['load', 'pageshow']) addEventListener(t, (e) => got.push(e.type, e.persisted, e instanceof PageTransitionEvent));</script></body></html>",
                    brwsr::Url::parse("https://example.com/"));
        std::string out;
        b.js_engine().eval("document.compatMode + ' ' + got.join()", &out);
        CHECK(out == std::string(*doctype ? "CSS1Compat" : "BackCompat") + " load,,false,pageshow,false,true");
    }
}

// Answers of Chromium, which also writes the XML declaration, and ?> in HTML where the standard has >
void test_processing_instructions() {
    Page p("<body>");
    CHECK(p.expect(R"JS(var out = []; const t = (f) => { try { out.push(String(f())); } catch (e) { out.push(e.name); } };
const d = new DOMParser().parseFromString('<?xml version="1.0"?><?xml-stylesheet  href="a" ?><r>a<?go  b c?><?x?><!--k-->z</r><?end?>', 'text/xml'), p = document.createProcessingInstruction('go', 'b c');
const list = (n) => [...n.childNodes].map((n) => n.nodeType + n.nodeName + '[' + n.nodeValue + ']').join();
t(() => list(d)); t(() => list(d.documentElement)); t(() => new XMLSerializer().serializeToString(d)); t(() => d.documentElement.textContent);
t(() => [p, p.target, p.data, p.nodeName, p.nodeType, p.nodeValue, p.textContent, p.length, p.ownerDocument === document, p instanceof CharacterData].join());
t(() => p.isEqualNode(d.documentElement.childNodes[1])); t(() => p.isEqualNode(document.createProcessingInstruction('og', 'b c')));
t(() => { const e = document.createElement('div'); e.append('x', p.cloneNode(), 'y'); return e.innerHTML + e.textContent + e.childNodes.length; });
t(() => { const q = p.cloneNode(); q.appendData('def'); q.deleteData(0, 2); q.textContent += '!'; return q.data; });
t(() => { const e = document.createElement('div'); e.append(p.cloneNode()); const r = new Range; r.setStart(e.firstChild, 1); r.setEnd(e.firstChild, 2); const f = r.cloneContents(); return f.firstChild.nodeType + f.firstChild.target + f.firstChild.data; });
for (const a of [['', ''], ['1a', ''], ['a b', ''], ['a', '?>'], ['\xe4', 'x'], ['xml', ''], ['a']]) t(() => document.createProcessingInstruction(...a).target);
t(() => new ProcessingInstruction); t(() => new Comment('abc').textContent); t(() => document.createTreeWalker(d, NodeFilter.SHOW_PROCESSING_INSTRUCTION).nextNode().target);
for (const x of ['', '"go"']) t(() => d.evaluate('count(//processing-instruction(' + x + '))', d, null, 1, null).numberValue);
t(() => new DOMParser().parseFromString('<p>a<?go b?>c', 'text/html').body.innerHTML); out.join('|'))JS",
        "7xml-stylesheet[href=\"a\" ],1r[null],7end[]|3#text[a],7go[b c],7x[],8#comment[k],3#text[z]|<?xml-stylesheet href=\"a\" ?><r>a<?go b c?><?x ?><!--k-->z</r><?end ?>|az|[object ProcessingInstruction],go,b c,go,7,b c,b c,3,true,true|true|false|"
        "x<?go b c>yxy3|cdef!|7go |InvalidCharacterError|InvalidCharacterError|InvalidCharacterError|InvalidCharacterError|\xC3\xA4|xml|TypeError|TypeError|abc|xml-stylesheet|4|1|<p>a<!--?go b?-->c</p>"));
}

} // namespace

void run_web_api_tests() {
    test_processing_instructions();
    if (!brwsr::JsEngine().available()) return;
    test_console();
    test_timer_arguments();
    test_proxies_as_callbacks();
    test_raw_text_markup();
    test_immediate_scripts();
    test_element_interfaces();
    test_fetch_body();
    test_byte_streams();
    test_transform_cancel();
    test_style_names();
    test_document_members();
    test_replaced_attribute_methods();
    test_database_names();
    test_node_constructors();
    test_names_of_new_elements();
    test_replaced_timers();
    test_navigator();
    test_interface_tags();
    test_element_factories();
    test_select();
    test_options_inside_elements();
    test_selected_content();
    test_replace_children();
    test_checked_state();
    test_input_values();
    test_retargeting();
    test_event_paths();
    test_node_arguments();
    test_svg_names();
    test_attribute_and_text_nodes();
    test_performance();
    test_performance_of_frames();
    test_dynamic_import();
    test_element_internals();
    test_paint_entries();
    test_script_clicks();
    test_xml_http_request();
    test_event_handler_scopes();
    test_order_of_handlers();
    test_handlers_of_window();
    test_module_names();
    test_restyle_inside_changed_host();
    test_form_named_properties();
    test_type_property();
    test_invalid_rules_inside();
    test_lists_of_nodes();
    test_names_are_read_once();
    test_import_rule_text();
    test_worker_options();
    test_worker_scope();
    test_file_reader_sync();
    test_navigator_of_workers();
    test_canvas_to_blob();
    test_event_fields();
    test_module_code();
    test_css_items();
    test_css_rules();
    test_css_rules_apply();
    test_css_texts();
    test_adopted_sheets();
    test_shared_sheet();
    test_disabled_sheets();
    test_document_title();
    test_inner_text_lines();
    test_dom_exceptions();
    test_geometry();
    test_element_namespaces();
    test_qualified_names();
    test_xml_names();
    test_handler_scope();
    test_names_of_window();
    test_media_query_lists();
    test_document_mode_and_pageshow();
}
