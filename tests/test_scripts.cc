// Which <script> elements run, by how they come into a document and what happens to them next
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "file_server.h"

#include <cstdio>
#include <initializer_list>
#include <string>
#include <unistd.h>
#include <utility>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_script_tests();

namespace {

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

using namespace brwsr;

struct Case {
    const char* code; // s: a new <script>, J and K: sources that log 1 and 2, B: a box of the page, F: the body of a frame
    const char* log;
};

void check(std::initializer_list<Case> cases, const std::string& head = {}) {
    for (const Case& c : cases)
        for (const bool headless : {true, false}) {
            Browser b(800, 600, headless);
            b.load_html(head + "<body><div id=box></div><iframe id=f srcdoc='<p>x</p>'></iframe><script nonce=n1>var log = [];</script></body>", Url::parse("http://127.0.0.1:1/page"));
            const auto tick = [&] {
                for (int i = 0; i < 12; ++i) {
                    b.tick_frame(true, 0.016f);
                    ::usleep(5000);
                }
            };
            tick();
            std::string res, err;
            const bool ok = b.js_engine().eval("{ const B = box, F = f.contentDocument.body, J = 'data:text/javascript,(window.log||parent.log).push(1)', K = 'data:text/javascript,(window.log||parent.log).push(2)', s = document.createElement('script');"
                                               "s.onload = () => log.push('load'); s.onerror = () => log.push('error'); " + std::string(c.code) + " } 0", &res, &err);
            tick();
            b.js_engine().eval("log.join()", &res);
            if (!ok || res != c.log) std::fprintf(stderr, "  code: %s\n  got:  %s %s\n  want: %s\n", c.code, res.c_str(), err.c_str(), c.log);
            CHECK(ok && res == c.log);
        }
}

// HTML 4.12.1.1: a script counts from the moment it is in the document and has a source
void test_inserted_scripts() {
    check({
        {"s.src = J; B.append(s);", "1,load"},
        {"s.src = J; B.append(s); s.remove();", "1,load"},
        {"s.src = J; s.async = true; B.append(s); B.textContent = '';", "1,load"},
        {"B.append(s); s.src = J; s.remove();", "1,load"},
        {"s.src = J; B.append(s); s.src = K;", "1,load"},
        {"s.src = J; B.append(s); s.remove(); s.removeAttribute('src');", "1,load"},
        {"s.src = J; B.append(s); s.remove(); document.body.append(s);", "1,load"},
        {"s.src = J; const d = document.createElement('div'); d.append(s); B.append(d); d.remove();", "1,load"},
        {"s.src = J; B.attachShadow({ mode: 'closed' }).append(s);", "1,load"},
        {"s.src = 'blob:none'; B.append(s); s.remove();", "error"},
        {"s.text = 'log.push(3)'; B.append(s); s.remove();", "3"},
        {"B.append(s); s.append('log.push(3)'); s.remove();", "3"},
        // Several of them in tree order, and a <selectedcontent> between them has its content from there on
        {"const S = (t) => { const e = document.createElement('script'); e.text = t; return e; }, d = document.createElement('div'), i = document.createElement('i');"
         " i.append(S('log.push(2)'), S('log.push(3)')); d.append(S('log.push(1)'), i, S('log.push(4)')); B.append(d); log.push(5);", "1,2,3,4,5"},
        {"const S = () => { const e = document.createElement('script'); e.text = \"log.push('<' + document.querySelector('selectedcontent').textContent)\"; return e; }, b = document.createElement('button');"
         " B.innerHTML = '<select><option>x</select>'; b.append(S(), document.createElement('selectedcontent'), S()); B.firstChild.prepend(b);", "<,<x"},
        {"document.body.appendChild(s).parentNode.removeChild(s); s.src = J;", ""},
        {"s.src = J; s.remove();", ""},
        {"s.src = J; document.createElement('div').append(s);", ""},
        {"s.src = J; const n = document.createElement('noscript'); n.append(s); B.append(n);", "1,load"},
        {"s.src = ''; B.append(s);", "error"},
        {"s.setAttribute('src', ''); F.append(s);", "error"},
        {"s.src = J; B.append(s); s.type = 'text/plain';", "1,load"},
        {"s.src = J; B.append(s); F.append(s);", ""},
        {"document.write(`<noscript><script src=\"${J}\"></` + 'script></noscript>');", ""},
        {"s.src = J; const t = document.createElement('template'); t.content.append(s); B.append(t);", ""},
        {"s.type = 'text/plain'; s.src = J; B.append(s); s.remove();", ""},
        {"s.src = J; F.append(s);", "1,load"},
        {"s.src = J; F.append(s); s.remove();", "1,load"},
        {"s.src = J; F.append(s); s.src = K;", "1,load"},
        {"s.text = 'parent.log.push(3)'; F.append(s); s.remove();", "3"},
    });
}

// HTML 8.5: scripts that come from a string stay as they are, whatever is done with them. Two ways are exceptions
void test_scripts_from_strings() {
    check({
        {"B.innerHTML = '<script>log.push(3)</' + 'script>';", ""},
        {"B.innerHTML = `<script src=\"${J}\"></` + 'script>'; B.textContent = '';", ""},
        {"B.innerHTML = '<div><script>log.push(3)</' + 'script></div>'; const d = B.firstChild; d.remove(); document.body.append(d);", ""},
        {"B.innerHTML = '<script></' + 'script>'; B.firstChild.src = J;", ""},
        {"B.insertAdjacentHTML('beforeend', '<script>log.push(3)</' + 'script>');", ""},
        {"B.innerHTML = '<p></p>'; B.firstChild.outerHTML = '<script>log.push(3)</' + 'script>';", ""},
        {"B.attachShadow({ mode: 'open' }).innerHTML = '<script>log.push(3)</' + 'script>';", ""},
        {"const t = document.createElement('template'); t.innerHTML = '<script>log.push(3)</' + 'script>'; B.append(t.content.cloneNode(true)); B.append(t.content);", ""},
        {"B.append(new DOMParser().parseFromString('<script>log.push(3)</' + 'script>', 'text/html').querySelector('script'));", ""},
        {"F.innerHTML = '<script>parent.log.push(3)</' + 'script>';", ""},
        {"s.text = 'log.push(3)'; B.append(s); setTimeout(() => B.append(s.cloneNode(true)), 30);", "3"},
        {"B.innerHTML = '<script>log.push(3)</' + 'script>'; const o = B.firstChild; s.text = o.text; o.replaceWith(s);", "3"},
        {"B.append(document.createRange().createContextualFragment('<script>log.push(3)</' + 'script>'));", "3"},
        {"document.write('<script>log.push(3)</' + 'script>');", "3"},
        {"B.innerHTML = '<script>log.push(3)</' + 'script>'; B.append(B.firstChild.cloneNode(true)); document.body.append(document.importNode(B, true));", ""},
        {"s.text = 'log.push(3)'; B.append(s); setTimeout(() => { s.remove(); document.body.append(s); }, 30);", "3"},
    });
    // Only a script that could run counts as started
    check({
        {"s.type = 'text/plain'; s.text = 'log.push(3)'; B.append(s); setTimeout(() => { s.type = ''; document.body.append(s); }, 30);", "3"},
        {"s.type = 'text/plain'; s.text = 'log.push(3)'; B.append(s); setTimeout(() => { const c = s.cloneNode(true); c.type = 'text/javascript'; B.append(c); }, 30);", "3"},
        {"B.append(s); setTimeout(() => { s.text = 'log.push(3)'; }, 30);", "3"},
        {"B.append(s); setTimeout(() => { s.src = J; }, 30);", "1,load"},
        {"s.text = 'log.push(3)'; s.noModule = true; B.append(s); setTimeout(() => { s.noModule = false; document.body.append(s); }, 30);", ""},
        {"s.text = 'log.push(3)'; s.noModule = true; s.type = 'module'; B.append(s);", "3"},
        {"F.append(s); setTimeout(() => { s.text = 'parent.log.push(3)'; }, 30);", "3"},
        {"s.type = 'text/plain'; s.text = 'parent.log.push(3)'; F.append(s); setTimeout(() => { s.type = ''; F.prepend(s); }, 30);", "3"},
        {"s.text = 'parent.log.push(3)'; s.noModule = true; F.append(s); setTimeout(() => { s.noModule = false; F.prepend(s); }, 30);", ""},
    });
    // The template of a page is parsed with it
    Browser b(800, 600, true);
    b.load_html("<body><template id=t><script>log.push(1)</script></template><div id=box></div><script>var log = []; box.append(t.content.cloneNode(true)); box.append(t.content.cloneNode(true));</script></body>", Url::parse("http://127.0.0.1:1/page"));
    for (int i = 0; i < 6; ++i) b.tick_frame(true, 0.016f);
    std::string res;
    CHECK(b.js_engine().eval("log.join()", &res) && res == "1,1");
}

// The policy of the page holds for every way that lets a script run
void test_script_policy() {
    check({
        {"B.append(document.createRange().createContextualFragment('<script>log.push(3)</' + 'script><script nonce=n1>log.push(4)</' + 'script>'));", "4"},
        {"document.write('<script>log.push(3)</' + 'script><script nonce=n1>log.push(4)</' + 'script>');", "4"},
        {"B.innerHTML = '<script nonce=n1>log.push(3)</' + 'script>'; B.append(B.firstChild.cloneNode(true));", ""},
        {"s.text = 'log.push(3)'; B.append(s); setTimeout(() => { s.setAttribute('nonce', 'n1'); document.body.append(s); }, 30);", ""},
        {"s.text = 'log.push(3)'; s.setAttribute('nonce', 'n1'); B.append(s); setTimeout(() => B.append(s.cloneNode(true)), 30);", "3"},
        {"const t = document.createElement('template'); t.setAttribute('nonce', 'n1'); s.text = 'log.push(3)'; t.content.append(s); B.append(t.content.cloneNode(true));", ""},
        {"s.src = J; B.append(s);", "error"},
        {"s.src = J; s.setAttribute('nonce', 'n1'); B.append(s);", "1,load"},
        {"s.text = 'parent.log.push(3)'; F.append(s);", ""},
        {"s.text = 'parent.log.push(3)'; s.setAttribute('nonce', 'n1'); F.append(s);", "3"},
        {"s.src = J; s.nonce = 'n1'; B.append(s);", "1,load"},
        {"s.text = 'log.push(3)'; s.nonce = 'n1'; B.append(s);", "3"},
        {"s.text = 'log.push(3)'; s.setAttribute('nonce', 'n1'); s.nonce = 'n2'; B.append(s);", ""},
        {"s.text = 'parent.log.push(3)'; s.nonce = 'n1'; F.append(s);", "3"},
    }, "<meta http-equiv=Content-Security-Policy content=\"script-src 'nonce-n1'\">");
    // 'strict-dynamic' trusts what a script inserts, but not what it writes
    check({
        {"s.src = J; B.append(s);", "1,load"},
        {"s.src = J; F.append(s);", "1,load"},
        {"document.write(`<script src=\"${J}\"></` + 'script>');", ""},
        {"document.write(`<script nonce=n1 src=\"${J}\"></` + 'script>');", "1"},
        {"B.append(document.createRange().createContextualFragment(`<script src=\"${J}\"></` + 'script>'));", "1"},
    }, "<meta http-equiv=Content-Security-Policy content=\"script-src 'nonce-n1' 'strict-dynamic'\">");
}

// CSP3 3.3: the policy of a <meta> is for what follows, and only in <head>
void test_policy_in_the_middle() {
    Browser b(800, 600, true);
    const std::string rest = "<script src='data:text/javascript,log.push(4)'></script><script>log.push(5)</script><script nonce=n1>log.push(6);"
                             "one.href = 'data:text/css,p{color:blue}'; two.textContent = 'p{top:2px}';</script><style>p{left:3px}</style>";
    const auto run = [&](const std::string& html, const char* then) {
        b.load_html(html, Url::parse("http://127.0.0.1:1/page"));
        for (int i = 0; i < 6; ++i) b.tick_frame(true, 0.016f);
        std::string res;
        CHECK(b.js_engine().eval(then, &res));
        return res;
    };
    const std::string early = "<script>var log = [1]</script><script src='data:text/javascript,log.push(2)'></script><script type=module>log.push(3)</script>"
                              "<style id=two>p{top:1px;position:relative}</style><link id=one rel=stylesheet href='data:text/css,p{color:red}'><style>p{right:1px}</style>";
    const std::string meta = "<meta http-equiv=Content-Security-Policy content=\"script-src 'nonce-n1'; style-src 'none'\">";
    const char* const style = "const c = getComputedStyle(document.querySelector('p')); log.sort().join() + ' ' + [c.color, c.top, c.left, c.right].join()";
    const std::string in_head = run("<head>" + early + meta + rest + "</head><body><p>x</p></body>", style);
    if (in_head != "1,2,3,6 rgb(0, 0, 0),auto,auto,1px") std::fprintf(stderr, "  got: %s\n", in_head.c_str());
    CHECK(in_head == "1,2,3,6 rgb(0, 0, 0),auto,auto,1px");
    CHECK(run("<head>" + early + "</head><body>" + meta + rest + "<p>x</p></body>", "log.sort().join()") == "1,2,3,4,5,6");
    // In a frame, whether from markup, from srcdoc or written by a script
    const std::string all = "<head>" + early + meta + rest + "</head><body><p>x</p></body>";
    const char* const in_frame = "{ const w = f.contentWindow, c = w.getComputedStyle(w.document.querySelector('p')); w.log.sort().join() + ' ' + [c.color, c.top, c.left, c.right].join() }";
    const auto quoted = [](std::string s) {
        for (size_t p = 0; (p = s.find('"', p)) != std::string::npos; p += 6) s.replace(p, 1, "&quot;");
        return s;
    };
    const auto text = [](std::string s) {
        for (size_t p = 0; (p = s.find("</script", p)) != std::string::npos; p += 3) s.replace(p, 2, "<\\/");
        return "`" + s + "`";
    };
    const std::string srcdoc = run("<body><iframe id=f srcdoc=\"" + quoted(all) + "\"></iframe></body>", in_frame);
    if (srcdoc != in_head) std::fprintf(stderr, "  srcdoc: %s\n", srcdoc.c_str());
    CHECK(srcdoc == in_head);
    const std::string written = run("<body><iframe id=f></iframe><script>{ const d = f.contentDocument; d.open(); d.write(" + text(all) + "); d.close(); }</script></body>", "f.contentWindow.log.sort().join()");
    if (written != "1,2,3,6") std::fprintf(stderr, "  written: %s\n", written.c_str());
    CHECK(written == "1,2,3,6");
    // One that a script adds is for what comes later, wherever it stands
    const std::string added = run("<head><style id=s>p{top:1px;position:relative}</style><style id=t>p{left:1px}</style></head><body><p>x</p><script>var log = [];"
                                  "const add = (tag, text) => { const e = document.createElement(tag); e.append(text); document.body.append(e); }; const m = document.createElement('meta');"
                                  "m.httpEquiv = 'Content-Security-Policy'; m.content = \"script-src 'nonce-x'; style-src 'none'\"; add('script', 'log.push(1)'); document.head.prepend(m);"
                                  "add('script', 'log.push(2)'); add('style', 'p{right:1px}'); t.firstChild.data = 'p{left:2px}';</script></body>", style);
    if (added != "1 rgb(0, 0, 0),1px,0px,0px") std::fprintf(stderr, "  added: %s\n", added.c_str());
    CHECK(added == "1 rgb(0, 0, 0),1px,0px,0px");
}

// Scripts see the page as it is up to them. The answers are those of Chromium.
const char kStops[] = R"~(<!doctype html><html><head><title>t</title><script>
var L=[]; var log=(...a)=>L.push(a.join(' ')); var ids=(l)=>Array.from(l,(e)=>e.id||e.nodeName.toLowerCase()).join(',');
var divs=document.getElementsByTagName('div'); var all=document.scripts;
log('head', document.body, document.readyState, all.length, divs.length, document.querySelector('#late'), typeof window.late, document.currentScript.nextSibling);
var seen=[]; new MutationObserver((rs)=>{ for (const r of rs) for (const n of r.addedNodes) if (n.nodeType===1) seen.push(r.target.nodeName.toLowerCase()+'>'+(n.id||n.nodeName.toLowerCase())); }).observe(document,{childList:true,subtree:true});
document.addEventListener('DOMContentLoaded',()=>log('dcl',seen.length,document.readyState));
document.addEventListener('readystatechange',()=>log('state',document.readyState));
</script><style>div{height:10px}</style><meta name=x content=y></head><body id=bd><div id=a>1</div><script>
log('one', document.body.id, ids(divs), ids(document.body.children), document.body.offsetHeight, seen.join(' ')); seen.length=0;
window.conf = window.late || {run:[]}; conf.run.push(1);
</script><div id=b>2<p id=p><b id=bb>3<script>
log('two', ids(divs), b.childNodes.length, p.innerHTML.length, b.offsetHeight, document.body.offsetHeight);
document.write('<i id=w1>x'); log('wrote', p.querySelector('i').textContent, ids(p.querySelectorAll('*')));
document.write('y</i><script>log("inner", ids(document.querySelectorAll("#p *")), document.currentScript.textContent.length); document.write("<u id=w2>z</u>")<\/script><s id=w3>after</s><em id=op>'); log('wrote2', ids(p.querySelectorAll('*')), w3.previousSibling.id);
</script>rest</em></b></p>tail</div><script>
log('three', p.textContent.replace(/log.*?\n|\s+/g,'').slice(-9), ids(op.childNodes), bb.lastChild.id||bb.lastChild.nodeName, b.lastChild.data); b.remove(); log('gone', ids(divs));
</script><div id=c><span id=s>in<script>c.remove(); log('removed', ids(divs), document.currentScript.isConnected);</script>lost</span>lost too<script>log('never')</script></div><p id=q>kept</p><script>
log('four', ids(document.body.children), typeof c, q.previousElementSibling.nodeName);
document.write('<scr'); document.write('ipt>log("split", document.currentScript.nextSibling)</scr'); document.write('ipt><p id=r'); log('tag', document.getElementById('r')); document.write('>end</p>'); log('tag2', r.textContent);
</script><script defer src="data:text/javascript,log('defer',document.readyState,ids(divs),!!window.late)"></script><script async id=as></script><div id=late></div><script>log('last', ids(divs), all.length, q.nextSibling.nodeName, late.nextSibling.nodeName)</script>
<table id=tb><tr id=tr><td id=td>1<script>log('cell', tb.rows.length, td.parentNode.id, tb.tBodies.length)</script></td></tr><script>log('tbl', document.currentScript.parentNode.nodeName)</script></table></body></html>
<script>addEventListener('load',()=>setTimeout(()=>{ log('load', seen.length, ids(divs), ids(document.body.children)); window.result=L.join(' | '); document.body.textContent=result; },50));</script>
)~";
const char kStopsWant[] = R"~(head loading 1 0 undefined
one bd a a,script 10 head>style head>meta html>bd body>a body>script
two a,b 2 518 10 20
wrote x bb,script,w1
inner bb,script,w1,script 129
wrote2 bb,script,w1,script,w2,w3,op w2
three afterrest #text op tail
gone a
removed a false
four a,script,script,q,script undefined SCRIPT
split
tag
tag2 end
last a,late 8 SCRIPT SCRIPT
cell 1 tr 1
tbl TBODY
state interactive
defer interactive a,late true
dcl 28 interactive
state complete
load 28 a,late a,script,script,q,script,script,r,script,as,late,script,tb,script
)~";
const char kWritten[] = R"~(<!doctype html><script>
var L=[]; var log=(...a)=>L.push(a.join(' '));
customElements.define('x-a', class extends HTMLElement { constructor(){ super(); log('make', this.childNodes.length); } connectedCallback(){ log('in', this.id, this.childNodes.length, this.parentNode.nodeName); } });
</script><x-a id=one><b>t</b></x-a><script>log('script', one.childNodes.length, one instanceof HTMLElement);</script>
<div id=host><script>document.write('<x-a id=two>k</x-a>'); log('after write', document.getElementById('two')?.nodeName);
document.write('<script src="data:text/javascript,log(%22ext%22,document.getElementById(%22t3%22),host.children.length);document.write(%22<u id=t4></u>%22)"><\/script><i id=t3></i>'); log('ext waits', document.getElementById('t3'));</script><script>log('then', t3.nodeName, Array.from(host.children,(e)=>e.id||e.nodeName).join());</script></div>
<script>addEventListener('load',()=>setTimeout(()=>{ document.write; document.body.textContent=L.join(' | '); },50));</script>
)~";
const char kWrittenWant[] = R"~(make 0
in one 0 BODY
script 1 true
make 0
in two 0 DIV
after write X-A
ext waits
ext 3
then I SCRIPT,two,SCRIPT,t4,t3,SCRIPT
)~";

void test_markup_stops_at_scripts() {
    enum class In { Page, Window, Frame }; // a window shows the page before its scripts run
    for (const auto& [page, want] : {std::pair(kStops, kStopsWant), std::pair(kWritten, kWrittenWant)}) {
        for (const In in : {In::Page, In::Window, In::Frame}) {
            Browser b(1280, 744, true);
            if (!b.js_engine().available()) return;
            if (in == In::Window) b.set_progress_callback([](float, bool) {});
            std::string markup = page;
            if (in == In::Frame) {
                markup = "<!doctype html><iframe id=f style='width:1280px;height:744px' srcdoc=\"";
                for (const char* c = page; *c; ++c) *c == '"' ? markup += "&quot;" : *c == '&' ? markup += "&amp;" : markup += *c;
                markup += "\"></iframe>";
            }
            CHECK(b.load_html(markup, Url::parse("https://example.test/stops")));
            std::string got;
            for (int n = 0; n < 40; ++n) b.update(), b.js_engine().tick_timers(10.0);
            CHECK(b.js_engine().eval("(window.f ? f.contentWindow : window).L.join('\\n').replace(/ +/g, ' ').replace(/ (?=\\n|$)/g, '') + '\\n'", &got));
            if (got != want) std::fprintf(stderr, "  in %d\n  got:\n%s  want:\n%s", static_cast<int>(in), got.c_str(), want);
            CHECK(got == want);
        }
    }
}

// HTML 3.1.5: a script in the head may make the body; the consent pages of web.de send a form from it
void test_body_setter() {
    const std::string page = "<!doctype html><html><head><script>var log = [document.body]; const fails = f => { try { f(); return 'no'; } catch (e) { return e.name; } };"
                             "log.push(fails(() => { document.body = document.createElement('p'); }), fails(() => { document.body = null; }));"
                             "const made = document.createElement('body'); made.id = 'made'; document.body = made; log.push(document.body === made, made.parentNode === document.documentElement);"
                             "const next = document.createElement('body'); next.id = 'next'; document.body = next; document.body = next;"
                             "log.push(document.body.id, made.isConnected, document.querySelectorAll('body').length);</script></head><body class=real><p>x</p></body></html>";
    const char* want = ",HierarchyRequestError,HierarchyRequestError,true,true,next,false,1";
    Browser b(800, 600, true);
    std::string res;
    b.load_html(page, Url::parse("http://127.0.0.1:1/page"));
    CHECK(b.js_engine().eval("log.join()", &res) && res == want);
    if (res != want) std::fprintf(stderr, "  page: %s\n", res.c_str());
    b.load_html("<body><iframe id=f></iframe></body>", Url::parse("http://127.0.0.1:1/page"));
    CHECK(b.js_engine().eval("const d = document.getElementById('f').contentDocument, n = d.createElement('body'); n.id = 'n'; d.body = n; [d.body.id, d.querySelectorAll('body').length, document.body.id].join()", &res) && res == "n,1,");
    CHECK(b.js_engine().eval("const k = document.implementation.createHTMLDocument('t'), m = k.createElement('body'); m.id = 'm'; k.body.remove(); k.body = m; k.body.id", &res) && res == "m");
}

// The old methods that fill an event of createEvent() (DOM 4.5, UI Events, HTML)
void test_init_events() {
    Browser b(800, 600, true);
    b.load_html("<body></body>", Url::parse("http://127.0.0.1:1/page"));
    const std::pair<const char*, const char*> cases[] = {
        {"const e = document.createEvent('UIEvents'); e.initUIEvent('resize', true, false, window, 3); let n = 0; document.body.addEventListener('resize', () => n++, { once: true }); document.body.dispatchEvent(e);"
         "return [e.type, e.bubbles, e.cancelable, e.view === window, e.detail, n].join()", "resize,true,false,true,3,1"},
        {"const e = document.createEvent('MouseEvents'); e.initMouseEvent('click', true, true, window, 1, 10, 20, 30, 40, true, false, true, false, 2, document.body);"
         "return [e.type, e.detail, e.screenX, e.screenY, e.clientX, e.clientY, e.x, e.ctrlKey, e.altKey, e.shiftKey, e.metaKey, e.button, e.relatedTarget === document.body].join()", "click,1,10,20,30,40,30,true,false,true,false,2,true"},
        {"const e = document.createEvent('KeyboardEvent'); e.initKeyboardEvent('keydown', true, true, window, 'a', 1, false, true); return [e.type, e.key, e.location, e.ctrlKey, e.altKey, e.shiftKey].join()", "keydown,a,1,false,true,false"},
        {"const e = document.createEvent('MessageEvent'); e.initMessageEvent('message', false, false, 5, 'http://a', 'i'); return [e.type, e.data, e.origin, e.lastEventId, e.source, e.ports.length].join()", "message,5,http://a,i,,0"},
        {"const e = document.createEvent('StorageEvent'); e.initStorageEvent('storage', false, false, 'k', null, 'v', 'http://a'); return [e.key, e.oldValue, e.newValue, e.url, e.storageArea].join()", "k,,v,http://a,"},
        {"const e = document.createEvent('CompositionEvent'); e.initCompositionEvent('compositionend', true, true, window, 'x'); return [e.type, e.data].join()", "compositionend,x"},
        {"const kind = n => { try { return Object.prototype.toString.call(document.createEvent(n)).slice(8, -1); } catch (e) { return e.name; } };"
         "return ['HTMLEvents', 'Events', 'customevent', 'TouchEvent', 'FocusEvent', 'hashchangeevent', 'DragEvent', 'SVGEvents', 'PointerEvent', 'x', undefined].map(kind).join()",
         "Event,Event,CustomEvent,NotSupportedError,FocusEvent,HashChangeEvent,DragEvent,Event,NotSupportedError,NotSupportedError,NotSupportedError"},
    };
    for (const auto& [code, want] : cases) {
        std::string res, err;
        const bool ok = b.js_engine().eval("(() => { " + std::string(code) + " })()", &res, &err);
        if (!ok || res != want) std::fprintf(stderr, "  got:  %s %s\n  want: %s\n", res.c_str(), err.c_str(), want);
        CHECK(ok && res == want);
    }
}

// HTML 4.12.1.1: what no parser waits for loads at the same time, and runs when it is there, or in order with async = false.
// The server answers for /late.js and /first.js once /done was asked for, which another script does when it has run.
// Every order here was asked of Chromium with these pages and this server.
void test_scripts_on_arrival() {
    const std::string js = "text/javascript", add = "var log = window.log || parent.log; function add(src, async) { const s = document.createElement('script'); s.src = src; if (async === false) s.async = false; s.onerror = () => log.push('error'); document.head.append(s); return s }";
    const struct { const char *name, *markup, *log; } cases[] = {
        {"one that inserts another", "<script>add('/late.js'); add('/outer.js')</script>", "outer,inner,late"},
        {"in order", "<script>add('/first.js', false); add('/second.js', false); add('/any.js')</script>", "any,first,second"},
        {"an error in order", "<script>add('/first.js', false); add('/none.js', false); add('/second.js', false); add('/any.js')</script>", "any,first,error,second"},
        {"taken out again", "<script>add('/late.js').remove(); add('/any.js').remove()</script>", "any,late"},
        {"of the markup", "<script async src=/late.js></script><script async src=/any.js></script>", "any,late"},
        {"DOMContentLoaded", "<script>document.addEventListener('DOMContentLoaded', () => { log.push('content'); fetch('/done') }); add('/late.js')</script>", "content,late"},
        {"events", "<script>document.addEventListener('readystatechange', () => log.push(document.readyState)); document.addEventListener('DOMContentLoaded', () => { log.push('content'); fetch('/done') });"
                   " add('/late.js').onload = () => log.push('loaded')</script>", "interactive,content,late,loaded,complete"},
    };
    const std::string svg = "<svg xmlns='http://www.w3.org/2000/svg' width='9' height='9'/>";
    const auto run = [&](const char* name, const std::string& page, const std::string& want, const std::string& frame) {
        for (const bool headless : {true, false}) {
            const FileServer server({{"/page", {"text/html", page}}, {"/frame", {"text/html", frame}}, {"/late.js", {js, "log.push('late')", "/done"}}, {"/any.js", {js, "log.push('any'); fetch('/done')"}},
                                     {"/outer.js", {js, "log.push('outer'); add('/inner.js')"}}, {"/inner.js", {js, "log.push('inner'); fetch('/done')"}}, {"/first.js", {js, "log.push('first')", "/done"}},
                                     {"/second.js", {js, "log.push('second')"}}, {"/done", {"text/plain", "x"}}, {"/two", {"text/html", "<script src=/two.js></script>"}}, {"/one.js", {js, "1", "/two.js"}}, {"/two.js", {js, "1"}},
                                     {"/late.svg", {"image/svg+xml", svg, "/done"}}, {"/any.svg", {"image/svg+xml", svg}},
                                     {"/realm.js", {js, "log.push([[].constructor === Array, Array !== parent.Array, Object.getPrototypeOf({}) === Object.prototype, [].extra].join('+')); fetch('/done')"}}});
            Browser b(800, 600, headless);
            b.navigate(server.origin + "/page");
            std::string res, err;
            for (int i = 0; i < 800; ++i) {
                if (b.js_engine().eval("log.join()", &res, &err) && res.ends_with("load")) break;
                b.tick_frame(false, 0.016f);
                ::usleep(5000);
            }
            if (res != want) std::fprintf(stderr, "  %s, headless %d\n  got:  %s %s\n  want: %s\n", name, headless, res.c_str(), err.c_str(), want.c_str());
            CHECK(res == want);
        }
    };
    const std::string start = "<!doctype html><script>var log = []; addEventListener('load', () => log.push('load'));</script>", tell = "<script>" + add + "</script>";
    for (const auto& c : cases) {
        run(c.name, start + tell + c.markup, c.log + std::string(",load"), "");
        run(c.name, start + "<iframe src=/frame onload=\"log.push('frame')\"></iframe>", c.log + std::string(",frame,load"), "<!doctype html>" + tell + c.markup);
    }
    const auto inner = [&](const char* src) { return "<iframe srcdoc=\"" + tell + "<script>add('" + src + "')</script>\"></iframe>"; };
    run("built-in objects of the frame", start + "<iframe src=/frame onload=\"log.push('frame')\"></iframe>", "true+true+true+own,frame,load", "<!doctype html>" + tell + "<script>Array.prototype.extra = 'own'; add('/realm.js')</script>");
    run("two frames", start + inner("/late.js") + inner("/any.js"), "any,late,load", "");
    const auto picture = [](const char* name, const char* then) { return std::string("<iframe srcdoc=\"<img src=/") + name + ".svg onload='parent.log.push(&quot;" + name + "&quot;); " + then + "'>\"></iframe>"; };
    run("pictures of two frames", start + picture("late", "") + picture("any", "fetch(&quot;/done&quot;)"), "any,late,load", "");
    run("markup of two frames", start + "<iframe src=/frame></iframe><iframe src=/two></iframe>", "load", "<!doctype html><script src=/one.js onerror=\"parent.log.push('error')\"></script>");
}

} // namespace

void run_script_tests() {
    test_scripts_on_arrival();
    test_markup_stops_at_scripts();
    test_inserted_scripts();
    test_scripts_from_strings();
    test_script_policy();
    test_policy_in_the_middle();
    test_body_setter();
    test_init_events();
}
