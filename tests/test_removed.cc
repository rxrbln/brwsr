// Elements outside of the page: they stay while something can still reach them, and only that long
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"

#include <cstdio>
#include <string>
#include <utility>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_removed_tests();

namespace {

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

using namespace brwsr;

// `n` counts elements which are there, by name; churn() makes garbage, so that the collector runs within a script
const char* const kHelpers = "<script>var log = [], refs = {}, keep; const box = document.getElementById('box');"
                             "const track = (name, el) => { (refs[name] ||= []).push(new WeakRef(el)); return el; };"
                             "const there = () => Object.keys(refs).map(k => k + refs[k].filter(r => r.deref()).length).join();"
                             "const make = (tag, text) => { const el = document.createElement(tag); if (text) el.textContent = text; return el; };"
                             "const handler = (f, el) => { const h = f(el); f(); return h; };" // rivr still holds the last closure of each function
                             "const churn = () => { let junk = []; for (let i = 0; i < 6e5; i++) { junk.push({ i, a: [i] }); if (junk.length > 1e4) junk = []; } };</script>";

struct Removed {
    Browser b{800, 600, true};
    std::string what; // the case, for the message
    uint64_t now = 1000;

    explicit Removed(const std::string& html = "") {
        b.load_html("<!doctype html><html><body style='margin:0'><div id=box></div>" + std::string(kHelpers) + html + "</body></html>", Url::parse("http://127.0.0.1:1/page"));
        ticks();
    }
    void ticks(int n = 6) {
        for (int i = 0; i < n; ++i) b.tick_frame(true, 0.016f);
    }
    std::string eval(const std::string& code) {
        std::string res, err;
        return b.js_engine().eval(code, &res, &err) ? res : "error: " + err;
    }
    void collect() {
        for (int i = 0; i < 2; ++i) CHECK(b.js_engine().runtimes_are_separate());
    }
    // Runs `code`, collects, and wants `want` of `ask`
    bool after(const std::string& code, const std::string& ask, const std::string& want) {
        const std::string first = eval("(() => { " + code + " })(); 0");
        collect();
        const std::string got = eval(ask);
        if (first == "0" && got == want) return true;
        std::fprintf(stderr, "  case: %s\n  code: %s\n  gave: %s\n  %s\n  got:  %s\n  want: %s\n", what.c_str(), code.c_str(), first.c_str(), ask.c_str(), got.c_str(), want.c_str());
        return false;
    }
    void send(EventType type, int x, int y) {
        InputEvent ev{};
        ev.type = type;
        ev.x = x;
        ev.y = y;
        ev.finger_id = 7;
        ev.buttons_mask = type == EventType::MouseDown || type == EventType::MouseMove ? 1 : 0;
        ev.timestamp_ms = now += 50;
        b.handle_event(ev);
    }
};

void test_removed_elements_go() {
    for (const char* use : {"", "el.foo = 1", "el.foo = { el }", "el.onclick = handler(el => () => el, el)", "el.setAttribute('onclick', 'x'); void el.onclick", "el.addEventListener('click', handler(el => () => el, el))", "el.append(make('p', 'x')); el.firstChild.foo = el",
                            "el.attachShadow({ mode: 'closed' }).innerHTML = '<b>x</b>'; el.foo = 1", "el.style.color = 'red'; el.style.foo = el; el.classList.foo = el; el.dataset.foo = 1", "el.innerHTML = '<template><i>x</i></template>'; el.firstChild.content.foo = el",
                            "const r = document.createRange(); r.selectNodeContents(el); el.foo = r", "const m = new MutationObserver(() => {}); m.observe(el, { childList: true }); el.foo = m; el.append('x'); m.disconnect()"}) {
        Removed p;
        p.what = use;
        // Never in the page, removed one by one, and with the text of the box
        CHECK(p.after("for (let i = 0; i < 9; i++) { const el = track('el', make('div', 'text')); " + std::string(use) + "; if (i > 2) box.append(el); if (i > 5) el.remove(); } box.textContent = '';", "there()", "el0"));
    }
    Removed p;
    // Two trees that refer to each other, and a long chain
    CHECK(p.after("const a = track('pair', make('div')), b = track('pair', make('div')); a.other = b; b.addEventListener('x', handler(a => () => a, a));"
                  "let last = null; for (let i = 0; i < 3000; i++) { const el = make('div'); el.next = last; last = el; if (i % 500 === 0) track('chain', el); }", "there()", "pair0,chain0"));
    // The page itself loses nothing
    CHECK(p.after("for (let i = 0; i < 5; i++) { const el = track('in', make('div')); el.foo = i; el.addEventListener('ping', () => log.push(i)); box.append(el); }", "for (const el of box.children) el.dispatchEvent(new Event('ping')); there() + log + box.children[3].foo",
                  "pair0,chain0,in50,1,2,3,43"));
}

// One part that a script has keeps the whole tree, with all that scripts put on it
void test_one_part_keeps_the_tree() {
    const char* const tree = "const top = track('top', make('div')), mid = make('div'), low = track('low', make('p', 'text')); top.append(mid); mid.append(low, make('span')); top.foo = 'top'; low.foo = 'low';"
                             "top.addEventListener('ping', () => log.push('ping')); box.append(top); top.remove(); ";
    for (const char* part : {"keep = top", "keep = mid", "keep = low.nextSibling", "keep = low.firstChild", "keep = [mid.style]", "keep = [mid.classList]", "keep = [low.dataset]", "keep = new Map([[1, { mid }]])", "keep = handler(mid => () => mid, mid)",
                             "keep = document.createRange(); keep.selectNodeContents(mid)", "keep = document.createTreeWalker(mid)", "keep = mid.childNodes", "keep = make('div'); keep.foo = make('div'); keep.foo.foo = mid"}) {
        Removed p;
        p.what = part;
        CHECK(p.after(std::string(tree) + part, "there()", "top1,low1"));
        CHECK(p.after("const top = refs.top[0].deref(), low = refs.low[0].deref(); top.dispatchEvent(new Event('ping')); log.push(top.foo, low.foo, low.closest('div').parentNode === top);", "log.join()", "ping,top,low,true"));
        CHECK(p.after("keep = null;", "there()", "top0,low0"));
    }
    // Over the borders of shadow trees, templates and frames, in both directions
    const std::pair<const char*, const char*> borders[] = {
        {"top.attachShadow({ mode: 'open' }).append(low);", "low.getRootNode().host === top"},
        {"const t = make('template'); t.content.append(low); top.append(t);", "top.querySelector('template').content.firstChild === low"},
        {"const f = make('iframe'); top.append(f); box.append(top); f.contentDocument.body.append(low); f.contentDocument.foo = 1; top.remove();", "top.firstChild.contentDocument === null && low.ownerDocument.foo === 1"},
    };
    for (const auto& [code, ask] : borders)
        for (const char* part : {"top", "low"}) {
            Removed p;
            p.what = std::string(code) + part;
            const std::string build = "const top = track('top', make('div')), low = track('low', make('p', 'text')); top.foo = low.foo = 7; " + std::string(code) + " keep = " + part + ";";
            CHECK(p.after(build, "there()", "top1,low1"));
            CHECK(p.after("const top = refs.top[0].deref(), low = refs.low[0].deref(); log.push(top.foo, low.foo, " + std::string(ask) + ");", "log.join()", "7,7,true"));
            CHECK(p.after("keep = null;", "there()", "top0,low0"));
        }
    // A range that is all that a script has, also one that follows changes of the removed tree
    for (const char* place : {"keep.setStart(low.firstChild, 2); keep.setEnd(top, 1);", "keep.setStart(low, 1); keep.collapse(true);", "const s = top.attachShadow({ mode: 'open' }); s.append(low); keep.selectNodeContents(s);"}) {
        Removed p;
        p.what = place;
        CHECK(p.after(std::string(tree) + "keep = document.createRange(); " + place, "there()", "top1,low1"));
        CHECK(p.after("let root = keep.startContainer; while (root.parentNode || root.host) root = root.parentNode || root.host; root.dispatchEvent(new Event('ping')); log.push(root === refs.top[0].deref(), root.foo, refs.low[0].deref().foo, refs.low[0].deref().textContent);",
                      "log.join()", "ping,true,top,low,text"));
        CHECK(p.after("keep = null;", "there()", "top0,low0"));
    }
    {
        Removed p;
        CHECK(p.after(std::string(tree) + "keep = track('range', document.createRange()); keep.setStart(low.firstChild, 2); keep.setEnd(top, 1);", "there()", "top1,low1,range1"));
        CHECK(p.after("keep.startContainer.insertData(0, 'more '); keep.endContainer.prepend('x');", "[keep.startContainer.data, keep.startOffset, keep.endOffset, keep.toString(), keep.endContainer.foo].join()", "more text,7,2,xt,top"));
        // The end of its text goes, then only the range: the tree stays by a node of its own
        CHECK(p.after("const low = refs.low[0].deref(); low.remove(); keep = [keep.startContainer];", "there() + ',' + keep[0].childNodes.length", "top1,low0,range0,1"));
        CHECK(p.after("keep = null;", "there()", "top0,low0,range0"));
    }
    // A range that only a listener or a property in another removed tree has: it is found after the trees were looked through
    for (const char* hold : {"other.addEventListener('x', handler(r => () => r, r));", "other.range = r;"}) {
        Removed p;
        p.what = hold;
        CHECK(p.after(std::string(tree) + "const other = track('other', make('div')), r = track('range', document.createRange()); other.append(make('b')); r.setStart(low, 1); r.collapse(true); " + hold + " keep = other.firstChild;", "there()", "top1,low1,other1,range1"));
        CHECK(p.after("", "[refs.low[0].deref()?.foo, refs.range[0].deref().startContainer === refs.low[0].deref(), refs.range[0].deref().startOffset].join()", "low,true,1"));
        CHECK(p.after("keep = null;", "there()", "top0,low0,other0,range0"));
    }
    // The content of a template in the page
    Removed p("<template id=t><i>x</i></template>");
    CHECK(p.after("document.getElementById('t').content.firstChild.foo = 9;", "document.getElementById('t').content.firstChild.foo", "9"));
}

// No script has these elements, but something is still going to happen to them
void test_busy_elements_stay() {
    {
        Removed p;
        CHECK(p.after("const i = new Image(); i.onload = i.onerror = () => log.push('image'); i.src = 'data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk+M9QDwADhgGAWjR9awAAAABJRU5ErkJggg=='; churn();", "0", "0"));
        p.ticks();
        CHECK(p.after("", "log.join()", "image"));
    }
    {
        // Scripts of one round: the first removes the second
        Removed p("<script id=a src='data:text/javascript,document.getElementById(\"b\").remove(); churn()'></script><script id=b src='data:text/javascript,log.push(1)'></script>");
        p.eval("(() => { for (const id of ['c', 'd']) { const s = make('script'); s.src = 'data:text/javascript,' + (id === 'c' ? 'document.querySelector(\"script[name=d]\").remove(); churn()' : 'log.push(2)'); s.setAttribute('name', id); s.onload = () => log.push('load ' + id); document.body.append(s); } })(); 0");
        p.ticks();
        CHECK(p.after("", "log.filter(x => x !== 1 && x !== 2).join()", "load c,load d"));
    }
    {
        // document.currentScript, also around one that was written
        Removed p("<script id=a>document.currentScript.remove(); document.write('<script id=b>document.currentScript.remove(); churn(); log.push(document.currentScript && document.currentScript.id)<' + '/script>'); churn(); log.push(document.currentScript && document.currentScript.id)</script>");
        CHECK(p.after("", "log.join()", "b,a"));
    }
    {
        // Links: the first removes the second, which has loaded by then. A frame that is removed while it loads goes
        Removed p;
        CHECK(p.after("for (const id of ['c', 'd']) { const l = make('link'); l.rel = 'stylesheet'; l.href = 'data:text/css,p{color:red}'; l.setAttribute('name', id); l.onload = () => { log.push(id); if (id === 'c') document.querySelector('link[name=d]').remove(); churn(); }; document.head.append(track('link', l)); }", "there()", "link2"));
        p.ticks();
        CHECK(p.after("document.querySelector('link').remove();", "log.join()", "c,d"));
        CHECK(p.after("for (const id of ['e', 'f']) { const f = track('frame', make('iframe')); f.srcdoc = '<p>x</p>'; f.name = id; f.onload = () => { log.push(id); document.querySelector('iframe[name=' + (id === 'e' ? 'f' : 'e') + ']').remove(); churn(); }; box.append(f); }", "there()", "link0,frame2"));
        p.ticks();
        CHECK(p.after("box.textContent = '';", "log.join() + ' ' + there()", "c,d,e link0,frame0"));
    }
    // The same in a frame: a link that the one before it removes, and a handler or script that removes the frame itself
    const std::pair<const char*, const char*> framed[] = {
        {"<link rel=stylesheet href='data:text/css,p{color:red}' onload=\"parent.log.push('c'); document.querySelectorAll('link')[1].remove(); parent.churn()\"><link rel=stylesheet href='data:text/css,p{color:blue}' onload=\"parent.log.push('d')\">", "c,d,frame frame0"},
        {"<link rel=stylesheet href='data:text/css,p{color:red}' onload=\"parent.log.push('c'); const churn = parent.churn; frameElement.remove(); churn()\"><script defer src='data:text/javascript,parent.log.push(1)'><\\/script>", "c frame0"},
        {"<script defer src='data:text/javascript,parent.log.push(1);{const churn=parent.churn;frameElement.remove();churn()}'><\\/script><script defer src='data:text/javascript,parent.log.push(2)'><\\/script>", "1 frame0"},
    };
    for (const auto& [html, want] : framed) {
        Removed p;
        p.what = html;
        CHECK(p.eval("window.churn = churn; (() => { const f = track('frame', make('iframe')); f.onload = () => log.push('frame'); f.srcdoc = `" + std::string(html) + "`; box.append(f); })(); 0") == "0");
        p.ticks(10);
        CHECK(p.after("box.textContent = '';", "log.join() + ' ' + there()", want));
    }
    {
        // Half a second of silence
        Removed p;
        CHECK(p.after("const n = 4000, w = new Uint8Array(44 + n).fill(128), d = new DataView(w.buffer), s = (at, t) => { for (let i = 0; i < 4; i++) w[at + i] = t.charCodeAt(i); };"
                      "s(0, 'RIFF'); d.setUint32(4, 36 + n, true); s(8, 'WAVE'); s(12, 'fmt '); d.setUint32(16, 16, true); d.setUint16(20, 1, true); d.setUint16(22, 1, true); d.setUint32(24, 8000, true); d.setUint32(28, 8000, true); d.setUint16(32, 1, true); d.setUint16(34, 8, true); s(36, 'data'); d.setUint32(40, n, true);"
                      "const a = track('audio', new Audio()); a.addEventListener('ended', () => log.push('ended')); a.src = 'data:audio/wav;base64,' + btoa(String.fromCharCode(...w)); a.play();", "there()", "audio1"));
        p.ticks(60);
        CHECK(p.after("", "log.join() + ' ' + there()", "ended audio0"));
    }
    {
        // An event on its way, a record of an observer, a task that a script queued, a reaction of a custom element
        Removed p;
        CHECK(p.after("const el = track('el', make('div')), low = make('p'); el.append(low); box.append(el); for (const [node, name] of [[low, 'low'], [el, 'el']]) node.addEventListener('go', () => { log.push(name); box.textContent = ''; churn(); });"
                      "low.dispatchEvent(new Event('go', { bubbles: true }));", "log.join() + ' ' + there()", "low,el el0"));
        CHECK(p.after("const el = make('div'); el.foo = 'record'; new MutationObserver(r => log.push(r[0].target.foo)).observe(el, { attributes: true }); el.setAttribute('a', 1); churn();", "0", "0"));
        CHECK(p.after("const el = make('div'); el.foo = 'task'; setTimeout(() => log.push(el.foo), 5);", "0", "0"));
        CHECK(p.after("customElements.define('x-y', class extends HTMLElement { connectedCallback() { this.foo = 'made'; } disconnectedCallback() { churn(); log.push(this.foo + ' gone'); } }); box.append(track('ce', make('x-y'))); box.textContent = '';", "0", "0"));
        p.ticks();
        CHECK(p.after("", "log.slice(2).sort().join() + ' ' + there()", "made gone,record,task el0,ce0"));
    }
    const std::string target = "<div id=t style='width:100px;height:100px;position:absolute;left:0;top:100px'>text</div>";
    {
        // The finger is still down on an element that is gone
        Removed p(target);
        p.eval("(() => { const t = document.getElementById('t'); t.addEventListener('touchstart', handler(t => () => { log.push('start'); t.remove(); }, t), { passive: true }); t.addEventListener('touchmove', () => log.push('move'), { passive: true }); t.addEventListener('touchend', () => log.push('end')); track('t', t); })(); 0");
        p.b.update();
        p.send(EventType::TouchDown, 40, 140);
        p.collect();
        p.ticks(1);
        p.send(EventType::TouchMove, 44, 150);
        p.collect();
        p.send(EventType::TouchUp, 44, 150);
        p.ticks(1);
        CHECK(p.after("", "[...new Set(log)].join() + ' ' + there()", "start,move,end t0"));
    }
    {
        // The element that captured the pointer: the document is told
        Removed p(target);
        p.eval("(() => { const t = document.getElementById('t'); t.addEventListener('pointerdown', handler(t => e => t.setPointerCapture(e.pointerId), t)); document.addEventListener('lostpointercapture', () => log.push('lost')); track('t', t); })(); 0");
        p.b.update();
        p.send(EventType::MouseDown, 40, 140);
        p.send(EventType::MouseMove, 44, 150);
        CHECK(p.after("document.getElementById('t').remove();", "log.join() + ' ' + there()", " t1"));
        p.send(EventType::MouseMove, 48, 160);
        p.send(EventType::MouseUp, 48, 160);
        p.ticks(1);
        CHECK(p.after("", "log.join() + ' ' + there()", "lost t0"));
    }
    {
        // Text that the user selected, or a script: the selection moves to the parent
        Removed p(target);
        p.eval("track('t', document.getElementById('t')); document.addEventListener('selectionchange', () => log.push('change')); 0");
        p.b.update();
        p.send(EventType::MouseDown, 2, 110);
        p.send(EventType::MouseMove, 60, 110);
        p.send(EventType::MouseUp, 60, 110);
        p.ticks(1);
        CHECK(p.after("", "String(getSelection()) + ' ' + there()", "text t1"));
        CHECK(p.after("document.getElementById('t').remove(); log.length = 0;", "const s = getSelection(); [s.anchorNode === document.body, s.isCollapsed, there()].join()", "true,true,t0"));
        CHECK(p.after("const el = track('s', make('p', 'word')); box.append(el); getSelection().selectAllChildren(el); getSelection().extend(el.firstChild, 2);", "there()", "t0,s1"));
        p.ticks(1);
        CHECK(p.after("box.textContent = '';", "log.join() + ' ' + there()", "change t0,s0"));
        // Where it is already: no event
        CHECK(p.after("getSelection().collapse(box, 0);", "getSelection().anchorNode === box", "true"));
        p.ticks(1);
        CHECK(p.after("", "log.join()", "change"));
    }
    {
        // A drag whose source is gone
        Removed p("<div id=t draggable=true style='width:100px;height:100px;position:absolute;left:0;top:100px'>text</div>");
        p.eval("(() => { const t = document.getElementById('t'); t.ondragstart = e => { e.dataTransfer.setData('text/plain', 'x'); log.push('start'); setTimeout(handler(t => () => t.remove(), t), 0); }; t.ondragend = () => log.push('end'); track('t', t); })(); 0");
        p.b.update();
        p.send(EventType::MouseDown, 40, 140);
        p.send(EventType::MouseMove, 40, 150);
        p.send(EventType::MouseMove, 40, 170);
        p.ticks(2);
        p.collect();
        p.send(EventType::MouseMove, 60, 300);
        p.send(EventType::MouseUp, 60, 300);
        p.ticks(1);
        CHECK(p.after("", "log.join() + ' ' + there()", "start,end t0"));
    }
}

} // namespace

void run_removed_tests() {
    test_removed_elements_go();
    test_one_part_keeps_the_tree();
    test_busy_elements_stay();
}
