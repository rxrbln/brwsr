// ResizeObserver and IntersectionObserver; the expected values are those of Chromium
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"

#include <cstdio>
#include <string>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_observer_tests();

using namespace brwsr;

namespace {

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

struct Page {
    Browser b{1000, 800, true};
    explicit Page(const std::string& html = "") {
        b.load_html("<!doctype html><style>body { margin: 0 } #box { position: relative; width: 600px }</style><div id=box></div>" + html, Url::parse("https://observers.test/"));
        b.update();
        eval(R"JS(
            var box = document.getElementById('box'), log = [], shown = [], errors = [], watcher = null;
            var num = v => Math.round(v * 100) / 100, rect = r => r ? [r.x, r.y, r.width, r.height].map(num).join() : 'null';
            var size = s => Array.from(s, b => num(b.inlineSize) + 'x' + num(b.blockSize)).join('+');
            var ro = e => rect(e.contentRect) + ' c' + size(e.contentBoxSize) + ' b' + size(e.borderBoxSize) + ' d' + size(e.devicePixelContentBoxSize);
            var io = e => (e.isIntersecting ? 'Y' : 'N') + num(e.intersectionRatio) + ' ' + rect(e.intersectionRect);
            var at = id => document.getElementById(id), named = f => { try { f(); return 'ok'; } catch (e) { return e.name; } };
            var put = html => { if (watcher) watcher.disconnect(); log = []; box.innerHTML = html; return at('t') || box.firstElementChild; };
            var sized = (html, opts) => { const t = put(html); watcher = new ResizeObserver(l => log.push(l.map(ro).join('/'))); watcher.observe(t, opts); };
            var seen = (html, opts, bounds) => { const t = put(html); watcher = new IntersectionObserver(l => log.push(l.map(e => io(e) + (bounds ? ' root ' + rect(e.rootBounds) : '')).join('/')), opts ? opts() : {}); watcher.observe(t); };
            addEventListener('error', e => { errors.push(e.message); e.preventDefault(); });
        )JS");
    }
    std::string eval(const std::string& js) {
        std::string res, err;
        if (!b.js_engine().eval(js, &res, &err)) res = "error: " + err;
        return res;
    }
    bool expect(const std::string& js, const std::string& want) {
        const std::string got = eval(js);
        if (got != want) std::fprintf(stderr, "  %s\n  got:  %s\n  want: %s\n", js.substr(0, 160).c_str(), got.c_str(), want.c_str());
        return got == want;
    }
    void frames(int n = 2) {
        for (int i = 0; i < n; ++i) {
            b.update();
            b.tick_frame(false, 1.0f / 60.0f);
        }
    }
    // What was observed after the page ran `js`, and after `change`
    bool gives(const std::string& js, const std::string& want, const std::string& change = "") {
        eval(js);
        frames();
        if (!change.empty()) {
            eval(change);
            frames();
        }
        return expect("log.join(' > ')", want);
    }
};

const std::string kPad = "width:100px;height:40px;padding:10px 20px 5px 7px;border:5px solid;";

void test_resize_boxes() {
    Page p;
    const auto sized = [&](const std::string& html, const std::string& want, const std::string& change = "") { return p.gives("sized(`" + html + "`)", want, change); };
    const std::string plain = "7,10,100,40 c100x40 b137x65 d100x40", ten = "0,0,10,10 c10x10 b10x10 d10x10", none = "0,0,0,0 c0x0 b0x0 d0x0";
    CHECK(sized("<div style='" + kPad + "'></div>", plain));
    CHECK(sized("<div style='" + kPad + "box-sizing:border-box'></div>", "7,10,63,15 c63x15 b100x40 d63x15"));
    CHECK(sized("<div style='" + kPad + "'></div>", plain + " > 7,10,120.5,40 c120.5x40 b157.5x65 d121x40", "box.firstChild.style.width = '120.5px'"));
    CHECK(sized("<div style='" + kPad + "'></div>", plain, "box.firstChild.style.padding = '30px'"));
    CHECK(sized("<div style='" + kPad + "transform:scale(2)'></div>", plain));
    CHECK(sized("<div style='" + kPad + "writing-mode:vertical-rl'></div>", "7,10,100,40 c40x100 b65x137 d40x100"));
    CHECK(sized("<img style='" + kPad + "'>", plain));
    // Without a box of its own all is zero, which is told too
    CHECK(sized("<span style='padding:3px'>text</span>", none));
    CHECK(sized("<div style='width:0;height:0'></div>", none));
    CHECK(sized("<div style='display:none;width:10px;height:10px'></div>", none + " > " + ten, "box.firstChild.style.display = 'block'"));
    CHECK(sized("<div style='width:10px;height:10px'></div>", ten + " > " + none, "box.firstChild.style.display = 'none'"));
    CHECK(sized("<div style='width:10px;height:10px'></div>", ten + " > " + none, "box.firstChild.remove()"));
    // The outer <svg> has a box of CSS, what is in it a bounding box
    CHECK(sized("<svg style='" + kPad + "' viewBox='0 0 10 10'></svg>", plain));
    CHECK(sized("<svg width=100 height=100 viewBox='0 0 50 50'><rect id=t x=3 y=4 width=20 height=10 stroke-width=4 stroke=red /></svg>",
                "0,0,20,10 c20x10 b20x10 d20x10 > 0,0,25,10 c25x10 b25x10 d25x10", "at('t').setAttribute('width', 25)"));
    CHECK(sized("<svg width=100 height=100><g id=t transform='translate(9)'><rect x=3 y=4 width=20 height=10 /><circle cx=50 cy=50 r=5 /></g></svg>", "0,0,52,51 c52x51 b52x51 d52x51"));
}

void test_resize_options() {
    Page p;
    for (const auto& [box, want] : {std::pair<std::string, std::string>{"content-box", "1,2"}, {"border-box", "2,3"}, {"device-pixel-content-box", "1,2"}}) {
        p.eval("sized(`<div style='" + kPad + "'></div>`, { box: '" + box + "' })");
        p.frames();
        p.eval("box.firstChild.style.padding = '30px'");
        p.frames();
        p.eval("var first = log.length; box.firstChild.style.height = '50px'");
        p.frames();
        CHECK(p.expect("first + ',' + log.length", want));
    }
    // Again with the same box is nothing new, with another one it is
    p.eval("sized(`<div style='" + kPad + "'></div>`); var t = box.firstChild, counts = []");
    for (const char* js : {"", "watcher.observe(t)", "watcher.observe(t, { box: 'border-box' })", "watcher.unobserve(t); watcher.observe(t)"}) {
        p.eval(js);
        p.frames();
        p.eval("counts.push(log.length)");
    }
    CHECK(p.expect("counts.join()", "1,1,2,3"));
    CHECK(p.expect("[() => new ResizeObserver(() => 1).observe(box, { box: 'x' }), () => new ResizeObserver(() => 1).observe(document), () => new ResizeObserver(() => 1).observe(),"
                   " () => new ResizeObserver(() => 1).unobserve({}), () => ResizeObserver(() => 1)].map(named).join()", "TypeError,TypeError,TypeError,TypeError,TypeError"));
    CHECK(p.expect("typeof ResizeObserver.prototype.takeRecords", "undefined"));
}

// Resize Observer 3.4: changes deeper in the tree are told at once, others in the next frame after an error
void test_resize_loop() {
    Page p;
    const auto run = [&](const std::string& change, const std::string& want) {
        p.eval("put(`<div id=a style='width:100px'><div id=b style='width:50px'><div id=c style='width:20px;height:5px'></div></div></div>`); errors = [];"
               "watcher = new ResizeObserver(l => { for (const e of l) { log.push(e.target.id + e.contentRect.width); (" + change + ")(e); } log.push('|'); }); for (const x of ['a', 'b', 'c']) watcher.observe(at(x))");
        p.frames(6);
        return p.expect("log.join(' ') + ' E' + errors.length", want);
    };
    CHECK(run("() => 1", "a100 b50 c20 | E0"));
    CHECK(run("e => { if (e.target.id === 'a') at('c').style.width = '30px'; }", "a100 b50 c20 | c30 | E0"));
    CHECK(run("e => { if (e.target.id === 'c' && log.length < 9) at('a').style.width = '110px'; }", "a100 b50 c20 | a110 | E1"));
    CHECK(p.expect("errors[0]", "ResizeObserver loop completed with undelivered notifications."));
    CHECK(run("e => { if (e.target.id === 'b' && e.contentRect.width < 53) at('b').style.width = e.contentRect.width + 1 + 'px'; }", "a100 b50 c20 | b51 | b52 | b53 | E2"));
    // Observers in the order in which they were made, targets in that of observe()
    p.eval("put(`<div id=a><div id=b><div id=c style='height:5px'></div></div></div>`); var p1 = new ResizeObserver(l => log.push('p' + l.map(e => e.target.id).join(''))), q = new ResizeObserver(l => log.push('q' + l.map(e => e.target.id).join('')));"
           "q.observe(at('c')); q.observe(at('a')); p1.observe(at('b')); p1.observe(at('a'))");
    p.frames();
    CHECK(p.expect("p1.disconnect(); q.disconnect(); log.join()", "pba,qca"));
    p.eval("put('<div style=\"width:9px;height:9px\"></div>'); var i = new IntersectionObserver(() => log.push('io')), o = new ResizeObserver(() => log.push('ro')); i.observe(box.firstChild); o.observe(box.firstChild);"
           "Promise.resolve().then(() => log.push('micro')); requestAnimationFrame(() => log.push('raf'))");
    p.frames();
    CHECK(p.expect("i.disconnect(); o.disconnect(); log.join()", "micro,raf,ro,io"));
    // One that throws does not keep the others from being called
    p.eval("put('<div style=\"width:9px;height:9px\"></div>'); errors = []; var all = [1, 2].map(n => new ResizeObserver(() => { log.push(n); throw Error('thrown ' + n); })); for (const o of all) o.observe(box.firstChild)");
    p.frames();
    CHECK(p.expect("for (const o of all) o.disconnect(); log.join() + ' ' + errors.length", "1,2 2"));
}

std::string scroller(const std::string& style, const std::string& inner) { return "<div id=s style='width:100px;height:100px;scrollbar-width:none;" + style + "'>" + inner + "</div>"; }
std::string tall(int top, const std::string& more = "") {
    return "<div id=t style='margin-top:" + std::to_string(top) + "px;width:50px;height:40px;" + more + "'></div><div style='height:400px'></div>";
}

// Intersection Observer 3.2.7: all that clips the target on the way to the root does count
void test_intersection_clips() {
    Page p;
    const auto seen = [&](const std::string& html, const std::string& want, const std::string& change = "", const std::string& opts = "null") {
        return p.gives("seen(`" + html + "`, " + opts + ")", want, change);
    };
    const std::string out = "N0 0,0,0,0", aside = "<div id=t style='position:absolute;left:200px;top:0;width:50px;height:40px'></div>";
    CHECK(seen(scroller("overflow:auto", tall(150)), out + " > Y1 0,50,50,40", "at('s').scrollTop = 100"));
    CHECK(seen(scroller("overflow:hidden", tall(80)), "Y0.5 0,80,50,20"));
    CHECK(seen(scroller("", tall(150)), "Y1 0,150,50,40"));
    CHECK(seen(scroller("overflow-x:clip", "<div id=t style='margin-left:80px;margin-top:150px;width:50px;height:40px'></div>"), "Y0.4 80,150,20,40"));
    CHECK(seen(scroller("clip-path:inset(0 0 50px 0)", tall(30)), "Y1 0,30,50,40"));
    CHECK(seen(scroller("overflow:hidden;border:10px solid;padding:10px", tall(90)), "Y0.5 20,110,50,20"));
    CHECK(seen(scroller("overflow:auto", "<div style='overflow:hidden;width:60px;height:60px;margin-top:20px'>" + tall(30, "margin-left:30px") + "</div>"), "Y0.45 30,50,30,30"));
    // Only those that contain it
    CHECK(seen(scroller("overflow:hidden", aside), "Y1 200,0,50,40"));
    CHECK(seen(scroller("overflow:hidden;position:relative", aside), out));
    CHECK(seen(scroller("overflow:hidden;position:relative", "<div id=t style='position:fixed;left:200px;top:0;width:50px;height:40px'></div>"), "Y1 200,0,50,40"));
    CHECK(seen(scroller("overflow:hidden;transform:translate(0)", "<div id=t style='position:fixed;left:200px;top:0;width:50px;height:40px'></div>"), out));
    // The margin is one of the root alone; edges that touch do meet
    CHECK(seen(scroller("overflow:auto", tall(120)), out, "", "() => ({ rootMargin: '50px' })"));
    CHECK(seen(scroller("overflow:auto", tall(100)), "Y0 0,100,50,0"));
    CHECK(seen(scroller("overflow:hidden;transform:scale(.5);transform-origin:0 0", tall(80)), "Y0.5 0,40,25,10"));
    CHECK(seen("<div id=t style='overflow:hidden;width:50px;height:40px'><p style='height:300px'></p></div>", "Y1 0,0,50,40"));
    CHECK(seen("<div id=t></div>", "Y1 0,0,600,0"));
    // A slotted element is where its slot is; the overflow of <body> is that of the viewport
    p.eval("seen(`<div id=h><div id=t style='width:50px;height:40px'></div></div>`); at('h').attachShadow({ mode: 'open' }).innerHTML = `<div style='overflow:hidden;width:20px;height:40px'><slot></slot></div>`");
    p.frames();
    CHECK(p.expect("log.join()", "Y0.4 0,0,20,40"));
    p.eval("document.body.style.cssText = 'overflow-x:hidden;width:10px'");
    CHECK(seen("<div id=t style='width:50px;height:40px'></div>", "Y1 0,0,50,40"));
    p.eval("document.documentElement.style.overflowX = 'hidden'"); // now <body> keeps its own
    CHECK(seen("<div id=t style='width:50px;height:40px'></div>", "Y0.2 0,0,10,40"));
    p.eval("document.body.style.cssText = document.documentElement.style.cssText = ''");
    CHECK(seen("<div style='overflow:hidden;width:100px;height:100px'><span style='position:relative'>" + aside + "</span></div>", out));
    CHECK(seen(scroller("overflow:hidden;filter:blur(0)", "<div id=t style='position:fixed;left:200px;top:0;width:50px;height:40px'></div>"), out));
    CHECK(seen("<div id=t style='display:none'></div>", out + " > Y1 0,0,600,10", "at('t').style.cssText = 'height:10px'"));
    CHECK(seen("<div id=t style='height:10px'></div>", "Y1 0,0,600,10 > " + out, "at('t').remove()"));
}

void test_intersection_roots() {
    Page p;
    const auto seen = [&](const std::string& html, const std::string& opts, const std::string& want) { return p.gives("seen(`" + html + "`, () => (" + opts + "), 1)", want); };
    const std::string nothing = "N0 0,0,0,0 root 0,0,0,0", target = "<div id=t style='width:50px;height:40px'></div>";
    CHECK(seen(scroller("overflow:auto;border:10px solid;padding:10px", tall(95)), "{ root: at('s') }", "Y0.38 20,115,50,15 root 10,10,120,120")); // the padding box
    CHECK(seen(scroller("border:10px solid;padding:10px", tall(95)), "{ root: at('s') }", "Y0.63 20,115,50,25 root 0,0,140,140")); // does not clip: the border box
    CHECK(seen(scroller("overflow:auto;border:10px solid", tall(120)), "{ root: at('s'), rootMargin: '10px 20px 50px -30px' }", "Y0.3 40,130,20,30 root 40,0,90,160"));
    CHECK(seen(scroller("overflow:auto", tall(120)), "{ root: at('s'), rootMargin: '50%' }", "Y0.75 0,120,50,30 root -50,-50,200,200"));
    CHECK(seen(scroller("overflow:auto", "<div style='overflow:hidden;width:60px;height:60px'>" + tall(50) + "</div>"), "{ root: at('s') }", "Y0.25 0,50,50,10 root 0,0,100,100"));
    CHECK(seen(scroller("overflow:hidden;height:20px", "<div style='height:60px'></div><div id=r style='overflow:auto;scrollbar-width:none;width:80px;height:80px'>" + tall(10) + "</div>"), "{ root: at('r') }",
               "Y1 0,70,50,40 root 0,60,80,80")); // what is around the root does not matter
    // Not below the root, or not contained by it
    CHECK(seen(target + "<div id=s style='width:60px;height:60px'></div>", "{ root: at('s') }", nothing));
    CHECK(seen(target, "{ root: at('t') }", nothing));
    CHECK(seen(scroller("overflow:auto", "<div id=t style='position:fixed;left:20px;top:0;width:50px;height:40px'></div>"), "{ root: at('s') }", nothing));
    CHECK(p.gives("seen(`" + target + "`, () => ({ root: document }))", "Y1 0,0,50,40"));
    // Pixels are rounded down, a percentage is cut off when its size is known
    CHECK(seen(scroller("", target), "{ root: at('s'), rootMargin: '-2.5px -3.5% 0px 0px' }", "Y0.93 0,3,50,37 root 0,3,97,97"));
}

void test_intersection_thresholds() {
    Page p;
    const auto steps = [&](const std::string& opts, int height, std::initializer_list<int> tops, const std::string& want) {
        p.eval("seen(`" + scroller("overflow:auto", "<div id=t style='margin-top:100px;height:" + std::to_string(height) + "px;margin-bottom:300px'></div>") + "`, () => (" + opts + "))");
        p.frames();
        for (const int top : tops) {
            p.eval("at('s').scrollTop = " + std::to_string(top));
            p.frames();
        }
        return p.expect("log.join(' > ')", want);
    };
    // Called for another threshold only, not for each other ratio
    CHECK(steps("{}", 200, {0, 10, 30, 60, 100, 250, 290, 400}, "Y0 0,100,100,0 > N0 0,0,0,0"));
    CHECK(steps("{ threshold: [0.5, 0, 0.25] }", 200, {10, 30, 50, 60, 100, 180, 260, 350}, "Y0 0,100,100,0 > Y0.25 0,50,100,50 > Y0.5 0,0,100,100 > Y0.2 0,0,100,40 > N0 0,0,0,0"));
    CHECK(steps("{ threshold: 1 }", 40, {20, 39, 40, 60, 110, 300}, "N0 0,100,100,0 > Y1 0,60,100,40 > N0.75 0,0,100,30"));

    CHECK(p.expect("[{ threshold: 2 }, { threshold: [-1] }, { threshold: NaN }, { threshold: 'x' }, { rootMargin: '5' }, { rootMargin: '1em' }, { rootMargin: '1px 2px 3px 4px 5px' }, { root: {} }, { root: null }, { rootMargin: '' }]"
                   ".map(o => named(() => new IntersectionObserver(() => 1, o))).join()", "RangeError,RangeError,TypeError,TypeError,SyntaxError,SyntaxError,SyntaxError,TypeError,ok,ok"));
    CHECK(p.expect("[() => new IntersectionObserver(() => 1).observe(document), () => new IntersectionObserver(() => 1).observe()].map(named).join()", "TypeError,TypeError"));
    CHECK(p.expect("[undefined, { rootMargin: '1px 2%' }, { root: document }, { rootMargin: ' 1px  2px 3px ' }, { threshold: [] }, { threshold: [1, 0.5], rootMargin: '-5px 1px 2.5px' }, { rootMargin: '-2.5px 2.5% 0.9px 1.2px' }]"
                   ".map(o => { const i = new IntersectionObserver(() => 1, o); return i.rootMargin + ' ' + i.thresholds.join('/') + ' ' + (i.root && i.root.nodeName); }).join('; ')",
                   "0px 0px 0px 0px 0 null; 1px 2% 1px 2% 0 null; 0px 0px 0px 0px 0 #document; 1px 2px 3px 2px 0 null; 0px 0px 0px 0px 0 null; -5px 1px 2px 1px 0.5/1 null; -3px 2% 0px 1px 0 null"));
    // Records that were taken are not delivered
    p.eval("put('<div id=x style=\"height:10px\"></div><div id=y style=\"height:10px\"></div>'); var i2;"
           "var i1 = new IntersectionObserver(l => { const r = i2.takeRecords(); log.push('1:' + l.length, 'taken ' + r.length + ' ' + r[0].target.id); }); i2 = new IntersectionObserver(l => log.push('2:' + l.length));"
           "i1.observe(at('x')); i2.observe(at('y')); i2.observe(at('x')); log.push(i1.takeRecords().length)");
    p.frames();
    CHECK(p.expect("i1.disconnect(); i2.disconnect(); log.join()", "0,1:1,taken 2 y"));
}

// Without a root of its own it is the viewport of the page also for frames, which clip what is in them
void test_intersection_frames() {
    Page p("<div id=s style='width:200px;height:150px;overflow:auto;scrollbar-width:none'><div style='height:60px'></div><iframe id=f style='border:5px solid;width:150px;height:100px;display:block' "
           "srcdoc=\"<body style='margin:0'><div style='height:80px'></div><div id=u style='width:50px;height:40px'></div><div style='height:500px'></div>\"></iframe><div style='height:300px'></div></div>");
    p.frames();
    p.eval("var d = at('f').contentDocument, W = at('f').contentWindow, made = (w, n, opts) => { const o = new w.IntersectionObserver(l => log.push(n + ' ' + l.map(io).join('/')), { threshold: [0, 0.25, 0.5, 0.75, 1], ...opts }); o.observe(d.getElementById('u')); return o; };"
           "var all = [made(window, 'outer'), made(W, 'inner'), made(W, 'doc', { root: d }), made(window, 'elem', { root: at('s') })]");
    p.frames();
    CHECK(p.expect("log.splice(0).sort().join('; ')", "doc Y0.5 0,80,50,20; elem N0 0,0,0,0; inner Y0.13 0,80,50,5; outer Y0.13 0,80,50,5"));
    p.eval("at('s').scrollTop = 30");
    p.frames();
    CHECK(p.expect("log.splice(0).sort().join('; ')", "inner Y0.5 0,80,50,20; outer Y0.5 0,80,50,20"));
    p.eval("W.scrollTo(0, 60)");
    p.frames();
    CHECK(p.expect("log.splice(0).sort().join('; ')", "doc Y1 0,20,50,40; inner Y1 0,20,50,40; outer Y1 0,20,50,40"));
}

// Observers look again only after a change, and do not keep a page from being idle
void test_observers_rest() {
    Page p;
    p.eval("seen(`" + scroller("overflow:auto", tall(150)) + "`); var r = new ResizeObserver(() => log.push('size')); r.observe(at('s'))");
    p.frames(4);
    CHECK(!p.b.js_engine().has_pending_work());
    CHECK(p.expect("log.join()", "size,N0 0,0,0,0"));
    p.eval("at('s').style.width = '90px'");
    p.frames(4);
    CHECK(!p.b.js_engine().has_pending_work());
    CHECK(p.expect("log.join()", "size,N0 0,0,0,0,size"));
}

// As Chromium
void test_observer_arguments() {
    Page p;
    p.eval("const e = f => { try { return String(f()); } catch (x) { return x.name + ': ' + x.message; } }, d = document.createElement('div'), made = C => new window[C](() => {});"
           "var M = [[], [null, {childList: true}], [{}, {childList: true}], [d], [d, null], [d, 1], [d, {}], [d, {subtree: true}], [d, {attributes: false, attributeOldValue: true}], [d, {attributes: false, attributeFilter: ['a']}],"
           "[d, {attributeFilter: []}], [d, {attributeFilter: 1}], [d, {attributeOldValue: true}], [d, {characterData: false, characterDataOldValue: true}], [d, {characterDataOldValue: true}], [d, {characterData: true}],"
           "[window, {childList: true}], [document, {childList: true}]].map(a => e(() => made('MutationObserver').observe(...a)).replace(/^TypeError: Failed to execute 'observe' on 'MutationObserver':/, '!'));"
           "var R = [() => new ResizeObserver(), () => new ResizeObserver(1), () => made('ResizeObserver').observe(), () => made('ResizeObserver').observe(d, {box: 'x'}), () => new IntersectionObserver(d => {}, {threshold: 'x'}), () => new IntersectionObserver(d => {}, {root: {}})].map(e)");
    CHECK(p.expect("M.join('|')", "! 1 argument required, but only 0 present.|"
                    "! parameter 1 is not of type 'Node'.|"
                    "! parameter 1 is not of type 'Node'.|"
                    "! The options object must set at least one of 'attributes', 'characterData', or 'childList' to true.|"
                    "! The options object must set at least one of 'attributes', 'characterData', or 'childList' to true.|"
                    "! The provided value is not of type 'MutationObserverInit'.|"
                    "! The options object must set at least one of 'attributes', 'characterData', or 'childList' to true.|"
                    "! The options object must set at least one of 'attributes', 'characterData', or 'childList' to true.|"
                    "! The options object may only set 'attributeOldValue' to true when 'attributes' is true or not present.|"
                    "! The options object may only set 'attributeFilter' when 'attributes' is true or not present.|"
                    "undefined|"
                    "! Failed to read the 'attributeFilter' property from 'MutationObserverInit': The provided value cannot be converted to a sequence.|"
                    "undefined|"
                    "! The options object may only set 'characterDataOldValue' to true when 'characterData' is true or not present.|"
                    "undefined|"
                    "undefined|"
                    "! parameter 1 is not of type 'Node'.|"
                    "undefined"));
    CHECK(p.expect("R.join('|')", "TypeError: Failed to construct 'ResizeObserver': 1 argument required, but only 0 present.|"
                    "TypeError: Failed to construct 'ResizeObserver': parameter 1 is not of type 'Function'.|"
                    "TypeError: Failed to execute 'observe' on 'ResizeObserver': 1 argument required, but only 0 present.|"
                    "TypeError: Failed to execute 'observe' on 'ResizeObserver': Failed to read the 'box' property from 'ResizeObserverOptions': The provided value 'x' is not a valid enum value of type ResizeObserverBoxOptions.|"
                    "TypeError: Failed to construct 'IntersectionObserver': Failed to read the 'threshold' property from 'IntersectionObserverInit': The provided double value is non-finite.|"
                    "TypeError: Failed to construct 'IntersectionObserver': Failed to read the 'root' property from 'IntersectionObserverInit': The provided value is not of type '(Document or Element)'."));
}

} // namespace

void run_observer_tests() {
    test_observer_arguments();
    test_resize_boxes();
    test_resize_options();
    test_resize_loop();
    test_intersection_clips();
    test_intersection_roots();
    test_intersection_thresholds();
    test_intersection_frames();
    test_observers_rest();
}
