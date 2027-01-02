// Regression tests for JS bindings: events, DOM mutation, timing, network and layout reads
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/async_host.h"
#include "browser/browser.h"
#include "html/parser.h"
#include "js/js_engine.h"
#include "net/socket.h"
#include "net/websocket.h"

#ifndef _WIN32
#include <netinet/in.h>
#include <poll.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#endif
#include <unistd.h>

#ifdef __APPLE__
extern char** environ; // unistd.h declares it only on Linux
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_jsrt_tests();
int print_random_numbers();

void run_fetch_queue_tests();

namespace {

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

double thread_cpu_ms() {
#ifdef _WIN32
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
#else
    timespec t{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return static_cast<double>(t.tv_sec) * 1e3 + static_cast<double>(t.tv_nsec) / 1e6;
#endif
}

struct Page {
    std::unique_ptr<brwsr::Document> doc;
    brwsr::JsEngine js;

    explicit Page(const char* html, bool virtual_time = true) : doc(brwsr::parse_html(html)) {
        js.set_virtual_time(virtual_time);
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

// Answers every request on a free loopback port with the same page
class LoopbackServer {
public:
    using Handler = std::function<std::string(const std::string& request)>; // the body; runs on a thread per connection
    explicit LoopbackServer(const std::string& body) : LoopbackServer([body](const std::string&) { return body; }) {}
    explicit LoopbackServer(Handler h) : _handler(std::move(h)) {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof(a);
        _fd = brwsr::sockets::socket(AF_INET, SOCK_STREAM, 0);
        _ok = _fd >= 0 && ::bind(_fd, reinterpret_cast<sockaddr*>(&a), len) == 0 && ::listen(_fd, 64) == 0 &&
              ::getsockname(_fd, reinterpret_cast<sockaddr*>(&a), &len) == 0;
        _port = ntohs(a.sin_port);
        if (_ok) _thread = std::thread([this] { run(); });
    }
    ~LoopbackServer() {
        _stop = true;
        if (_thread.joinable()) _thread.join();
        for (auto& t : _connections) t.join();
        if (_fd >= 0) brwsr::sockets::close(_fd);
    }
    bool ok() const { return _ok; }
    std::string url(const char* path) const { return "http://127.0.0.1:" + std::to_string(_port) + path; }

private:
    void run() {
        while (!_stop) {
            auto p = brwsr::sockets::poll_fd(_fd, POLLIN);
            if (brwsr::sockets::poll(&p, 1, 20) <= 0) continue;
            const int c = brwsr::sockets::accept(_fd);
            if (c >= 0) _connections.emplace_back([this, c] { answer(c); });
        }
    }
    void answer(int c) {
        std::string req;
        char buf[4096];
        for (ssize_t n; req.find("\r\n\r\n") == std::string::npos && (n = brwsr::sockets::recv(c, buf, sizeof(buf), 0)) > 0;) req.append(buf, static_cast<size_t>(n));
        const std::string body = _handler(req);
        const std::string out = "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nConnection: close\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
        for (size_t off = 0; off < out.size();) {
            const ssize_t n = brwsr::sockets::send(c, out.data() + off, out.size() - off, MSG_NOSIGNAL);
            if (n <= 0) break;
            off += static_cast<size_t>(n);
        }
        brwsr::sockets::close(c);
    }

    Handler _handler;
    std::vector<std::thread> _connections;
    int _fd = -1;
    uint16_t _port = 0;
    bool _ok = false;
    std::atomic<bool> _stop{false};
    std::thread _thread;
};

void test_text_decoder_utf8() {
    Page p("<html><body></body></html>");
    CHECK(p.expect("new TextDecoder().decode(new Uint8Array([65,226,130,172]))", "A€"));
    CHECK(p.expect("(() => { const decoder = new TextDecoder();"
                   "return decoder.decode(new Uint8Array([226,130]), {stream:true}) + "
                   "decoder.decode(new Uint8Array([172])); })()", "€"));
}

void test_class_and_style_rules() {
    Page p("<html><head></head><body></body></html>");
    CHECK(p.expect(R"JS((() => {
        const C = class { constructor(value) { this.value = value; } read() { return this.value; } };
        const c = new C(42);
        return c.read();
    })())JS", "42"));
    CHECK(p.expect(R"JS((() => {
        const doc = document.implementation.createHTMLDocument('');
        const style = doc.createElement('style');
        doc.head.appendChild(style);
        const sheet = style.sheet;
        sheet.insertRule(':where(.item) { color: red; }', 0);
        const rule = sheet.cssRules[0];
        return rule instanceof CSSStyleRule && rule instanceof CSSRule &&
               rule.style instanceof CSSStyleDeclaration && rule.parentStyleSheet === sheet &&
               rule.selectorText === ':where(.item)' && rule.cssText.includes('color: red');
    })())JS", "true"));
}

void test_no_mse_toggle() {
    const char* prev = std::getenv("BRWSR_NO_MSE");
    std::string saved = prev ? prev : "";
    bool had_prev = (prev != nullptr);
#ifdef _WIN32
    _putenv_s("BRWSR_NO_MSE", "1");
#else
    setenv("BRWSR_NO_MSE", "1", 1);
#endif
    {
        Page p("<html><body></body></html>");
        CHECK(p.expect("[typeof MediaSource, typeof SourceBuffer, typeof MediaStream, typeof TimeRanges, typeof MediaSource].join(',')",
                       "undefined,undefined,function,function,undefined"));
    }
#ifdef _WIN32
    if (had_prev) _putenv_s("BRWSR_NO_MSE", saved.c_str());
    else _putenv("BRWSR_NO_MSE=");
#else
    if (had_prev) setenv("BRWSR_NO_MSE", saved.c_str(), 1);
    else unsetenv("BRWSR_NO_MSE");
#endif
    {
        Page p("<html><body></body></html>");
        CHECK(p.expect("[typeof MediaSource, typeof SourceBuffer, typeof MediaStream].join(',')",
                       "function,function,function"));
    }
}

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
    CHECK(p.expect("(() => { window.hits = []; s.setAttribute('ondrop', 'hits.push(this.id + event.type)'); pp.setAttribute('ondrop', 'hits.push(this.id + event.type)');"
                   "s.dispatchEvent(new Event('drop', { bubbles: true })); s.setAttribute('ondrop', 'hits.push(2); return false');"
                   "hits.push(s.dispatchEvent(new Event('drop', { cancelable: true }))); return hits.join(); })()", "sdrop,pdrop,2,false"));
    CHECK(p.expect("(() => { s.setAttribute('onclick', 'return false'); const f = s.onclick, e = () => new Event('click', { cancelable: true });"
                   "const r = [f === s.onclick, s.dispatchEvent(e())]; s.onclick = () => false; r.push(s.dispatchEvent(e()));"
                   "s.onclick = null; r.push(s.dispatchEvent(e())); return r.join(); })()", "true,false,false,true"));
    // One function per element and attribute, also for the same source
    CHECK(p.expect("(() => { const x = document.createElement('i'), y = document.createElement('i'), r = [];"
                   "for (const e of [x, y]) { e.setAttribute('onclick', 'window.seen = this.onclick.tag'); e.setAttribute('onkeyup', e.getAttribute('onclick')); }"
                   "x.onclick.tag = 'X'; y.onclick.tag = 'Y'; r.push(x.onclick === y.onclick, x.onclick === x.onkeyup, x.onclick === x.onclick);"
                   "x.dispatchEvent(new Event('click')); r.push(seen); y.dispatchEvent(new Event('click')); r.push(seen);"
                   "const f = x.onclick; x.setAttribute('onclick', '1'); r.push(f === x.onclick, x.onclick.tag); return r.join(); })()",
                   "false,false,true,X,Y,false,"));
    CHECK(p.expect("(() => { let r = ''; s.addEventListener('again', e => { try { s.dispatchEvent(e); } catch (x) { r += x.name; } });"
                   "const e = new Event('again'); s.dispatchEvent(e); s.dispatchEvent(e); return r; })()", "InvalidStateErrorInvalidStateError"));
    // Compiled once: 200 events with one source take much less CPU time than with a new source for each
    const auto events_ms = [&](bool new_source) {
        const std::string code = std::string("for (let i = 0; i < 200; i++) { s.setAttribute('ondblclick', 'window.zz=' + ") + (new_source ? "Math.random()" : "1") +
                                 " + ';' + 'if(window.nope){f(1,2,\"abc\");g({a:1,b:[1,2,3]});}'.repeat(40)); s.dispatchEvent(new Event('dblclick')); }";
        double best = 1e9;
        for (int i = 0; i < 3; ++i) {
            const double t0 = thread_cpu_ms();
            p.eval(code.c_str());
            best = std::min(best, thread_cpu_ms() - t0);
        }
        return best;
    };
    CHECK(events_ms(false) * 3 < events_ms(true));
}

void test_dom_writes() {
    Page p("<html><body><div id=a class='x y' title=t><p id=p>one<b id=b>two</b>three</p></div><input id=i value=v>"
           "<iframe id=f></iframe></body></html>");
    // log(fn) runs fn and returns the records of one observer on #a as text
    CHECK(p.expect("var $ = i => document.getElementById(i), a = $('a'), pp = $('p'), b = $('b');"
                   "var nm = n => n === null ? '-' : n.nodeType === 3 ? JSON.stringify(n.data) : n.id || n.nodeName;"
                   "var show = r => r.type === 'childList'"
                   "  ? nm(r.target) + '+[' + Array.from(r.addedNodes, nm) + ']-[' + Array.from(r.removedNodes, nm) + ']<' + nm(r.previousSibling) + '>' + nm(r.nextSibling)"
                   "  : r.type === 'attributes' ? nm(r.target) + '.' + r.attributeName + ':' + r.oldValue : nm(r.target) + '~' + r.oldValue;"
                   "var mo = new MutationObserver(() => {});"
                   "mo.observe(a, { attributes: true, attributeOldValue: true, childList: true, characterData: true, characterDataOldValue: true, subtree: true });"
                   "var log = fn => { mo.takeRecords(); fn(); return mo.takeRecords().map(show).join(' '); }; 1", "1"));

    // Every attribute setter reports the attribute and its old value
    CHECK(p.expect("log(() => { a.className = 'z'; a.title = 'u'; a.hidden = true; a.hidden = false; a.classList.add('k'); a.classList.toggle('z');"
                   "a.classList.replace('k', 'm'); a.classList.remove('m'); })",
                   "a.class:x y a.title:t a.hidden:null a.hidden: a.class:z a.class:z k a.class:k a.class:m"));
    CHECK(p.expect("log(() => { a.dataset.fooBar = 1; delete a.dataset.fooBar; delete a.dataset.nope; a.style.color = 'red'; a.style.cssText = 'top:0';"
                   "a.toggleAttribute('open'); a.toggleAttribute('open'); a.tabIndex = 3; b.id = 'b2'; b.id = 'b'; a.lang = 'en'; })",
                   "a.data-foo-bar:null a.data-foo-bar:1 a.style:null a.style:color: red; a.open:null a.open: a.tabindex:null b.id:b b.id:b2 a.lang:null"));
    // Writes without an effect: no record for absent or unchanged tokens, a record with the same value for assignments
    CHECK(p.expect("log(() => { a.removeAttribute('nope'); a.hidden = false; a.classList.toggle('q', false); a.className = ''; })", "a.class:"));
    CHECK(p.expect("a.className = ' x  y x '; a.classList.add('y', 'w'); a.className", "x y w"));
    CHECK(p.expect("a.className = 'a b c'; a.classList.replace('c', 'a'); a.className", "a b"));

    // Child list changes carry nodes and siblings
    CHECK(p.expect("log(() => pp.appendChild(document.createElement('i')))", "p+[I]-[]<\"three\">-"));
    CHECK(p.expect("log(() => pp.insertBefore(document.createElement('u'), b))", "p+[U]-[]<\"one\">b"));
    CHECK(p.expect("log(() => pp.replaceChild(document.createElement('s'), pp.childNodes[1]))", "p+[S]-[U]<\"one\">b"));
    CHECK(p.expect("log(() => pp.childNodes[1].remove())", "p+[]-[S]<\"one\">b"));
    CHECK(p.expect("log(() => a.appendChild(b))", "p+[]-[b]<\"one\">\"three\" a+[b]-[]<p>-"));
    CHECK(p.expect("log(() => { a.appendChild(b); a.insertBefore(pp, b); })", ""));
    CHECK(p.expect("log(() => { pp.textContent = 'new'; pp.firstChild.data = 'v2'; pp.firstChild.nodeValue = 'v3'; })",
                   "p+[\"v3\"]-[\"one\",\"three\",I]<->- \"v3\"~new \"v3\"~v2"));
    CHECK(p.expect("log(() => { pp.innerHTML = '<i id=n1></i>t'; pp.innerHTML = ''; pp.innerHTML = ''; pp.textContent = ''; })",
                   "p+[n1,\"t\"]-[\"v3\"]<->- p+[]-[n1,\"t\"]<->-"));
    CHECK(p.expect("log(() => { b.outerHTML = '<q id=q1></q><q id=q2></q>'; })", "a+[q1,q2]-[b]<p>-"));
    CHECK(p.expect("log(() => { $('q1').after('s', document.createElement('hr')); $('q2').replaceWith('e'); })",
                   "a+[\"s\",HR]-[]<q1>q2 a+[\"e\"]-[q2]<HR>-"));
    CHECK(p.expect("(() => { const f = document.createDocumentFragment(); f.append('1', '2'); return log(() => pp.appendChild(f)); })()",
                   "p+[\"1\",\"2\"]-[]<->-"));

    // One record per observer, with the options of every matching registration
    CHECK(p.expect("(() => { const m = new MutationObserver(() => {}); m.observe(a, { attributes: true, subtree: true });"
                   "m.observe(pp, { attributeFilter: ['class'], attributeOldValue: true }); pp.className = 'one'; pp.className = 'two'; pp.title = 'x';"
                   "const r = m.takeRecords().map(show).join(' '); m.observe(a, { childList: true }); a.title = 'zz'; return r + '|' + m.takeRecords().length; })()",
                   "p.class:null p.class:one p.title:null|0"));

    // Writes which change nothing leave style and layout clean, writes which do still mark them
    p.eval("mo.disconnect(); a.setAttribute('class', 'on'); a.hidden = false; a.style.color = 'red'; $('i').value = 'typed'; 1");
    auto dirty_after = [&](const char* code) {
        p.doc->dirty_style = p.doc->dirty_layout = p.doc->dirty_paint = p.doc->has_subtree_dirty_style = false;
        p.eval(code);
        return p.doc->dirty_style || p.doc->dirty_layout || p.doc->dirty_paint || p.doc->has_subtree_dirty_style;
    };
    for (const char* code : { "a.className = 'on'", "a.classList.add('on')", "a.classList.remove('off')", "a.classList.toggle('on', true)",
                              "a.hidden = false", "a.setAttribute('class', 'on')", "a.removeAttribute('nope')", "a.style.color = 'red'",
                              "a.toggleAttribute('nope', false)", "a.title = a.title", "$('i').value = 'typed'", "$('i').checked = false",
                              "a.appendChild(a.lastChild)" })
        if (dirty_after(code)) CHECK(!code); else CHECK(code);
    for (const char* code : { "a.className = 'off'", "a.classList.add('on')", "a.hidden = true", "a.removeAttribute('hidden')", "a.style.color = 'blue'",
                              "$('i').value = 'more'", "$('i').checked = true", "a.appendChild(a.firstChild)", "$('f').src = $('f').src" })
        if (dirty_after(code)) CHECK(code); else CHECK(!code);
}


void test_inline_handler_gc() {
    Page p("<html><body><div id=a onclick='window.n = 1'><b id=b></b></div><div id=c onclick='window.n = 2'></div>"
           "<div id=d onclick='window.n = 3'></div><div id=e onclick='window.n = 3'></div></body></html>");
    // True once the collector has dropped an object made after the call
    auto collect = [&] {
        p.eval("probe = new WeakRef({}); 0");
        for (int i = 0; i < 400; ++i)
            if (p.eval("for (let i = 0; i < 20000; i++) junk = [{ i }, [i]]; junk = null; probe.deref() === undefined") == "true") return true;
        return false;
    };
    p.eval("var probe, junk, dead, fa, fc, b, $ = s => document.getElementById(s); 0");
    p.eval("fa = $('a').onclick; fa.tag = 7; fc = $('c').onclick; fc.tag = 8; b = $('b'); 0");
    p.eval("$('a').remove(); 0"); // from now on only its child is referenced
    p.eval("dead = new WeakRef($('d')); $('d').dispatchEvent(new Event('click')); $('d').remove(); $('e').dispatchEvent(new Event('click')); 0"); // rivr keeps the last closure of each function
    CHECK(collect());
    CHECK(collect());
    CHECK(p.expect("[b.parentNode.onclick === fa, b.parentNode.onclick.tag, $('c').onclick === fc, $('c').onclick.tag].join()", "true,7,true,8"));
    CHECK(p.expect("b.parentNode.dispatchEvent(new Event('click')); n", "1"));
    // A handler which only ran does not keep a removed element
    CHECK(p.expect("dead.deref() === undefined", "true"));
}

// What is not in the page lives as long as a script can get to any part of it, whatever it listens to
void test_detached_trees_are_collected() {
    Page p("<html><body><div id=box></div><template id=t><i></i></template></body></html>");
    auto collect = [&] { p.js.runtimes_are_separate(); return p.js.runtimes_are_separate(); };
    p.eval("var refs = {}, hits = [], keep = {}, box = document.getElementById('box');"
           "var tree = (name, use) => { const top = document.createElement('div'); top.innerHTML = '<p><b></b></p><template><u></u></template>'; top.attachShadow({ mode: 'open' }).innerHTML = '<s></s>';"
           "  for (const n of [top, top.querySelector('b'), top.shadowRoot, top.shadowRoot.firstChild, top.lastChild.content, top.lastChild.content.firstChild]) {"
           "    n.mine = { n, top }; n.addEventListener('ping', () => hits.push(name + n.nodeName)); n.onclick = () => top; }"
           "  refs[name] = new WeakRef(top); use(top); };"
           "var alive = () => Object.keys(refs).filter(k => refs[k].deref()).join(); 0");
    p.eval("tree('never', () => {}); tree('removed', t => { box.append(t); t.remove(); }); tree('wiped', t => { box.append(t); box.innerHTML = ''; }); tree('shown', t => box.append(t));"
           "tree('child', t => keep.child = t.querySelector('b')); tree('shadow', t => keep.shadow = t.shadowRoot.firstChild); tree('content', t => keep.content = t.lastChild.content.firstChild);"
           "tree('listener', t => document.addEventListener('ask', () => hits.push(t.mine.top === t))); tree('map', t => (keep.map = new WeakMap()).set(box, t)); 0");
    p.eval("tree('last', () => {}); 0"); // the engine keeps the last closure of each function
    CHECK(collect());
    CHECK(p.expect("alive().replace(',last', '')", "shown,child,shadow,content,listener,map"));
    CHECK(p.expect("keep.child.parentNode.parentNode.dispatchEvent(new Event('ping')); keep.shadow.getRootNode().host.querySelector('b').dispatchEvent(new Event('ping'));"
                   "keep.content.dispatchEvent(new Event('ping')); document.dispatchEvent(new Event('ask')); const h = hits.join(); hits = []; h",
                   "childDIV,shadowB,contentU,true"));
    CHECK(p.expect("keep.child.mine.top === refs.child.deref() && typeof keep.child.onclick === 'function' && keep.shadow.getRootNode().mine.top.mine.n === refs.shadow.deref()", "true"));
    // The content of a <template> in the page belongs to the page
    p.eval("document.getElementById('t').content.firstChild.mine = 5; 0");
    CHECK(collect());
    CHECK(p.expect("document.getElementById('t').content.firstChild.mine", "5"));
    p.eval("keep = {}; box.textContent = ''; 0");
    CHECK(collect());
    CHECK(p.expect("alive().replace(',last', '')", "listener"));
    // Minor collections: old trees that get young parts
    p.eval("var old = document.createElement('div'); old.append(document.createElement('p')); 0");
    CHECK(collect());
    p.eval("old.firstChild.addEventListener('ping', () => hits.push('young')); old.firstChild.mine = { v: 6 }; old = new Proxy({ n: old }, {}); 0");
    p.eval("for (let i = 0; i < 400; i++) { for (let j = 0; j < 20000; j++) hits.junk = [{ j }, [j]]; } hits.junk = null; 0");
    CHECK(p.expect("old.n.firstChild.dispatchEvent(new Event('ping')); hits.join() + old.n.firstChild.mine.v", "young6"));
}

void test_insertion_errors() {
    Page p("<html><body><div id=a><b id=b></b></div><div id=c><i id=i></i></div></body></html>");
    p.eval("var $ = s => document.getElementById(s), a = $('a'), b = $('b'), c = $('c'), i = $('i'), d = document.createElement('u');"
           "var named = f => { try { f(); return 'none'; } catch (e) { return e.name + (e instanceof DOMException); } }; var html = document.body.innerHTML");
    CHECK(p.expect("[() => a.insertBefore(d, i), () => a.replaceChild(d, i), () => a.removeChild(i), () => a.removeChild(d)].map(named).join()",
                   "NotFoundErrortrue,NotFoundErrortrue,NotFoundErrortrue,NotFoundErrortrue"));
    CHECK(p.expect("[() => b.appendChild(a), () => b.insertBefore(a, null), () => a.replaceChild(a, b), () => a.appendChild(a)].map(named).join()",
                   "HierarchyRequestErrortrue,HierarchyRequestErrortrue,HierarchyRequestErrortrue,HierarchyRequestErrortrue"));
    CHECK(p.expect("document.body.innerHTML === html && d.parentNode === null", "true"));
    // Valid calls do not throw, also next to itself
    CHECK(p.expect("[() => a.insertBefore(d, b), () => a.insertBefore(d, d), () => a.replaceChild(b, d), () => a.replaceChild(b, b), () => a.removeChild(b), () => a.insertBefore(b, null)].map(named).join()",
                   "none,none,none,none,none,none"));
    CHECK(p.expect("a.innerHTML", "<b id=\"b\"></b>"));

    // The host of a shadow tree and the template around its content count as ancestors, for all ways to insert
    Page q("<html><body><div id=o><div id=h></div></div><template id=t><p><template id=u><i></i></template></p></template></body></html>");
    q.eval("var $ = s => document.getElementById(s), o = $('o'), h = $('h'), t = $('t'), sr = h.attachShadow({ mode: 'open' }); sr.innerHTML = '<b></b><s></s>';"
           "var b = sr.firstChild, inner = t.content.querySelector('template'), i = inner.content.firstChild, frag = document.createDocumentFragment();"
           "var named = f => { try { f(); return 'none'; } catch (e) { return e.name; } }; var html = document.body.innerHTML;"
           "var all = x => [() => sr.appendChild(x), () => sr.insertBefore(x, b), () => sr.replaceChild(x, b), () => b.appendChild(x), () => b.append(x), () => b.prepend(x),"
           "  () => b.before(x), () => b.after(x), () => b.replaceWith(x), () => sr.append(x), () => sr.prepend(x), () => b.insertAdjacentElement('beforebegin', x),"
           "  () => b.insertAdjacentElement('afterbegin', x), () => b.insertAdjacentElement('beforeend', x), () => b.insertAdjacentElement('afterend', x)].map(named);");
    CHECK(q.expect("[...new Set(all(h).concat(all(o)))].join()", "HierarchyRequestError"));
    CHECK(q.expect("named(() => b.replaceChildren(h)) + named(() => b.replaceChildren(o))", "HierarchyRequestErrorHierarchyRequestError"));
    CHECK(q.expect("[() => t.content.appendChild(t), () => i.append(t), () => inner.content.append(inner), () => inner.content.append(inner.parentNode)].map(named).join()",
                   "HierarchyRequestError,HierarchyRequestError,HierarchyRequestError,HierarchyRequestError"));
    CHECK(q.expect("document.body.innerHTML === html && h.isConnected && t.isConnected && sr.innerHTML", "<b></b><s></s>"));
    CHECK(q.expect("t.cloneNode(true).content.firstChild.localName", "p"));
    // Neighbours of the host, fragments and other templates stay allowed
    CHECK(q.expect("var x = document.createElement('u'), t2 = document.createElement('template');"
                   "[() => sr.append(x), () => o.append(x), () => frag.append(x), () => sr.append(frag), () => t2.content.append(t), () => i.append(h), () => document.body.append(o)].map(named).join()",
                   "none,none,none,none,none,none,none"));
}

void test_timers_and_frames() {
    {
        Page p("<html><body></body></html>");
        // Virtual time: a tick moves the clock, nothing runs before its delay
        CHECK(p.expect("var o = [], t0 = performance.now(), d0 = Date.now(), at = n => () => o.push([n, performance.now() - t0 >= n, Date.now() - d0 >= n - 1].join(':'));"
                       "for (const n of [300, 5, 100, 40]) setTimeout(at(n), n); o.length", "0"));
        p.js.tick_timers(50.0);
        CHECK(p.expect("o.join()", "5:true:true,40:true:true"));
        p.js.tick_timers(20.0);
        CHECK(p.expect("o.length", "2"));
        p.js.tick_timers(400.0);
        CHECK(p.expect("o.join()", "5:true:true,40:true:true,100:true:true,300:true:true"));
        // The clock also moves when nothing is pending
        p.eval("t0 = performance.now(); d0 = Date.now()");
        p.js.tick_timers(1000.0);
        CHECK(p.expect("var a = performance.now() - t0, b = new Date() - d0; a >= 1000 && a < 3000 && Math.abs(a - b) < 50", "true"));
        // An interval keeps its period
        p.eval("var n = 0, h = setInterval(() => { n++; }, 100)");
        for (int i = 0; i < 10; ++i) p.js.tick_timers(100.0);
        CHECK(p.expect("clearInterval(h); n >= 10 && n <= 13", "true"));
    }
    {
        Page p("<html><body></body></html>");
        // One timestamp per frame, requests made in a callback wait for the next frame, cancel works inside a frame
        p.eval("var o = [], c; requestAnimationFrame(t => { window.t1 = t; o.push('a'); cancelAnimationFrame(c); Promise.resolve().then(() => o.push('m'));"
               "  requestAnimationFrame(t => { window.t2 = t; o.push('d'); }); });"
               "requestAnimationFrame(t => { for (const e = performance.now() + 3; performance.now() < e;); o.push('b' + (t === t1)); });"
               "c = requestAnimationFrame(() => o.push('c')); requestAnimationFrame(t => { o.push('e' + (t === t1)); throw new Error('expected'); });"
               "requestAnimationFrame(t => o.push('f' + (t === t1 && t <= performance.now()))); const x = requestAnimationFrame(() => o.push('x')); cancelAnimationFrame(x);");
        CHECK(p.js.has_pending_work());
        p.js.run_animation_frame();
        CHECK(p.expect("o.join()", "a,m,btrue,etrue,ftrue"));
        p.js.run_animation_frame();
        CHECK(p.expect("o.join() + (t2 > t1)", "a,m,btrue,etrue,ftrue,dtrue"));
        CHECK(!p.js.has_pending_work());
        // A tick without own frames runs about one frame per 16.7 ms and keeps the order with timers
        p.eval("o = []; let k = 0; (function f(t) { o.push(t); if (++k < 200) requestAnimationFrame(f); })(0)");
        p.js.tick_timers(500.0);
        CHECK(p.expect("var s = o.slice(1); s.length >= 28 && s.length <= 36 && s.every((t, i) => !i || t - s[i - 1] > 16)", "true"));
    }
    {
        // Real time: advance is ignored, a timer fires when it is due and not before
        Page p("<html><body></body></html>", false);
        p.eval("var r = 0, t0 = performance.now(); setTimeout(() => { r = performance.now() - t0; }, 30); requestAnimationFrame(() => { window.f = 1; })");
        p.js.tick_timers(1000.0);
        CHECK(p.expect("r + ',' + window.f", "0,undefined"));
        CHECK(p.js.next_wakeup_ms() >= 0.0 && p.js.next_wakeup_ms() <= 30.0);
        p.js.run_animation_frame();
        std::this_thread::sleep_for(std::chrono::milliseconds(31));
        p.js.tick_timers(0.0);
        CHECK(p.expect("(r >= 30) + ',' + window.f", "true,1"));
        CHECK(p.js.next_wakeup_ms() < 0.0);
    }
    {
        // A page gets one animation frame per rendered frame
        brwsr::Browser b(200, 100, true);
        CHECK(b.load_html("<html><body><script>var n = 0, s = new Set();</script></body></html>", brwsr::Url::parse("https://example.com/")));
        std::string res;
        CHECK(b.js_engine().eval("for (let i = 0; i < 5; i++) (function f(t) { if (t) { n++; s.add(t); } requestAnimationFrame(f); })()", &res));
        for (int i = 0; i < 20; ++i) b.tick_frame(false, 1.0f / 60.0f);
        CHECK(b.js_engine().eval("n + ',' + s.size", &res) && res == "100,20");
    }
}

// The interactive engine thread, without a window
void test_real_time_pacing() {
#ifndef BRWSR_KRNL
    brwsr::AsyncBrowserHost host(320, 200);
    host.navigate("data:text/html,<title>start</title><script>"
                  "let n=0,t0=0,early=0,order=0,last=0;const T=()=>performance.now();"
                  "const timers=k=>{if(!k){document.body.textContent='done';document.title=['done',n,Math.round(span),early,order,Math.round(T()-t1)].join(' ');return}"
                  "const s=T();setTimeout(()=>{if(T()-s<29.9)early++;timers(k-1)},30)};let span=0,t1=0;"
                  "requestAnimationFrame(function f(t){if(!t0)t0=t;if(n%26%26t<=last)order++;last=t;"
                  "if(++n<41)requestAnimationFrame(f);else{span=t-t0;t1=T();timers(10)}})</script>");
    std::string title;
    for (int i = 0; i < 4000 && title.rfind("done", 0) != 0; ++i) {
        host.tick_compositor(false, 1.0f / 60.0f);
        title = host.window_title();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    host.shutdown();
    int frames = 0, span = 0, early = -1, order = -1, timers = 0;
    CHECK(std::sscanf(title.c_str(), "done %d %d %d %d %d", &frames, &span, &early, &order, &timers) == 5);
    // 40 intervals of 16.7 ms: never faster than the display, and without the 200 ms idle steps of the engine thread
    CHECK(frames == 41 && span >= 640 && span < 40 * 100);
    CHECK(early == 0 && order == 0);
    CHECK(timers >= 300 && timers < 10 * 150);
    if (span >= 4000 || timers >= 1500 || early != 0) std::fprintf(stderr, "  got:  %s\n", title.c_str());
#endif
}

// Every read of the layout sees the writes before it, however short ago the last layout was
void test_layout_reads() {
    brwsr::Browser b(800, 600, true);
    CHECK(b.load_html("<html><body style='margin:0'><div id=d style='height:10px'></div><div id=e style='height:5px'>x</div>"
                      "<div id=w><p id=i style='height:20px;margin:0'>in</p></div><div id=v style='height:10px'></div>"
                      "<iframe id=f style='border:0;width:400px' srcdoc='<!doctype html><html><body style=\"margin:0\"><div id=g style=\"height:7px\"></div>'></iframe></body></html>",
                      brwsr::Url::parse("http://127.0.0.1:1/")));
    b.update();
    auto expect = [&](const char* code, const char* want) {
        std::string got, err;
        if (!b.js_engine().eval(code, &got, &err)) got = "error: " + err;
        if (got != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", got.c_str(), want);
        return got == want;
    };
    CHECK(expect("var $ = i => document.getElementById(i), d = $('d'), e = $('e'), v = $('v'), r = [], top_ = n => n.getBoundingClientRect().top;"
                 "for (let i = 1; i <= 5; i++) { d.style.height = i * 10 + 'px';"
                 "  r.push([d.getBoundingClientRect().height, d.offsetHeight, top_(e), getComputedStyle(d).height].join(':')); } r.join()",
                 "10:10:10:10px,20:20:20:20px,30:30:30:30px,40:40:40:40px,50:50:50:50px"));
    CHECK(expect("r = []; for (const w of [100, 200, 300]) { d.style.width = w + 'px'; r.push(getComputedStyle(d).width); } r.join()", "100px,200px,300px"));
    CHECK(expect("r = []; for (let i = 0; i < 4; i++) { d.hidden = !d.hidden; r.push(top_(e)); } r.join()", "0,50,0,50"));
    CHECK(expect("r = []; for (let i = 0; i < 3; i++) { const n = document.createElement('div'); n.style.height = '4px'; d.before(n); r.push(top_(d)); } r.join()",
                 "4,8,12"));

    // Inside an iframe, also when the page resizes the frame
    CHECK(expect("var g = $('f').contentDocument.getElementById('g'); r = [];"
                 "for (const h of [11, 22, 33]) { g.style.height = h + 'px'; r.push(g.getBoundingClientRect().height); }"
                 "for (const w of [300, 200]) { $('f').style.width = w + 'px'; r.push(g.getBoundingClientRect().width); } r.join()", "11,22,33,300,200"));

    // Reads without a change in between do not lay out again; every layout sets dirty_paint
    auto* doc = const_cast<brwsr::Document*>(b.document());
    brwsr::Document* frame = doc->get_element_by_id("f")->iframe_doc.get();
    CHECK(expect("d.style.height = '60px'; g.style.height = '44px'; [d.offsetHeight, g.offsetHeight].join()", "60,44"));
    CHECK(doc->dirty_paint && frame->dirty_paint);
    doc->dirty_paint = frame->dirty_paint = false;
    CHECK(expect("var sum = 0; for (let i = 0; i < 500; i++) sum += d.offsetHeight + g.offsetHeight + parseInt(getComputedStyle(d).height); sum", "82000"));
    CHECK(!doc->dirty_paint && !frame->dirty_paint);

    // Elements outside the document have no box
    CHECK(expect("var n = document.createElement('div'); n.style.height = '9px'; n.innerHTML = '<b>x</b>'; const box = x => [x.getBoundingClientRect().height, x.offsetHeight].join(':');"
                 "r = [box(n)]; document.body.prepend(n); r.push(box(n)); n.remove(); r.push(box(n), box(n.firstChild)); r.join()", "0:0,9:9,0:0,0:0"));

    // A handler removes nodes of the last layout and reads; then they are destroyed
    CHECK(expect("r = []; d.remove(); for (const x of [...document.body.children]) if (!x.id) x.remove();"
                 "$('w').addEventListener('click', () => { r.push(top_(v)); $('w').innerHTML = ''; r.push(top_(v), $('w').offsetHeight); }); top_($('w'))", "5"));
    b.click_at(5, 15);
    CHECK(expect("r.join() + ' ' + top_(v)", "25,5,0 5"));
}

// The tags of <html>, <head> and <body> are optional
void test_document_structure() {
    const char* const cases[][2] = {
        {"<body style=\"margin:0\">x</body>", "<html><head></head><body style=\"margin:0\">x</body></html>"},
        {"<!DOCTYPE html><body style=\"margin:0\"><p>x", "<html><head></head><body style=\"margin:0\"><p>x</p></body></html>"},
        {"<head><title>t</title></head><body class=b>x</body>", "<html><head><title>t</title></head><body class=\"b\">x</body></html>"},
        {"<title>t</title>\nhello <b>w</b>", "<html><head><title>t</title>\n</head><body>hello <b>w</b></body></html>"},
        {"<body class=b>x</body>tail<p>q</p>", "<html><head></head><body class=\"b\">xtail<p>q</p></body></html>"},
        {"<body><p>x</p></body>\n<!--c-->", "<html><head></head><body><p>x</p>\n</body><!--c--></html>"},
        // Without </head>
        {"<!doctype html><html><head><title>t</title><body class=b>x", "<html><head><title>t</title></head><body class=\"b\">x</body></html>"},
        {"<html lang=en><head><meta charset=utf-8><p>x</p></html>", "<html lang=\"en\"><head><meta charset=\"utf-8\"></head><body><p>x</p></body></html>"},
        {"<head><title>t</title>text", "<html><head><title>t</title></head><body>text</body></html>"},
        // Implied <head>, loose content around the elements, repeated tags
        {"<style>p{}</style><link rel=x><script>1</script><div>x</div><style>q{}</style>",
         "<html><head><style>p{}</style><link rel=\"x\"><script>1</script></head><body><div>x</div><style>q{}</style></body></html>"},
        {"<head></head><style>p{}</style><body>x", "<html><head><style>p{}</style></head><body>x</body></html>"},
        {"<p>a</p><body class=b id=i>c</body><body class=d title=t>e</body>", "<html><head></head><body class=\"b\" id=\"i\" title=\"t\"><p>a</p>ce</body></html>"},
        {"<html class=a><body>x</body></html><html class=b id=i>y", "<html class=\"a\" id=\"i\"><head></head><body>xy</body></html>"},
        {"<p>a</p><html lang=en><body class=b>c", "<html lang=\"en\"><head></head><body class=\"b\"><p>a</p>c</body></html>"},
        {"<p>a<html lang=en><b>b<body class=b id=i>c</b>d<body class=x title=t>", "<html lang=\"en\"><head></head><body class=\"b\" id=\"i\" title=\"t\"><p>a<b>bc</b>d</p></body></html>"},
        {"<div><template><body class=b></template></div>", "<html><head></head><body><div><template></template></div></body></html>"},
        {"", "<html><head></head><body></body></html>"},
        // White space before <head> is dropped, the one after </body> belongs to the body
        {"<!doctype html>\n<html>\n<head>\n<title>t</title>\n</head>\n<body>\nx\n</body>\n</html>\n",
         "<html><head>\n<title>t</title>\n</head>\n<body>\nx\n\n\n</body></html>"},
    };
    for (const auto& c : cases) {
        Page p(c[0]);
        CHECK(p.expect("document.documentElement.outerHTML", c[1]));
        CHECK(p.expect("[document.documentElement.children.length, document.head === document.documentElement.children[0], document.body === document.documentElement.children[1]].join()", "2,true,true"));
    }
    Page q("<!--a--><p>x</p><!--b-->");
    const auto& top = q.doc->root->children;
    CHECK(top.size() == 2 && top[0]->type == brwsr::NodeType::Comment && top[1]->tag == "html");
    CHECK(q.expect("document.body.innerHTML", "<p>x</p><!--b-->"));
    // The document's own children, as a live list (including DocumentType)
    Page d("<!--a-->\n<!doctype html>\n<html><head></head><body></body></html>\n<!--z-->\n");
    CHECK(d.expect("var l = document.childNodes, k = document.children, names = () => [...l].map(n => n.nodeName).join(); [names(), k.length, k[0] === document.documentElement, l[1] === document.doctype].join()",
                   "#comment,html,HTML,#comment,1,true,true"));
    CHECK(d.expect("[document.firstChild === l[0], document.lastChild === l[3], l === document.childNodes, k === document.children].join()", "true,true,true,true"));
    CHECK(d.expect("document.firstChild.remove(); document.firstChild.remove(); [names(), document.firstChild === document.documentElement].join()", "HTML,#comment,true"));

    brwsr::Browser b(800, 600, true);
    CHECK(b.load_html("<body style='margin:0'><iframe id=f style='border:0;width:400px' srcdoc='<body style=\"margin:0\"><div id=g>x</div>'></iframe>",
                      brwsr::Url::parse("http://127.0.0.1:1/")));
    b.update();
    std::string got, err;
    CHECK(b.js_engine().eval("var f = document.getElementById('f'), r = f.contentDocument.getElementById('g').getBoundingClientRect();"
                             "[f.getBoundingClientRect().left, r.left, r.top, r.width].join()", &got, &err) && got == "0,0,0,400");
}

// Documents of DOMParser and DOMImplementation, also through methods taken from the document of the page
void test_documents_without_window() {
    Page p("<html><head></head><body><p id='live'>live</p></body></html>");
    p.eval("var parse = (s, t) => new DOMParser().parseFromString(s, t || 'text/html');"
           "var d = parse('<!doctype html><html lang=x><head><title> A  B </title></head><body class=k><p id=i>1</p><p name=z>2</p></body></html>');");
    CHECK(p.expect("['querySelector', 'getElementsByTagName'].map(m => { const r = document[m].call(d, 'body'); return (r.nodeType ? r : r[0]) === d.body; }).join()", "true,true"));
    CHECK(p.expect("[document.getElementById.call(d, 'live'), document.querySelectorAll.call(d, 'p').length, document.contains.call(d, document.body), d.contains(d.body)].join()", ",2,false,true"));
    CHECK(p.expect("[d.title, d.body.className, d.documentElement.lang, d.doctype.name, d.nodeType, d.nodeName, d instanceof HTMLDocument].join('|')", "A B|k|x|html|9|#document|true"));
    CHECK(p.expect("[d.body.ownerDocument === d, d.ownerDocument, d.documentElement.parentNode === d, d.body.getRootNode() === d, d.body.isConnected].join()", "true,,true,true,true"));
    CHECK(p.expect("(() => { const n = d.getElementById('i'); document.body.append(n); const r = [n.ownerDocument === document, d.querySelectorAll('p').length]; n.remove(); return r.join(); })()", "true,1"));
    CHECK(p.expect("(() => { const c = document.implementation.createHTMLDocument('t<'), b = c.createElement('body'); c.body = b; c.title += 'u'; return c.documentElement.outerHTML + (c.body === b); })()",
                   "<html><head><title>t&lt;u</title></head><body></body></html>true"));
    CHECK(p.expect("(() => { const x = parse('<a><b/><b/></a>', 'text/xml'); return [x.documentElement.localName, x.getElementsByTagName('b').length, x.body, x instanceof XMLDocument].join(); })()", "a,2,,true"));
    CHECK(p.expect("(() => { window.hit = 0; parse('<img src=x onerror=\"hit = 1\"><script>hit = 2</' + 'script>'); return hit; })()", "0"));
    // One node keeps its document, all others go
    CHECK(p.expect("(() => { const b = parse('<i>k</i>').body; for (let i = 0; i < 3000; i++) parse('<p>' + i + '</p>'); return b.innerHTML + (b.ownerDocument.body === b); })()", "<i>k</i>true"));
}

void test_live_collections() {
    Page p("<html><body><ul id=u><li id=a class='x y'>1</li>t<li id=b>2</li></ul><p id=o></p></body></html>");
    p.eval("var $ = s => document.getElementById(s), u = $('u'), o = $('o'), li = (id, c) => { const e = document.createElement('li'); if (id) e.id = id; if (c) e.className = c; return e; };"
           "var ch = u.children, cn = u.childNodes, tag = u.getElementsByTagName('li'), all = document.getElementsByTagName('LI'), cls = document.getElementsByClassName('x'), star = u.getElementsByTagName('*');"
           "var ids = l => [...l].map(e => e.id || e.nodeName).join('')");
    // One object per element and argument, with the right type
    CHECK(p.expect("[ch === u.children, cn === u.childNodes, tag === u.getElementsByTagName('li'), all === document.getElementsByTagName('LI'), tag !== all, ch !== o.children].join()",
                   "true,true,true,true,true,true"));
    CHECK(p.expect("[ch instanceof HTMLCollection, cn instanceof NodeList, tag instanceof HTMLCollection, ch.item(1).id, ch.item(9), ch.b === $('b'), ch.namedItem('a') === $('a')].join()",
                   "true,true,true,b,,true,true"));
    // Lists held by the script follow every kind of change
    auto lists = [&](const char* change, const char* want) {
        p.eval(change);
        return p.expect("[ch, cn, tag, all, cls, star].map(ids).join()", want);
    };
    CHECK(lists("0", "ab,a#textb,ab,ab,a,ab"));
    CHECK(lists("u.appendChild(li('c', 'x'))", "abc,a#textbc,abc,abc,ac,abc"));
    CHECK(lists("u.insertBefore(li('d', 'x'), $('b'))", "adbc,a#textdbc,adbc,adbc,adc,adbc"));
    CHECK(lists("u.insertBefore($('c'), u.firstChild)", "cadb,ca#textdb,cadb,cadb,cad,cadb"));
    CHECK(lists("$('d').remove()", "cab,ca#textb,cab,cab,ca,cab"));
    CHECK(lists("var f = document.createDocumentFragment(); f.append(li('e'), 'z', li('f', 'x')); u.insertBefore(f, $('b'))", "caefb,ca#texte#textfb,caefb,caefb,caf,caefb"));
    CHECK(lists("u.replaceChild(li('g'), $('e'))", "cagfb,ca#textg#textfb,cagfb,cagfb,caf,cagfb"));
    CHECK(lists("o.append($('g'))", "cafb,ca#text#textfb,cafb,cafbg,caf,cafb"));
    CHECK(lists("$('f').innerHTML = '<ol><li id=h class=x></li></ol>'", "cafb,ca#text#textfb,cafhb,cafhbg,cafh,cafOLhb"));
    CHECK(lists("$('h').parentNode.outerHTML = '<li id=i></li><b id=j class=x></b>'", "cafb,ca#text#textfb,cafib,cafibg,cafj,cafijb"));
    CHECK(lists("$('f').textContent = 'q'", "cafb,ca#text#textfb,cafb,cafbg,caf,cafb"));
    CHECK(lists("$('b').classList.add('x'); $('c').className = 'xx'; $('g').setAttribute('class', 'x')", "cafb,ca#text#textfb,cafb,cafbg,afbg,cafb"));
    CHECK(lists("u.replaceChildren(li('k'), li('l', 'x'))", "kl,kl,kl,klg,lg,kl"));
    CHECK(lists("u.innerHTML = ''", ",,,g,g,"));
    // Named access follows ids, names and the tree
    p.eval("u.innerHTML = '<li id=n1></li><li id=n2 name=m></li><li name=m></li>'");
    CHECK(p.expect("[ch.n1 === ch[0], ch.m === ch[1], ch.length].join()", "true,true,3"));
    CHECK(p.expect("var t2 = ch[1]; ch[0].id = 'n3'; t2.remove(); [ch.n1, ch.n3 === ch[0], ch.n2, ch.m === ch[1], ch.length].join()", ",true,,true,2"));
    CHECK(p.expect("u.prepend(t2); [ch.m === t2, ch.n2 === t2].join()", "true,true"));
    // getElementsByName is live, querySelectorAll is not
    CHECK(p.expect("var nm = document.getElementsByName('m'), q = document.querySelectorAll('[name=m]'); const r = [nm.length, q.length]; ch[1].setAttribute('name', 'm'); t2.removeAttribute('name');"
                   "ch[2].setAttribute('name', 'm'); r.concat(nm.length, q.length, nm[0] === ch[1]).join()", "2,2,2,2,true"));
    // Removed trees and a loop which empties the element
    CHECK(p.expect("var d = document.createElement('div'), dc = d.children; d.append(li(), li()); const n0 = dc.length; while (dc.length) d.removeChild(dc[0]); [n0, dc.length, d.childNodes.length].join()", "2,0,0"));
    // An index loop sees the nodes it inserts and removes itself
    CHECK(p.expect("u.innerHTML = '<li id=p></li><li id=r></li><li id=s></li><li id=t></li><li id=q></li>'; var seen = '';"
                   "for (let i = 0; i < u.children.length; i++) { const e = u.children[i]; seen += e.id;"
                   "  if (e.id == 'p') u.insertBefore(li('n'), e.nextSibling); if (e.id == 'r') { e.remove(); i--; } if (e.id == 's') e.nextElementSibling.remove(); }"
                   "[seen, ids(ch), ch === u.children].join()", "pnrsq,pnsq,true"));
    p.eval("u.innerHTML = '<li></li><li></li><li></li>'");
    // A list a script has changed itself is repaired with the next access
    CHECK(p.expect("ch.length = 0; u.children.length + ',' + (u.children === ch)", "3,true"));
    // Nodes the browser inserts itself, like the content of an <include-fragment>
    p.eval("u.innerHTML = '<li id=v1></li>'; var hn = ch.length + ':' + all.length");
    brwsr::Node* ul = p.doc->get_elements_by_tag("ul").front();
    ul->children.front()->set_attr("id", "v2");
    ul->append_child(p.doc->create_element("li"));
    p.js.tree_changed_by_host();
    CHECK(p.expect("[hn, ch.length + ':' + all.length, ch === u.children, ch.v1, ch.v2 === ch[0], tag[1] === u.lastChild].join()", "1:2,2:3,true,,true,true"));
    // Random changes give the same lists as a new search
    CHECK(p.expect("let seed = 7, bad = 0; const rnd = n => (seed = (seed * 1103515245 + 12345) % 2147483648) % n, box = document.createElement('div'); document.body.append(box);"
                   "const L = [box.getElementsByTagName('i'), box.getElementsByClassName('k'), box.getElementsByTagName('*'), document.getElementsByTagName('i')];"
                   "const Q = () => [box.querySelectorAll('i'), box.querySelectorAll('.k'), box.querySelectorAll('*'), document.querySelectorAll('i')];"
                   "for (let i = 0; i < 1500; i++) { const e = [box, ...box.querySelectorAll('*')], a = e[rnd(e.length)], b = e[rnd(e.length)], c = document.createElement('ib'[rnd(2)]);"
                   "  if (rnd(3) == 0) c.className = 'k'; const op = rnd(e.length > 60 ? 9 : 7);"
                   "  try { if (op < 3) a.insertBefore(c, a.childNodes[rnd(a.childNodes.length + 1)] || null); else if (op == 3) a.append(c, 't', document.createElement('i'));"
                   "    else if (op == 4 && b !== box) a.appendChild(b); else if (op == 5) a.classList.toggle('k'); else if (op == 6 && a !== box) a.replaceWith(c);"
                   "    else if (op > 6 && a !== box) a.remove(); } catch (x) { if (x.name != 'HierarchyRequestError') throw x; }"
                   "  const w = Q(); L.forEach((l, k) => { if (l.length != w[k].length || [...l].some((x, m) => x !== w[k][m])) bad++; });"
                   "  if (a.children.length != [...a.childNodes].filter(x => x.nodeType == 1).length || a.childNodes[0] !== (a.firstChild || undefined)) bad++; } bad", "0"));
}

void test_namespace_lists() {
    Page p("<html><body><div id=u><a id=b></a></div></body></html>");
    p.eval("var u = document.getElementById('u'), x = document.createElementNS('urn:q', 'q:a'); x.id = 'a'; u.prepend(x); var H = 'http://www.w3.org/1999/xhtml', q = u.getElementsByTagNameNS('urn:q', 'a'), h = u.getElementsByTagNameNS(H, 'a'),"
           "any = document.getElementsByTagNameNS('*', 'a'), ids = () => [q, h, any].map(l => [...l].map(e => e.id).join('')).join()");
    CHECK(p.expect("[q === u.getElementsByTagNameNS('urn:q', 'a'), q !== h, q instanceof HTMLCollection, ids()].join()", "true,true,true,a,b,ab"));
    CHECK(p.expect("var c = document.createElement('a'); c.id = 'c'; u.prepend(c); ids()", "a,cb,cab"));
    // An element leaves and joins the lists of its namespace
    CHECK(p.expect("var a = document.getElementById('a'); a.remove(); ids()", ",cb,cb"));
    CHECK(p.expect("u.append(a); ids()", "a,cb,cba"));
    CHECK(p.expect("u.innerHTML = ''; [ids(), q.length + h.length + any.length].join()", ",,,0"));
}

// The content of an <include-fragment> is not a page: nothing of it moves into a <head>
void test_include_fragment() {
    LoopbackServer server("<style>#a{height:13px}</style><p id=a>x</p>");
    CHECK(server.ok());
    brwsr::Browser b(800, 600, true);
    CHECK(b.load_html("<body><include-fragment id=f src='/part'></include-fragment></body>", brwsr::Url::parse(server.url("/page"))));
    b.update();
    std::string got, err;
    CHECK(b.js_engine().eval("document.getElementById('f').innerHTML + document.getElementById('a').offsetHeight", &got, &err));
    CHECK(got == "<style>#a{height:13px}</style><p id=\"a\">x</p>13");
}

void test_import_maps_after_changes() {
    Page p("<html><head><script type='importmap'>{\"imports\":{\"a\":\"/a1.js\"}}</script></head><body></body></html>");
    std::vector<std::string> urls;
    p.js.set_module_fetcher([&](std::string_view url, brwsr::JsModuleText& out) {
        std::string& code = out.code;
        urls.emplace_back(url);
        code = "export default 1;";
        return true;
    });
    auto import = [&](const char* spec) {
        p.eval((std::string("import('") + spec + "').catch(() => 0); 0").c_str());
        for (int i = 0; i < 3; ++i) p.js.tick_timers(20.0);
        return urls.empty() ? std::string() : urls.back();
    };
    CHECK(import("a") == "https://example.com/a1.js");
    p.eval("var m = document.createElement('script'); m.type = 'importmap'; m.textContent = '{\"imports\":{\"b\":\"/b1.js\"}}'; document.head.appendChild(m)");
    CHECK(import("b") == "https://example.com/b1.js");
    p.eval("document.body.innerHTML = '<div><script type=importmap>{\"imports\":{\"c\":\"/c1.js\"}}</' + 'script></div>'");
    CHECK(import("c") == "https://example.com/c1.js");
    // Two escapes that are one character, and half of one before another escape
    p.eval(R"(m = document.createElement('script'); m.type = 'importmap'; m.textContent = '{"imports":{"\\uD83D\\uDE00":"/d1.js","\\uD83D\\u0041":"/e1.js"}}'; document.head.appendChild(m))");
    CHECK(import("😀") == "https://example.com/d1.js" && import("\\uD83DA") == "https://example.com/e1.js");
}

// Inserting and removing a leaf costs the same at any depth
void test_deep_insertion_cost() {
    Page p("<html><body></body></html>");
    p.eval("var deep = document.body, flat = document.body; for (let i = 0; i < 4000; i++) deep = deep.appendChild(document.createElement('div'));"
           "var leaf = document.createElement('i'), run = (at) => { for (let i = 0; i < 3000; i++) { at.appendChild(leaf); at.removeChild(leaf); at.insertBefore(leaf, null); leaf.remove(); } }; run(flat); run(deep);");
    auto cpu = [&](const char* code) {
        std::clock_t best = 0;
        for (int i = 0; i < 5; ++i) {
            const std::clock_t t = std::clock();
            p.eval(code);
            const std::clock_t d = std::clock() - t;
            if (i == 0 || d < best) best = d;
        }
        return static_cast<double>(best);
    };
    const double at_top = cpu("run(flat)"), at_depth = cpu("run(deep)");
    if (at_depth > 5 * at_top) std::fprintf(stderr, "  top: %.0f us, 4000 levels down: %.0f us\n", at_top, at_depth);
    CHECK(at_depth <= 5 * at_top);
}

void test_template_markup() {
    const char* inner = "<template id=\"a\"><p>1 &lt;</p><template id=\"b\"><style>i > b {}</style></template></template>";
    Page p("<html><body><div id=d></div><div id=h></div></body></html>");
    p.eval(("var d = document.getElementById('d'), m = '" + std::string(inner) + "'; d.innerHTML = m; var a = d.firstChild,"
            "sr = document.getElementById('h').attachShadow({ mode: 'open' }), S = n => new XMLSerializer().serializeToString(n); sr.innerHTML = m").c_str());
    CHECK(p.expect("d.innerHTML", inner));
    CHECK(p.expect("[a.childNodes.length, a.content.childNodes.length, a.outerHTML === m, d.outerHTML === '<div id=\"d\">' + m + '</div>', sr.innerHTML === m].join()", "0,2,true,true,true"));
    CHECK(p.expect("const x = ' xmlns=\"http://www.w3.org/1999/xhtml\"', g = (t) => t.replace('i > b', 'i &gt; b'); [S(a) === g(m).replace('<template', '<template' + x), S(a.content) === g(a.innerHTML).replace('<p', '<p' + x).replace('<template', '<template' + x), a.cloneNode(true).outerHTML === m].join()", "true,true,true"));
    CHECK(p.expect("a.content.lastChild.innerHTML", "<style>i > b {}</style>"));
    // Children of the element itself are not its contents
    CHECK(p.expect("a.appendChild(document.createElement('u')); [a.childNodes.length, a.outerHTML === m].join()", "1,true"));
}

// What a callback throws is reported: neither the other callbacks nor the caller notice it
void test_callback_errors() {
    Page p("<html><body><p id=a></p></body></html>", false);
    p.eval("var log = [], a = document.getElementById('a'), c = new AbortController(); window.addEventListener('error', e => { log.push(e.error); e.preventDefault(); });"
           "c.signal.addEventListener('abort', () => { throw 'abort'; }); c.signal.addEventListener('abort', () => log.push('second')); c.abort(); log.push('caller');"
           "new MutationObserver(() => { throw 'observer'; }).observe(a, { attributes: true }); new MutationObserver(() => log.push('other')).observe(a, { attributes: true }); a.id = 'b'");
    p.js.tick_timers(0.0);
    CHECK(p.expect("log.join()", "abort,second,caller,observer,other"));
    CHECK(p.expect("log = []; for (const T of [MutationObserver, ResizeObserver, IntersectionObserver]) try { new T(1); } catch (e) { log.push(e.name); } log.join()", "TypeError,TypeError,TypeError"));
}

// A page that breaks the reporting of errors neither ends the process nor stops later reports
void test_hostile_error_reports() {
    Page p("<html><body></body></html>", false);
    auto throws = [&] { p.eval("setTimeout(() => { throw 'late'; }, 0); Promise.reject('job')"); p.js.tick_timers(0.0); };
    p.eval("var log = [], real = [window.ErrorEvent, window.PromiseRejectionEvent];"
           "const bad = () => Object.defineProperty(() => {}, 'prototype', { get() { log.push('getter'); throw 1; } });"
           "window.ErrorEvent = bad(); window.PromiseRejectionEvent = bad()");
    throws();
    CHECK(p.expect("log.sort().join()", "")); // the browser makes its events from its own classes
    p.eval("log = []; [window.ErrorEvent, window.PromiseRejectionEvent] = real;"
           "Object.defineProperty(window, 'onerror', { configurable: true, get() { log.push('onerror'); throw 1; } })");
    throws();
    CHECK(p.expect("log.join()", "")); // what replaced the property is no handler
    p.eval("log = []; delete window.onerror; window.addEventListener('error', e => { log.push(e.error); e.preventDefault(); });"
           "window.addEventListener('unhandledrejection', e => { log.push(e.reason); e.preventDefault(); })");
    throws();
    CHECK(p.expect("log.sort().join()", "job,late"));

    // Nor does one that replaces what the browser keeps around each script
    brwsr::Browser b(800, 600, true);
    CHECK(b.load_html("<body><script>var n = 0; Object.defineProperty(document, 'currentScript', { get() { ++n; throw 1; }, set() { ++n; throw 1; } })</script><script>var after = 1</script></body>",
                      brwsr::Url::parse("http://127.0.0.1:1/")));
    std::string got;
    CHECK(b.js_engine().eval("n + after", &got) && got == "1");
}

// Every callback runs as the document whose script registered it, whoever causes the event
void test_callback_contexts() {
    // Page, frame of its origin and sandboxed frame run the same script and fire the events of all three
    const std::string setup = R"JS((() => {
const ask = k => { const x = new XMLHttpRequest(); x.open('GET', 'http://127.0.0.1:1/NAME-' + k, false); x.send(); };
const d = document.getElementById('d'), t = new EventTarget(), c = new MessageChannel(), a = new AbortController(), late = new AbortController();
new MutationObserver(() => { ask('mutation'); throw 1; }).observe(d, { attributes: true });
new ResizeObserver(() => { ask('resize'); throw 1; }).observe(d);
new IntersectionObserver(() => { ask('intersection'); throw 1; }).observe(d);
const forged = new ResizeObserver(() => {}); forged._cb = forged['#cb'] = () => ask('forged'); forged.observe(d);
c.port1.onmessage = () => { ask('port'); throw 1; };
new BroadcastChannel('NAME').onmessage = () => ask('channel');
const out = new BroadcastChannel('NAME');
t.addEventListener('go', () => { ask('target'); throw 1; });
t.addEventListener('go', { handleEvent() { ask('object'); } });
const gone = () => ask('removed');
t.addEventListener('go', gone); t.removeEventListener('go', gone);
t.addEventListener('go', gone, { signal: late.signal }); late.abort();
a.signal.addEventListener('abort', () => { ask('abort'); throw 1; });
a.signal.addEventListener('abort', gone); a.signal.removeEventListener('abort', gone);
d.addEventListener('ping', () => { ask('node'); throw 1; });
d.addEventListener('ping', () => ask('node2'));
window.addEventListener('ping', () => { ask('window'); throw 1; });
if ('NAME' === 'p') window.addEventListener('error', () => ask('onerror'));
const w = window;
(Array.fire = Array.fire || []).push(() => {
  d.style.cssText = 'width:60px;height:20px;margin-top:5000px'; d.setAttribute('x', Math.random()); d.dispatchEvent(new Event('ping')); w.dispatchEvent(new Event('ping'));
  t.dispatchEvent(new Event('go')); c.port2.postMessage(1); out.postMessage(1); try { a.abort(); } catch (_) {}
});
Array.all = Array.all || {}; Array.all.NAME = () => { for (const f of Array.fire) { f(); ask('after'); } };
})();)JS";
    auto named = [](std::string t, const std::string& name) {
        for (size_t p; (p = t.find("NAME")) != std::string::npos;) t.replace(p, 4, name);
        return t;
    };
    const std::string box = "<div id=d style='width:50px;height:20px'></div>";
    const std::string ask = "const ask = k => { const x = new XMLHttpRequest(); x.open('GET', 'http://127.0.0.1:1/NAME-' + k, false); x.send(); };";
    brwsr::Browser b(800, 600, true);
    CHECK(b.load_html("<body>" + box + "<iframe id=s srcdoc=\"" + box + "\"></iframe><iframe id=x sandbox='allow-scripts' srcdoc=\"" + box + "\"></iframe></body>",
                      brwsr::Url::parse("http://127.0.0.1:1/")));
    if (!b.js_engine().available()) return;
    std::map<std::string, std::set<uint32_t>> seen;
    b.js_engine().set_http_fetcher([&](const brwsr::JsHttpRequest& req, brwsr::JsHttpResponse& res) {
        seen[req.url.substr(req.url.rfind('/') + 1)].insert(req.client_document);
        res.status = 200;
        return true;
    });
    const auto run = [&](const std::string& name, const std::string& code) {
        if (name == "p") return b.js_engine().eval(code);
        brwsr::Node* frame = const_cast<brwsr::Document*>(b.document())->get_element_by_id(name);
        return frame && b.js_engine().eval_in_iframe(frame, code, "http://127.0.0.1:1/");
    };
    const auto settle = [&] {
        for (int i = 0; i < 5; ++i) {
            b.js_engine().tick_timers(20.0);
            b.update();
        }
    };
    for (const char* name : {"p", "s", "x"}) CHECK(run(name, named(setup, name)));
    CHECK(run("p", named("{" + ask + "const f = document.getElementById('s'); f.contentDocument.getElementById('d').addEventListener('ping', () => ask('onframe'));"
                         "f.contentWindow.addEventListener('ping', () => ask('onframewindow')); }", "p")));
    CHECK(run("s", named("{" + ask + "parent.document.getElementById('d').addEventListener('ping', () => ask('onpage')); }", "s")));
    settle();
    seen.clear(); // the first entries of the observers were due to observe(), the next ones are due to the tick
    for (const char* name : {"p", "s", "x"}) CHECK(run(name, "Array.all." + std::string(name) + "()"));
    settle();
    std::map<std::string, uint32_t> id;
    for (const char* name : {"p", "s", "x"}) {
        const auto& after = seen[std::string(name) + "-after"];
        CHECK(after.size() == 1);
        id[name] = after.empty() ? ~0u : *after.begin();
    }
    CHECK(id["p"] == 0 && id["s"] != 0 && id["x"] != 0 && id["s"] != id["x"]);
    std::vector<std::string> want = {"p-onframe", "p-onframewindow", "s-onpage", "p-onerror"};
    for (const char* name : {"p", "s", "x"})
        for (const char* k : {"mutation", "resize", "intersection", "port", "channel", "target", "object", "abort", "node", "node2", "window"})
            want.push_back(std::string(name) + "-" + k);
    for (const auto& k : want) {
        const bool ok = seen[k] == std::set<uint32_t>{id[k.substr(0, 1)]};
        CHECK(ok);
        if (!ok) {
            std::fprintf(stderr, "  %s:", k.c_str());
            for (uint32_t v : seen[k]) std::fprintf(stderr, " %u", v);
            std::fprintf(stderr, " (p 0, s %u, x %u)\n", id["s"], id["x"]);
        }
    }
    for (const char* name : {"p", "s", "x"}) CHECK(!seen.count(std::string(name) + "-removed") && !seen.count(std::string(name) + "-forged"));
}

// Accepts `count` WebSocket connections; each gets one message and a close frame
struct SocketServer {
    int fd = brwsr::sockets::socket(AF_INET, SOCK_STREAM, 0);
    uint16_t port = 0;
    std::vector<std::string> got; // the messages with a letter for their kind before them, once the server is gone
    std::mutex lock;
    std::thread thread;

    explicit SocketServer(int count) {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof a;
        if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) || ::listen(fd, 4) || ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len)) return;
        port = ntohs(a.sin_port);
        thread = std::thread([this, count] {
            std::vector<std::jthread> open;
            for (int i = 0; i < count; ++i) {
                auto p = brwsr::sockets::poll_fd(fd, POLLIN);
                if (brwsr::sockets::poll(&p, 1, 10000) <= 0) return;
                const int c = brwsr::sockets::accept(fd);
                if (c < 0) return;
                open.emplace_back([this, c] {
                    serve(c);
                    brwsr::sockets::close(c);
                });
            }
        });
    }
    ~SocketServer() {
        stop();
        brwsr::sockets::close(fd);
    }
    void stop() {
#ifdef _WIN32
        ::shutdown(fd, SD_BOTH);
#else
        ::shutdown(fd, SHUT_RDWR);
#endif
        if (thread.joinable()) thread.join();
    }
    void serve(int c) {
        std::string req;
        const auto more = [&] {
            char buf[2048];
            auto p = brwsr::sockets::poll_fd(c, POLLIN);
            const ssize_t n = brwsr::sockets::poll(&p, 1, 10000) > 0 ? brwsr::sockets::recv(c, buf, sizeof buf, 0) : 0;
            if (n > 0) req.append(buf, static_cast<size_t>(n));
            return n > 0;
        };
        while (req.find("\r\n\r\n") == std::string::npos) if (!more()) return;
        const std::string name = "Sec-WebSocket-Key: ";
        const size_t k = req.find(name);
        if (k == std::string::npos) return;
        const std::string key = req.substr(k + name.size(), req.find("\r\n", k) - k - name.size());
        std::string out = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " +
                          brwsr::ws_compute_accept_key(key) + "\r\n\r\n";
        const uint8_t text[] = {'h', 'i'}, normal[] = {0x03, 0xE8};
        for (const auto& f : {brwsr::ws_encode_frame(brwsr::WsOpcode::Text, text, 2, false, 0), brwsr::ws_encode_frame(brwsr::WsOpcode::Close, normal, 2, false, 0)})
            out.append(f.begin(), f.end());
        if (brwsr::sockets::send(c, out.data(), out.size(), MSG_NOSIGNAL) != static_cast<ssize_t>(out.size())) return;
        while (more()) {}
        brwsr::WsFrameParser frames;
        frames.feed(reinterpret_cast<const uint8_t*>(req.data()) + req.find("\r\n\r\n") + 4, req.size() - req.find("\r\n\r\n") - 4);
        const std::lock_guard hold(lock);
        for (brwsr::WsFrame f; frames.next_frame(f);)
            if (f.opcode != brwsr::WsOpcode::Close) got.push_back((f.opcode == brwsr::WsOpcode::Binary ? "b" : "t") + std::string(f.payload.begin(), f.payload.end()));
    }
};

// The tick delivers what a socket receives, as the document that opened the socket
void test_websocket_context() {
    SocketServer server(2);
    CHECK(server.port != 0);
    brwsr::Browser b(800, 600, true);
    CHECK(b.load_html("<body><iframe id=s srcdoc='<p>frame</p>'></iframe></body>", brwsr::Url::parse("http://127.0.0.1:1/")));
    if (!b.js_engine().available() || !server.port) return;
    std::map<std::string, std::set<uint32_t>> seen;
    b.js_engine().set_http_fetcher([&](const brwsr::JsHttpRequest& req, brwsr::JsHttpResponse& res) {
        seen[req.url.substr(req.url.rfind('/') + 1)].insert(req.client_document);
        res.status = 200;
        return true;
    });
    const auto code = [&](const std::string& name) {
        return "{ const ask = k => { const x = new XMLHttpRequest(); x.open('GET', 'http://127.0.0.1:1/" + name + "-' + k, false); x.send(); };"
               "const ws = new WebSocket('ws://127.0.0.1:" + std::to_string(server.port) + "/'); ask('now');"
               "ws.addEventListener('message', () => ask('listener')); ws.onmessage = e => ask('message-' + e.data); ws.onclose = () => ask('close'); }";
    };
    brwsr::Node* frame = const_cast<brwsr::Document*>(b.document())->get_element_by_id("s");
    CHECK(b.js_engine().eval(code("p")) && frame && b.js_engine().eval_in_iframe(frame, code("s"), "http://127.0.0.1:1/"));
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!(seen.count("p-close") && seen.count("s-close")) && std::chrono::steady_clock::now() < end) {
        b.js_engine().tick_timers(1.0);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(seen["p-now"] == std::set<uint32_t>{0} && seen["s-now"].size() == 1 && seen["s-now"] != seen["p-now"]);
    for (const std::string name : {"p", "s"})
        for (const char* k : {"-listener", "-message-hi", "-close"}) CHECK(seen[name + k] == seen[name + "-now"]);
}

void test_websocket_data() {
    SocketServer server(1);
    brwsr::Browser b(800, 600, true);
    CHECK(server.port && b.load_html("<body></body>", brwsr::Url::parse("http://127.0.0.1:1/")));
    if (!b.js_engine().available() || !server.port) return;
    bool closed = false;
    b.js_engine().set_http_fetcher([&](const brwsr::JsHttpRequest&, brwsr::JsHttpResponse& res) {
        closed = true;
        res.status = 200;
        return true;
    });
    CHECK(b.js_engine().eval("{ const ws = new WebSocket('ws://127.0.0.1:" + std::to_string(server.port) + "/'), u = Uint8Array.of(48, 49, 50, 51);"
                             "ws.onopen = () => { for (const v of [u.buffer, u, u.subarray(1, 3), new DataView(u.buffer, 2), new Blob(['bl', u]), 'text', 5, [1, 2]]) ws.send(v); };"
                             "ws.onclose = () => { const x = new XMLHttpRequest(); x.open('GET', 'http://127.0.0.1:1/', false); x.send(); }; }"));
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!closed && std::chrono::steady_clock::now() < end) {
        b.js_engine().tick_timers(1.0);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    server.stop();
    CHECK(closed && server.got == (std::vector<std::string>{"b0123", "b0123", "b12", "b23", "bbl0123", "ttext", "t5", "t1,2"}));
}

// A transport under control of the test
struct FakeTransport {
    std::map<uint64_t, brwsr::JsHttpRequest> pending;
    std::map<uint64_t, uint64_t> runtime_of;
    std::vector<brwsr::JsHttpRequest> all;
    std::vector<std::pair<uint64_t, bool>> cancelled;
    std::vector<brwsr::JsHttpCompletion> done;
    uint64_t last = 0;
    bool refuse = false;

    brwsr::JsHttpTransport transport() {
        brwsr::JsHttpTransport t;
        t.start = [this](uint64_t runtime, const brwsr::JsHttpRequest& req) -> uint64_t {
            if (refuse) return 0;
            all.push_back(req);
            pending[++last] = req;
            runtime_of[last] = runtime;
            return last;
        };
        t.cancel = [this](uint64_t h, bool let_finish) { pending.erase(h); cancelled.push_back({h, let_finish}); };
        t.poll = [this](uint64_t runtime, std::vector<brwsr::JsHttpCompletion>& out, int) {
            const auto mine = std::stable_partition(done.begin(), done.end(), [&](const auto& c) { return runtime_of[c.handle] != runtime; });
            out.assign(std::make_move_iterator(mine), std::make_move_iterator(done.end()));
            done.erase(mine, done.end());
            return true;
        };
        return t;
    }
    void finish(uint64_t h, const std::string& body, bool ok = true) {
        brwsr::JsHttpCompletion c;
        c.handle = h;
        c.ok = ok;
        c.response.body = body;
        c.response.final_url = pending[h].url;
        pending.erase(h);
        done.push_back(std::move(c));
    }
};

void test_async_fetch() {
    FakeTransport net;
    Page p("<html><body></body></html>", false);
    p.js.set_http_transport(net.transport());
    auto tick = [&] { p.js.tick_timers(0.0); };

    // Requests run side by side and settle in the order of their answers
    p.eval("var log = []; ['a', 'b', 'c'].forEach(n => fetch('/' + n).then(r => r.text()).then(t => log.push(n + t), e => log.push(n + e.name)))");
    CHECK(net.pending.size() == 3 && p.expect("log.join()", ""));
    net.finish(3, "3");
    tick();
    net.finish(1, "1");
    net.finish(2, "", false);
    tick();
    CHECK(p.expect("log.join()", "c3,a1,bTypeError"));
    net.refuse = true;
    p.eval("log = []; fetch('/no').catch(e => log.push(e.name))");
    tick();
    CHECK(p.expect("log.join()", "TypeError"));
    net.refuse = false;

    // No limit for the life of a page
    p.eval("var n = 0; for (let i = 0; i < 3000; i++) fetch('/many' + i).then(() => n++)");
    CHECK(net.pending.size() == 3000);
    for (uint64_t h = net.last - 2999; h <= net.last; ++h) net.finish(h, "x");
    tick();
    CHECK(p.expect("n", "3000"));

    // AbortSignal ends the request with the reason; afterwards it has no effect
    p.eval("log = []; var c = new AbortController(), d = new AbortController(); fetch('/x', { signal: c.signal }).catch(e => log.push(e.name));"
           "fetch('/y', { signal: d.signal }).then(() => log.push('ok')); c.abort()");
    CHECK(net.cancelled.size() == 1 && net.cancelled[0].first == net.last - 1 && !net.cancelled[0].second && net.pending.size() == 1);
    net.finish(net.last, "");
    tick();
    p.eval("d.abort(); fetch('/z', { signal: c.signal }).catch(e => log.push('early ' + e.name))");
    CHECK(net.cancelled.size() == 1 && net.pending.empty() && p.expect("log.join()", "AbortError,ok,early AbortError"));
}

void test_request_bodies() {
    FakeTransport net;
    Page p("<html><body></body></html>", false);
    p.js.set_http_transport(net.transport());
    auto post = [&](const char* body) {
        p.eval((std::string("fetch('/p', { method: 'POST', body: ") + body + " })").c_str());
        return net.all.back();
    };
    auto type = [](const brwsr::JsHttpRequest& r) {
        for (const auto& kv : r.headers)
            if (kv.first == "Content-Type" || kv.first == "content-type") return kv.second;
        return std::string();
    };
    const std::string bytes("\0\xc8\xff\x80", 4);
    CHECK(post("new Uint8Array([0, 200, 255, 128])").body == bytes);
    CHECK(post("new Uint8Array([9, 0, 200, 255, 128, 9]).subarray(1, 5)").body == bytes);
    CHECK(post("new Uint8Array([0, 200, 255, 128]).buffer").body == bytes);
    const auto blob = post("new Blob([new Uint8Array([0, 200, 255, 128])], { type: 'image/x' })");
    CHECK(blob.body == bytes && type(blob) == "image/x");
    const auto text = post("'\\u00e4'");
    CHECK(text.body == "\xc3\xa4" && type(text) == "text/plain;charset=UTF-8");
    p.eval("var f = new FormData(); f.append('k', 'v'); f.append('b', new Blob([new Uint8Array([0, 200, 255, 128])]), 'n.bin')");
    const auto f1 = post("f"), f2 = post("f");
    const std::string b1 = type(f1).substr(type(f1).find('=') + 1);
    CHECK(type(f1) != type(f2) && b1.size() > 32 && f1.body.find(b1) == 2);
    CHECK(f1.body.find("\r\n\r\n" + bytes + "\r\n--" + b1 + "--\r\n") != std::string::npos);
}

// Web IDL 3.2.26: which functions take a resizable and a shared buffer; the errors are those of Chromium
void test_given_buffers() {
    FakeTransport net;
    Page p("<canvas id=c></canvas>");
    p.js.set_http_transport(net.transport());
    p.eval("var mk = { plain: () => new ArrayBuffer(64), resizable: () => new ArrayBuffer(64, { maxByteLength: 128 }), shared: () => new SharedArrayBuffer(64) }, all = [];"
           "var u8 = v => new Uint8Array(v, 0, 16), f32 = v => new Float32Array(v, 0, 16), ac = new OfflineAudioContext(1, 128, 44100), ab = ac.createBuffer(1, 16, 44100), an = ac.createAnalyser();"
           "var sub = crypto.subtle, xhr = () => { const x = new XMLHttpRequest(); x.open('POST', '/x'); return x; }, post = v => new Request('/x', { method: 'POST', body: v });"
           "var ask = (name, fn) => { const out = [name]; all.push(out); ['plain', 'resizable', 'shared'].forEach((k, i) => {"
           "  const keep = e => { out[i + 1] = e instanceof TypeError ? e.message.replace(/^Failed to .*?': /, '') : e && e.name ? e.name : 'ok'; };"
           "  try { const r = fn(mk[k]()); r instanceof Promise ? r.then(() => keep(), keep) : keep(); } catch (e) { keep(e); } }); };"
           "var said = name => { const o = all.find(o => o[0] === name); return o ? o.slice(1).join(' | ') : 'nothing'; };");
    const std::string buffer = "The provided ArrayBuffer value must not be resizable.", other = "Failed to convert value to 'ArrayBuffer'.";
    const auto view = [](const std::string& type) { return "ok | The provided " + type + " value must not be resizable. | The provided " + type + " value must not be shared."; };
    const std::string any = view("ArrayBufferView"), f32 = view("Float32Array"), u8 = view("Uint8Array");
    const std::vector<std::array<std::string, 3>> cases = {
        {"decode", "v => new TextDecoder().decode(v)", "ok | ok | ok"},
        {"decode view", "v => new TextDecoder().decode(u8(v))", "ok | ok | ok"},
        {"random", "v => crypto.getRandomValues(u8(v))", any},
        {"blob", "v => new Blob([v])", "ok | " + buffer + " | " + other},
        {"blob view", "v => new Blob([u8(v)])", any},
        {"file", "v => new File([u8(v)], 'x')", any},
        {"response", "v => new Response(v)", "ok | " + buffer + " | ok"},
        {"response view", "v => new Response(u8(v))", any},
        {"request", "post", "ok | " + buffer + " | ok"},
        {"request view", "v => post(u8(v))", any},
        {"fetch", "v => (fetch('/x', { method: 'POST', body: u8(v) }).catch(e => { all.fetched = e; }), 0)", "ok | ok | ok"},
        {"xhr", "v => xhr().send(v)", "ok | " + buffer + " | ok"},
        {"xhr view", "v => xhr().send(u8(v))", any},
        {"beacon", "v => navigator.sendBeacon('/x', u8(v))", any},
        {"image", "v => new ImageData(new Uint8ClampedArray(v, 0, 16), 2, 2)", view("Uint8ClampedArray")},
        {"digest", "v => sub.digest('SHA-256', v)", "ok | " + buffer + " | " + other},
        {"digest view", "v => sub.digest('SHA-256', u8(v))", any},
        {"key", "v => sub.importKey('raw', u8(v), 'AES-CBC', true, ['encrypt'])", any},
        {"font", "v => void new FontFace('x', v)", "ok | " + buffer + " | " + other},
        {"font view", "v => void new FontFace('x', u8(v))", any},
        {"to channel", "v => ab.copyToChannel(f32(v), 0)", f32},
        {"from channel", "v => ab.copyFromChannel(f32(v), 0)", f32},
        {"analyser", "v => an.getFloatFrequencyData(f32(v))", f32},
        {"analyser bytes", "v => an.getByteTimeDomainData(u8(v))", u8},
        {"filter", "v => ac.createBiquadFilter().getFrequencyResponse(f32(v), f32(v), f32(v))", f32},
        {"audio", "v => ac.decodeAudioData(v)", "EncodingError | " + buffer + " | " + other},
        {"enqueue", "v => void new ReadableStream({ type: 'bytes', start(c) { c.enqueue(u8(v)); } })", any},
        {"read", "v => { const r = new ReadableStream({ type: 'bytes', pull(c) { c.byobRequest.respond(1); } }).getReader({ mode: 'byob' }); return r.read(u8(v)); }", any},
        {"compress", "v => { const s = new CompressionStream('gzip'), d = new Response(s.readable).arrayBuffer().catch(() => {}); return s.writable.getWriter().write(v); }", "ok | " + buffer + " | " + other},
        {"decoder stream", "v => { const s = new TextDecoderStream(), d = new Response(s.readable.pipeThrough(new TextEncoderStream())).text().catch(() => {}); return s.writable.getWriter().write(v); }", "ok | " + buffer + " | ok"},
        {"validate", "v => void WebAssembly.validate(u8(v))", "ok | ok | ok"},
        {"message", "v => new MessageChannel().port1.postMessage(v)", "ok | ok | DataCloneError"},
    };
    for (const auto& c : cases) p.eval(("ask('" + c[0] + "', " + c[1] + ")").c_str());
    for (int i = 0; i < 20; ++i) p.js.tick_timers(0.01);
    for (const auto& c : cases) CHECK(p.expect(("said('" + c[0] + "')").c_str(), c[2].c_str()));
    CHECK(p.expect("all.fetched instanceof TypeError", "true"));
    // What is no buffer, and bytes by what a view is rather than by what it says
    p.eval("var t = f => { try { return String(f()); } catch (e) { return e.name; } };");
    CHECK(p.expect("[t(() => ab.copyToChannel([1], 0)), t(() => an.getByteTimeDomainData(new Float32Array(4))), t(() => new ImageData(new Uint8Array(16), 2)), t(() => new TextDecoder().decode('a')),"
                   "t(() => crypto.getRandomValues(new ArrayBuffer(4)))].join()", "TypeError,TypeError,TypeError,TypeError,TypeError"));
    CHECK(p.expect("{ const v = new Uint16Array([0x6261, 0x6463, 0x6665]).subarray(1); for (const k of ['buffer', 'byteOffset', 'byteLength']) Object.defineProperty(v, k, { value: 0 });"
                   "new TextDecoder().decode(v) + new Blob([v, new DataView(Uint8Array.of(1, 2, 3).buffer, 1)]).size; }", "cdef6"));
    p.eval("var gl = c.getContext('webgl2'); if (gl) { gl.bindBuffer(gl.ARRAY_BUFFER, gl.createBuffer()); gl.bindTexture(gl.TEXTURE_2D, gl.createTexture());"
           "ask('gl', v => gl.bufferData(gl.ARRAY_BUFFER, v, gl.STATIC_DRAW)); ask('gl sub', v => gl.bufferSubData(gl.ARRAY_BUFFER, 0, u8(v)));"
           "ask('gl image', v => gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, 2, 2, 0, gl.RGBA, gl.UNSIGNED_BYTE, u8(v))); ask('gl read', v => gl.readPixels(0, 0, 2, 2, gl.RGBA, gl.UNSIGNED_BYTE, u8(v))); }");
    CHECK(p.expect("!!gl", "true") && p.expect("said('gl')", ("ok | " + buffer + " | ok").c_str()));
    for (const char* k : {"gl sub", "gl image", "gl read"}) CHECK(p.expect(("said('" + std::string(k) + "')").c_str(), "ok | The provided ArrayBufferView value must not be resizable. | ok"));
}

// What compileStreaming() and instantiateStreaming() take, as in Chromium
void test_streamed_modules() {
    FakeTransport net;
    Page p("<body></body>", false);
    p.js.set_http_transport(net.transport());
    p.eval("var code = Uint8Array.of(0, 97, 115, 109, 1, 0, 0, 0), log = [], res = (type, body = code, init = {}) => new Response(body, { headers: type ? { 'Content-Type': type } : {}, ...init });"
           "var ask = (name, v) => WebAssembly.compileStreaming(v).then(m => log.push(name + (m instanceof WebAssembly.Module ? ' ok' : ' ?')), e => log.push(name + ' ' + e.name + (/must be a Response|not ok|MIME|already read/.exec(e.message) || '')));"
           "var odd = res('application/wasm'); odd.arrayBuffer = () => { log.push('called'); return code.buffer; }; var used = res('application/wasm'); used.text(); var locked = res('application/wasm'); locked.body.getReader(); var wrong = res('text/html');");
    const std::vector<std::array<std::string, 3>> cases = {
        {"plain", "res('application/wasm')", "ok"}, {"case", "res(' Application/WASM\t')", "ok"}, {"promise", "Promise.resolve(res('application/wasm'))", "ok"},
        {"thenable", "({ then(f) { f(res('application/wasm')); } })", "ok"}, {"replaced", "odd", "ok"},
        {"parameter", "res('application/wasm;charset=x')", "TypeErrorMIME"}, {"semicolon", "res('application/wasm;')", "TypeErrorMIME"}, {"none", "res()", "TypeErrorMIME"}, {"html", "wrong", "TypeErrorMIME"},
        {"status", "res('application/wasm', code, { status: 404, headers: { 'Content-Type': 'application/wasm' } })", "TypeErrornot ok"}, {"error", "Response.error()", "TypeErrornot ok"},
        {"used", "used", "TypeErroralready read"}, {"locked", "locked", "TypeErroralready read"}, {"empty", "res('application/wasm', null)", "CompileError"}, {"short", "res('application/wasm', code.subarray(0, 5))", "CompileError"},
        {"bytes", "code", "TypeErrormust be a Response"}, {"buffer", "code.buffer", "TypeErrormust be a Response"}, {"like one", "({ arrayBuffer: () => code.buffer, ok: true, status: 200 })", "TypeErrormust be a Response"},
        {"null", "null", "TypeErrormust be a Response"}, {"undefined", "undefined", "TypeErrormust be a Response"}, {"rejected", "Promise.reject(new RangeError('x'))", "RangeError"},
    };
    for (const auto& c : cases) p.eval(("ask('" + c[0] + "', " + c[1] + ")").c_str());
    p.eval("WebAssembly.instantiateStreaming(res('application/wasm'), 5).catch(e => log.push('import ' + e.name));"
           "WebAssembly.instantiateStreaming(res('application/wasm')).then(r => log.push('instance ' + (r.instance instanceof WebAssembly.Instance && r.module instanceof WebAssembly.Module)));"
           "WebAssembly.instantiateStreaming(wrong).catch(() => log.push('kept ' + wrong.bodyUsed)); fetch('/m.wasm').then(r => ask('fetched', r));");
    CHECK(net.pending.size() == 1);
    net.finish(net.last, std::string("\0asm\1\0\0\0", 8));
    net.done.back().response.headers = {{"Content-Type", "application/wasm"}};
    for (int i = 0; i < 20; ++i) p.js.tick_timers(0.01);
    for (const auto& c : cases) CHECK(p.expect(("log.includes('" + c[0] + " " + c[2] + "') || log.find(l => l.startsWith('" + c[0] + " '))").c_str(), "true"));
    CHECK(p.expect("['import TypeError', 'instance true', 'kept false', 'fetched ok'].filter(l => !log.includes(l)).join() + log.includes('called') + log.length", "false25"));
}

void test_async_xhr() {
    FakeTransport net;
    Page p("<html><body></body></html>", false);
    p.js.set_http_transport(net.transport());
    auto tick = [&] { p.js.tick_timers(0.0); };
    p.eval("var log, x; const start = (url, ms) => { log = []; x = new XMLHttpRequest();"
           "for (const t of ['readystatechange', 'loadstart', 'load', 'error', 'abort', 'timeout', 'loadend']) x.addEventListener(t, () => log.push(t === 'readystatechange' ? x.readyState : t));"
           "x.open('GET', url); if (ms) x.timeout = ms; x.send(); }");
    p.eval("start('/a')");
    CHECK(net.pending.size() == 1 && p.expect("log.join()", "1,loadstart"));
    net.finish(net.last, "hi");
    tick();
    CHECK(p.expect("log.join() + x.responseText + x.status", "1,loadstart,2,3,4,load,loadendhi200"));

    p.eval("start('/b'); x.abort()");
    CHECK(net.cancelled.size() == 1 && p.expect("log.join() + x.readyState + x.status", "1,loadstart,4,abort,loadend00"));

    // open() again ends the first request without an event
    p.eval("start('/c'); x.open('GET', '/d'); x.send()");
    CHECK(net.cancelled.size() == 2 && net.pending.size() == 1);
    net.finish(net.last, "d");
    tick();
    CHECK(p.expect("log.join() + x.responseText", "1,loadstart,loadstart,2,3,4,load,loadendd"));

    p.eval("start('/slow', 20)");
    for (int i = 0; i < 2000 && !net.pending.empty(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        tick();
    }
    CHECK(net.cancelled.size() == 3 && p.expect("log.join() + x.status", "1,loadstart,4,timeout,loadend0"));
    CHECK(p.expect("var e1; try { new XMLHttpRequest().send(); } catch (e) { e1 = e.name; } e1", "InvalidStateError"));

    // Synchronous requests still block
    p.js.set_http_fetcher([](const brwsr::JsHttpRequest& req, brwsr::JsHttpResponse& res) { res.body = "sync " + req.url; return true; });
    CHECK(p.expect("x = new XMLHttpRequest(); x.open('GET', '/s', false); x.send(); x.responseText", "sync https://example.com/s"));
}

void test_fetch_context_and_teardown() {
    FakeTransport net;
    {
        brwsr::Browser b(800, 600, true);
        CHECK(b.load_html("<body><iframe id=f srcdoc='<p>x</p>'></iframe></body>", brwsr::Url::parse("http://127.0.0.1:1/")));
        brwsr::JsEngine& js = b.js_engine();
        js.set_virtual_time(false);
        js.set_http_transport(net.transport());
        brwsr::Node* frame = const_cast<brwsr::Document*>(b.document())->get_element_by_id("f");
        CHECK(frame && js.eval_in_iframe(frame, "fetch('/f1').then(() => { fetch('/f2'); throw 1; }); var x = new XMLHttpRequest(); x.open('GET', '/f3');"
                                                  "x.onload = () => { fetch('/f4'); null.x; }; x.send();", "http://127.0.0.1:1/"));
        CHECK(net.all.size() == 2 && net.all[0].client_document != 0 && net.all[1].client_document == net.all[0].client_document);
        net.finish(1, "");
        net.finish(2, "");
        js.tick_timers(0.0);
        CHECK(net.all.size() == 4 && net.all[2].client_document == net.all[0].client_document && net.all[3].client_document == net.all[0].client_document);
        CHECK(js.eval("fetch('/page'); fetch('/keep', { keepalive: true })"));
        CHECK(net.all.size() == 6 && net.all[4].client_document == 0);
        net.cancelled.clear();
    }
    // The page is gone: nothing is delivered, only keepalive requests go on
    CHECK(net.pending.empty() && net.cancelled.size() == 4);
    CHECK(std::count_if(net.cancelled.begin(), net.cancelled.end(), [](const auto& c) { return c.second; }) == 1);
}

// Two runtimes share a transport: answers reach the one that asked, and the end of one leaves the other alone
void test_fetch_runtimes() {
    FakeTransport net;
    Page a("<html><body></body></html>", false);
    a.js.set_http_transport(net.transport());
    const char* ask = "var log = []; for (const n of ['x', 'y']) fetch('/' + n).then(r => r.text()).then(t => log.push(t))";
    a.eval(ask);
    {
        Page b("<html><body></body></html>", false);
        b.js.set_http_transport(net.transport());
        b.eval(ask);
        CHECK(net.all.size() == 4 && net.runtime_of[1] == net.runtime_of[2] && net.runtime_of[3] == net.runtime_of[4] && net.runtime_of[1] != net.runtime_of[3]);
        net.finish(3, "b");
        net.finish(1, "a");
        a.js.tick_timers(0.0);
        CHECK(a.expect("log.join()", "a") && b.expect("log.join()", ""));
        b.js.tick_timers(0.0);
        CHECK(b.expect("log.join()", "b"));
    }
    CHECK(net.cancelled.size() == 1 && net.cancelled[0].first == 4 && net.pending.size() == 1);
    net.finish(2, "a2");
    a.js.tick_timers(0.0);
    CHECK(a.expect("log.join()", "a,a2"));
}

// Requests without an answer, which the page repeats, do not hold virtual time each time
void test_fetch_patience() {
    FakeTransport net;
    Page p("<html><body></body></html>", false);
    auto transport = net.transport();
    int waited = 0;
    transport.poll = [&, poll = transport.poll](uint64_t runtime, std::vector<brwsr::JsHttpCompletion>& out, int wait_ms) {
        const bool go_on = poll(runtime, out, wait_ms);
        if (!out.empty() || wait_ms <= 0) return go_on;
        if (net.pending.count(1)) net.finish(1, "answer");
        const int ms = std::min(wait_ms, 20);
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        waited += ms;
        return go_on;
    };
    p.js.set_http_transport(std::move(transport));
    p.js.set_virtual_time(true);
    p.js.set_fetch_patience(100.0);
    p.eval("var log = []; fetch('/a').then(r => r.text()).then(t => log.push(t)); setTimeout(() => log.push('timer'), 50000);"
           "(function again() { fetch('/open').catch(() => 0); setTimeout(again, 9000); })()");
    p.js.tick_timers(60000.0);
    CHECK(p.expect("log.join()", "answer,timer"));
    CHECK(net.all.size() >= 7 && waited >= 60 && waited <= 100);

    // Without the limit the clock waits again
    const int before = waited;
    p.js.set_fetch_patience(std::numeric_limits<double>::infinity());
    p.js.tick_timers(10.0, 60);
    CHECK(waited > before);
}

void test_fetch_over_http() {
    std::atomic<bool> stop{false};
    std::atomic<int> running{0}, peak{0};
    LoopbackServer server([&](const std::string& req) {
        const int now = ++running;
        for (int p = peak; p < now && !peak.compare_exchange_weak(p, now);) {}
        if (req.find("GET /hang") == 0) while (!stop) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        else for (int i = 0; i < 1000 && peak < 4; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2)); // until four are here at once
        --running;
        return req.substr(4, req.find(' ', 4) - 4);
    });
    CHECK(server.ok());
    {
        // A page load waits for its requests, which are on the wire together
        brwsr::Browser b(800, 600, true);
        CHECK(b.load_html("<body><script>var r = []; for (const n of [1, 2, 3, 4]) fetch('/' + n).then(r => r.text()).then(t => r.push(t));</script></body>",
                          brwsr::Url::parse(server.url("/page"))));
        std::string got, err;
        CHECK(b.js_engine().eval("r.sort().join()", &got, &err) && got == "/1,/2,/3,/4");
        CHECK(peak >= 4);
        CHECK(b.js_engine().eval("fetch('/hang/1'); fetch('/hang/2')", &got, &err));
        for (int i = 0; i < 5000 && running < 2; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        CHECK(running == 2);
    }
    CHECK(running == 2); // the end of the browser did not wait for the server
    stop = true;
}

#ifndef _WIN32
// What a new process prints for --random
std::string random_numbers_of_new_process() {
    int fds[2];
    if (pipe(fds) != 0) return "";
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, fds[1], STDOUT_FILENO);
    posix_spawn_file_actions_addclose(&actions, fds[0]);
    char exe[] = "/proc/self/exe", arg[] = "--random";
    char* argv[] = {exe, arg, nullptr};
    pid_t pid = 0;
    const int rc = posix_spawn(&pid, exe, &actions, nullptr, argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    close(fds[1]);
    std::string out;
    char buf[256];
    for (ssize_t n; rc == 0 && (n = read(fds[0], buf, sizeof buf)) > 0;) out.append(buf, static_cast<size_t>(n));
    close(fds[0]);
    int status = -1;
    if (rc != 0 || waitpid(pid, &status, 0) != pid || status != 0) return "";
    return out;
}
#endif

// Compiled code sees what the browser and scripts write to global variables
void test_globals_in_compiled_code() {
    Page p("<p>x</p>");
    p.js.sync_visual_viewport(0, 0, 3, 7, 1280, 900, 1);
    CHECK(p.expect("function at() { return scrollX + ',' + scrollY + ',' + pageXOffset + ',' + pageYOffset; } function sum(n) { let s = 0; for (let i = 0; i < n; i++) s += scrollY; return s; }"
                   "function add(a) { return a + scrollY; } let r; for (let i = 0; i < 30000; i++) { r = at() + ' ' + add(1); } [r, sum(200000)].join()", "3,7,3,7 8,1400000"));
    for (int y : {40, 90}) {
        p.js.sync_visual_viewport(0, 0, static_cast<float>(y / 10), static_cast<float>(y), 1280, 900, 1);
        const std::string x = std::to_string(y / 10), ys = std::to_string(y);
        CHECK(p.expect("[at(), add(1), sum(10)].join()", (x + "," + ys + "," + x + "," + ys + "," + std::to_string(y + 1) + "," + std::to_string(y * 10)).c_str()));
    }
    // A value, then a getter, then a value again with defineProperty()
    CHECK(p.expect("window.speed = 5; function get() { return speed + 1; } for (let i = 0; i < 30000; i++) get(); const seen = [get()];"
                   "Object.defineProperty(window, 'speed', { value: 6, configurable: true, writable: true }); seen.push(get());"
                   "Object.defineProperty(window, 'speed', { configurable: true, get: () => 7 }); seen.push(get());"
                   "Object.defineProperty(window, 'speed', { value: 8, configurable: true, writable: true }); seen.push(get()); window.speed = 9; seen.push(get());"
                   "delete window.speed; try { get(); } catch (e) { seen.push(e.name); } seen.join()", "6,7,8,9,10,ReferenceError"));
    // window.event during an event, in code that was compiled with another value
    CHECK(p.expect("window.event = { type: 'mine' }; function kind() { return event ? event.type : 'none'; } for (let i = 0; i < 30000; i++) kind(); const kinds = [kind()];"
                   "const t = document.createElement('i'); t.addEventListener('ping', () => kinds.push(kind())); t.dispatchEvent(new Event('ping')); kinds.push(kind()); t.dispatchEvent(new Event('ping'));"
                   "kinds.join()", "mine,ping,mine,ping"));
}

void test_random_differs_between_starts() {
#ifndef _WIN32
    const std::string first = random_numbers_of_new_process(), second = random_numbers_of_new_process();
    CHECK(first.starts_with("0.") && second.starts_with("0."));
    CHECK(first != second);
#endif
}

// The window hears of an error that ends a <script>; one from elsewhere tells nothing about itself
void test_script_errors() {
    LoopbackServer server("throw new Error('from ' + document.currentScript.id)");
    CHECK(server.ok());
    std::string elsewhere = server.url("/x.js");
    elsewhere.replace(elsewhere.find("127.0.0.1"), 9, "localhost");
    brwsr::Browser b(400, 300, true);
    CHECK(b.load_html("<body><script>var log = []; onerror = (m, src, l, c, e) => { log.push('on ' + m + (e ? e.name : e)); };"
                      "addEventListener('error', (e) => { if (e.target === window) { log.push(e.message + (e.filename ? '' : ' no file')); e.preventDefault(); } });</script>"
                      "<script id=a>throw new Error('from ' + document.currentScript.id)</script><script id=b>}</script><script id=c src='/x.js' onload='log.push(1)'></script>"
                      "<script id=d src='" + elsewhere + "' onload='log.push(2)'></script><script>log.push('end')</script></body>", brwsr::Url::parse(server.url("/"))));
    std::string res;
    for (int i = 0; i < 100 && (!b.js_engine().eval("log.join('|')", &res) || res.find("|2") == std::string::npos); ++i) {
        b.tick_frame(false, 1.0f / 60.0f);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const bool ok = res.starts_with("on Uncaught Error: from aError|Uncaught Error: from a|on Uncaught SyntaxError: ") && res.find("SyntaxError|") != std::string::npos &&
                    res.find("|on Uncaught Error: from cError|Uncaught Error: from c|1|on Script error.null|Script error. no file|2|end") != std::string::npos;
    if (!ok) std::fprintf(stderr, "  got: %s\n", res.c_str());
    CHECK(ok);
}

// A form finds the frame that a script made just before; without one the page stays
void test_form_into_new_frame() {
    std::mutex m;
    std::vector<std::string> asked;
    LoopbackServer server([&](const std::string& req) {
        const std::lock_guard<std::mutex> lock(m);
        asked.push_back(req.substr(0, req.find(" HTTP")));
        return std::string("<body>answer");
    });
    CHECK(server.ok());
    brwsr::Browser b(400, 300, true);
    CHECK(b.load_html("<body><p id=stay></p><script>const post = (t, a) => { const o = document.createElement('form'); o.method = 'POST'; o.target = t; o.action = a; document.body.append(o); o.submit(); o.remove(); };"
                      "const i = document.createElement('iframe'); i.style.display = 'none'; i.name = 'hidden'; document.body.append(i); post('hidden', '/one'); setTimeout(() => post('nowhere', '/two'), 1);</script></body>",
                      brwsr::Url::parse(server.url("/"))));
    const auto came = [&](const char* what) {
        const std::lock_guard<std::mutex> lock(m);
        return std::count(asked.begin(), asked.end(), what);
    };
    for (int i = 0; i < 200 && !came("POST /one"); ++i) {
        b.tick_frame(true, 1.0f / 60.0f);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    for (int i = 0; i < 20; ++i) b.tick_frame(true, 1.0f / 60.0f);
    std::string res;
    CHECK(came("POST /one") == 1 && came("POST /two") == 0);
    CHECK(b.js_engine().eval("!!document.getElementById('stay') && location.pathname", &res) && res == "/");
}

} // namespace

int print_random_numbers() {
    Page page("<p>x</p>");
    return std::puts(page.eval("[Math.random(), Math.random()].map(n => n.toFixed(15)).join()").c_str()) < 0;
}

// A listener that does not end is stopped; the next ones have their time all the same
void test_listener_time() {
    Page p("<body><form id=f><p id=t></p></form></body>");
    p.js.set_task_limit(100.0);
    p.eval("var log = [], t = document.getElementById('t'), f = document.getElementById('f'), take = () => { const s = log.join(); log = []; return s; };"
           "var on = (o, type) => { for (const n of [1, 2, 3]) o.addEventListener(type, () => { log.push(n); if (n < 3) for (;;); Promise.resolve().then(() => log.push('then')); }); };"
           "on(t, 'change'); on(f, 'change'); t.onchange = null; on(window, 'load'); on(t, 'animationend'); on(f, 'submit'); f.onsubmit = () => { log.push('on'); for (;;); };");
    brwsr::Node* const t = p.doc->get_element_by_id("t");
    p.js.dispatch_event(t, "change"); // goes on to the form
    CHECK(p.expect("take()", "1,2,3,then,1,2,3,then"));
    p.eval("for (const o of [t, f]) o.addEventListener('reset', () => { log.push(o.id); for (;;); }); document.addEventListener('reset', e => log.push(e.eventPhase))");
    p.js.dispatch_event(t, "reset");
    CHECK(p.expect("take()", "t,f,3"));
    p.js.dispatch_window_event("load");
    CHECK(p.expect("take()", "1,2,3,then"));
    p.js.dispatch_animation_event(t, "animationend", "a", 1.0, "");
    CHECK(p.expect("take()", "1,2,3,then"));
    p.js.dispatch_submit_event(p.doc->get_element_by_id("f"));
    CHECK(p.expect("take()", "1,2,3,then,on"));
    // What a listener fires itself belongs to its own time
    p.eval("t.addEventListener('out', () => { t.dispatchEvent(new Event('change')); log.push('after'); for (;;); }); t.addEventListener('out', () => log.push('next'))");
    p.js.dispatch_event(t, "out");
    CHECK(p.expect("take()", "1,after,next"));
    p.js.set_task_limit(60000.0);
}

// A task, its microtasks and what it calls have one limit; the host can end a task that takes too long for it
void test_script_time() {
    Page p("<body></body>", false);
    const auto quick = [&](const char* code, const char* want) { // without the limits of 2 to 18 s that parts of a task had
        const auto start = std::chrono::steady_clock::now();
        const std::string got = p.eval(code);
        const bool good = got.compare(0, std::strlen(want), want) == 0 && std::chrono::steady_clock::now() - start < std::chrono::seconds(3);
        if (!good) std::fprintf(stderr, "  %s: %s\n", code, got.c_str());
        return good;
    };
    p.eval("var done = '', spin = ms => { for (const t = performance.now(); performance.now() - t < ms;); }; 0");
    p.js.set_task_limit(300.0);
    CHECK(quick("for (;;);", "error: RangeError: Script execution timed out"));
    CHECK(quick("spin(200); Promise.resolve().then(() => { done += 'a'; spin(200); done += 'b'; }); 0", ""));
    CHECK(p.expect("done", "a"));
    p.eval("setTimeout(() => { spin(200); Promise.resolve().then(() => { done += 'c'; spin(200); done += 'd'; }); }); 0");
    for (int i = 0; i < 5; ++i) p.js.tick_timers(1.0, 5), ::usleep(2000);
    CHECK(p.expect("done", "ac"));
    p.js.set_task_limit(60000.0);

    int asked = 0;
    p.js.set_cancel_check([&] { return ++asked % 3 == 0; }, 50.0);
    CHECK(quick("for (;;);", "error: RangeError: Script execution timed out") && asked == 3);
    CHECK(quick("(function more() { done = 'x'; Promise.resolve().then(more); })(); 0", "") && asked == 6);
    CHECK(quick("try { for (;;); } catch (e) { done = 'caught'; } finally { done += ' on'; }", "error: RangeError") && asked == 9);
    CHECK(p.expect("done", "x") && p.expect("spin(20), 1 + 1", "2") && asked == 9);
    p.js.set_cancel_check(nullptr);
}

// What a piece of a test writes to the console
template <typename F>
std::string console_of(const F& run) {
    std::fflush(stderr);
    std::FILE* const file = std::tmpfile();
    const int old = ::dup(2);
    if (!file || old < 0) return "no file";
    ::dup2(::fileno(file), 2);
    run();
    std::fflush(stderr);
    ::dup2(old, 2);
    ::close(old);
    std::string text(static_cast<size_t>(std::ftell(file)), '\0');
    std::rewind(file);
    text.resize(std::fread(text.data(), 1, text.size(), file));
    std::fclose(file);
    return text;
}

void test_unhandled_rejections() {
    Page p("<body></body>");
    const std::string text = console_of([&] {
        p.eval("addEventListener('unhandledrejection', e => { if (e.reason === 'quiet') e.preventDefault(); });"
               "Promise.reject(new TypeError('from a promise')); Promise.reject('quiet'); Promise.reject('plain');"
               "Promise.reject('taken').catch(() => {}); Promise.reject({ toString() { throw 1; } }); 0");
        p.js.tick_timers(10.0);
    });
    for (const char* line : {"Uncaught (in promise) TypeError: from a promise", "Uncaught (in promise) plain", "Uncaught (in promise) error"})
        CHECK(text.find(line) != std::string::npos);
    CHECK(text.find("quiet") == std::string::npos && text.find("taken") == std::string::npos);
}

// Virtual time does not run on while other threads compile a module
void test_module_in_virtual_time() {
    Page p("<body></body>");
    p.eval("const nops = 4 << 20, size = n => [n & 127 | 128, n >> 7 & 127 | 128, n >> 14 & 127 | 128, n >> 21];"
           "const wasm = new Uint8Array(nops + 30).fill(1);"
           "wasm.set([0, 0x61, 0x73, 0x6d, 1, 0, 0, 0, 1, 4, 1, 0x60, 0, 0, 3, 2, 1, 0, 10, ...size(nops + 7), 1, ...size(nops + 2), 0]);"
           "wasm[wasm.length - 1] = 0x0b; var done = [];"
           "WebAssembly.instantiate(wasm).then(r => done.push('module ' + (r.instance instanceof WebAssembly.Instance)), e => done.push(String(e))); 0");
    p.js.tick_timers(20.0);
    CHECK(p.expect("done.join()", "module true"));
}

void run_jsrt_tests() {
    test_listener_time();
    test_script_time();
    test_unhandled_rejections();
    test_module_in_virtual_time();
    test_script_errors();
    test_form_into_new_frame();
    test_random_differs_between_starts();
    test_globals_in_compiled_code();
    if (!brwsr::JsEngine().available()) return;
    test_text_decoder_utf8();
    test_class_and_style_rules();
    test_no_mse_toggle();
    test_event_dispatch();
    test_dom_writes();
    test_detached_trees_are_collected();
    test_inline_handler_gc();
    test_insertion_errors();
    test_timers_and_frames();
    test_real_time_pacing();
    test_layout_reads();
    test_document_structure();
    test_documents_without_window();
    test_live_collections();
    test_namespace_lists();
    test_include_fragment();
    test_import_maps_after_changes();
    test_deep_insertion_cost();
    test_template_markup();
    test_callback_errors();
    test_hostile_error_reports();
    test_callback_contexts();
    test_websocket_context();
    test_websocket_data();
    test_async_fetch();
    test_request_bodies();
    test_given_buffers();
    test_streamed_modules();
    test_async_xhr();
    test_fetch_context_and_teardown();
    test_fetch_runtimes();
    test_fetch_patience();
    test_fetch_over_http();
    run_fetch_queue_tests();
}
