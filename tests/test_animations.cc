// CSS animations and transitions of whole pages: values, sizes, events
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"

#include "file_server.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unistd.h>
#include <vector>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_animation_tests();

using namespace brwsr;

namespace {

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

bool near(float a, float b, float by = 0.01f) {
    if (std::fabs(a - b) <= by) return true;
    std::fprintf(stderr, "  got: %g, want: %g\n", static_cast<double>(a), static_cast<double>(b));
    return false;
}

struct Animated {
    Browser b{400, 300, true};
    explicit Animated(const std::string& html) {
        b.load_html("<!doctype html><script>var log = []; for (const n of ['animationstart', 'animationiteration', 'animationend', 'animationcancel', 'transitionrun', 'transitionstart', 'transitionend', 'transitioncancel'])"
                    "document.addEventListener(n, e => log.push(e.type.replace('animation', 'a-').replace('transition', 't-') + ' ' + e.target.id + ' ' + (e.animationName || e.propertyName) + ' ' + e.elapsedTime));</script>" + html,
                    Url::parse("https://anim.test/"));
        b.update();
    }
    std::string eval(const std::string& js) {
        std::string res, err;
        if (!b.js_engine().eval(js, &res, &err)) res = "error: " + err;
        b.update();
        return res;
    }
    void run(double seconds) {
        for (int n = static_cast<int>(std::lround(seconds / 0.01)); n > 0; --n) { b.tick_frame(false, 0.01f); b.update(); }
    }
    std::string css(const char* id, const char* prop) { return eval("getComputedStyle(document.getElementById('" + std::string(id) + "'))['" + prop + "']"); }
    float number(const char* id, const char* prop) { return static_cast<float>(std::atof(css(id, prop).c_str())); }
    bool expect(const std::string& got, const std::string& want) {
        if (got != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", got.c_str(), want.c_str());
        return got == want;
    }
    std::string take() { return eval("var l = log.join(', '); log.length = 0; l"); }
};

// Each animation counts from its own start
void test_animation_start_times() {
    Animated p("<style>@keyframes grow { from { opacity: 0 } to { opacity: 1 } } .g { animation: grow 1s linear }</style><div id=a class=g>a</div><div id=c style='opacity: .5'>c</div>");
    p.run(0.5);
    CHECK(near(p.number("a", "opacity"), 0.5f, 0.03f));
    p.eval("c.className = 'g'");
    p.run(0.25);
    CHECK(near(p.number("a", "opacity"), 0.75f, 0.03f) && near(p.number("c", "opacity"), 0.25f, 0.03f));
    p.run(0.85); // the end: the style of the element counts again
    CHECK(near(p.number("a", "opacity"), 1.0f) && near(p.number("c", "opacity"), 0.5f));
    CHECK(p.expect(p.take(), "a-start a grow 0, a-start c grow 0, a-end a grow 1, a-end c grow 1"));
    // The class goes away and comes back: from the start
    p.eval("c.className = ''; c.offsetWidth; c.className = 'g'");
    p.run(0.3);
    p.eval("c.className = ''");
    p.run(0.02);
    CHECK(p.expect(p.eval("log.map(l => l.split(' ')[0]).join()"), "a-start,a-cancel") && near(p.number("c", "opacity"), 0.5f));
}

void test_animation_properties() {
    Animated p("<style>@keyframes x { from { opacity: 0 } to { opacity: .8 } } @keyframes y { 50% { width: 50% } } @keyframes z { to { transform: translate(-50%, 10px) } }"
               "#a { animation: x .4s .2s linear reverse both } #b { animation: x .2s linear 3 alternate forwards, y 1s linear infinite; width: 100px; height: 10px }"
               "#c { animation: z 1s linear; width: 100px } #d { animation: x 1s linear paused } #n { animation: nothing 1s }</style>"
               "<div id=a>a</div><div style='width: 300px'><div id=b>b</div></div><div id=c>c</div><div id=d>d</div><div id=n>n</div>");
    CHECK(near(p.number("a", "opacity"), 0.8f) && near(p.number("d", "opacity"), 0.0f)); // fill backwards, paused at 0
    p.run(0.4);
    CHECK(near(p.number("a", "opacity"), 0.4f, 0.03f) && near(p.number("b", "opacity"), 0.0f, 0.05f) && near(p.number("b", "width"), 140.0f, 2.0f));
    CHECK(p.expect(p.eval("getComputedStyle(c).transform.slice(7, -1).split(',').map(v => Math.round(v)).join()"), "1,0,0,1,-20,4"));
    p.run(0.3);
    CHECK(near(p.number("a", "opacity"), 0.0f) && near(p.number("b", "opacity"), 0.8f) && near(p.number("d", "opacity"), 0.0f));
    CHECK(p.expect(p.eval("log.filter(l => !/ [cd] | y /.test(l)).join(', ')"), "a-start b x 0, a-start a x 0, a-iteration b x 0.2, a-iteration b x 0.4, a-end a x 0.4, a-end b x 0.6"));
    CHECK(p.expect(p.eval("[b.offsetWidth > 100, d.getAttribute('style')].join()"), "true,"));
    p.eval("d.style.animationPlayState = 'running'");
    p.run(0.5);
    CHECK(near(p.number("d", "opacity"), 0.4f, 0.03f));
    p.run(0.05);
    CHECK(p.expect(p.css("c", "transform"), "none"));
    CHECK(p.expect(p.css("b", "animationName") + "|" + p.css("a", "animationDuration") + "|" + p.css("a", "animationDirection") + "|" + p.css("n", "animationFillMode") + "|" + p.css("c", "transitionProperty") + "|" + p.css("b", "animationIterationCount") + "|" + p.css("a", "animationTimingFunction"),
                   "x, y|0.4s|reverse|none|all|3, infinite|linear"));
}

// Turning, scaling and fading keep the layout, and look as with a new one
void test_effects_keep_layout() {
    Animated p("<style>div { width: 40px; height: 20px; margin: 20px; background: #00f } @keyframes turn { from { rotate: 10deg } to { rotate: 300deg } } @keyframes pulse { from { transform: translateX(20px) scale(.5); opacity: .2 } to { transform: scale(1.5) } }"
               "@keyframes slide { to { transform: translateX(80px) } } .t { scale: 1.1; transition: scale 1s linear } .u { scale: 1.9 }</style>"
               "<div style='animation: turn 1s linear infinite'><b>a</b></div><div style='animation: pulse 1s linear infinite'>b</div><div id=t class=t>c</div><div id=s>d</div>");
    auto picture = [&] {
        p.b.render_software();
        const auto& sw = p.b.software_renderer();
        return std::vector<uint8_t>(sw.pixels(), sw.pixels() + static_cast<size_t>(sw.width()) * sw.height() * 4u);
    };
    p.eval("t.className = 't u'");
    p.run(0.02);
    std::vector<uint8_t> last = picture();
    for (int i = 0; i < 5; ++i) {
        const LayoutBox* layout = p.b.layout_root(); // a new one is made before the old one goes
        p.run(0.01);
        CHECK(p.b.layout_root() == layout);
    }
    p.run(0.1);
    const std::vector<uint8_t> kept = picture();
    CHECK(kept != last);
    const_cast<Document*>(p.b.document())->dirty_layout = true;
    p.b.update();
    CHECK(kept == picture());
    p.eval("s.style.animation = 'slide 1s linear'");
    p.run(0.5);
    CHECK(near(static_cast<float>(std::atof(p.eval("s.getBoundingClientRect().left").c_str())), 28.0f + 40.0f, 2.0f));
}

// What is only moved keeps the layout too: rectangles, hits, observers and the size of the page are those of a new one
void test_moves_keep_layout() {
    Animated p("<style>body { margin: 0; height: 1000px } div { width: 40px; height: 20px } @keyframes slide { from { transform: translate(0) } to { transform: translate(80px, 6400px) } }"
               "@keyframes drop { from { translate: 0 0; opacity: .5 } to { translate: 0 400%; opacity: 1 } } @keyframes grow { from { transform: translateX(16px) scale(2) } to { transform: translateX(16px) scale(1) } }"
               "#a { animation: slide 1s steps(8) both } #b { animation: drop 1s steps(8) both; background: #0f0 } #c { animation: grow .25s steps(2) both; background: #f00 }"
               "#e { translate: 0 0; background: #00f; transition: translate .4s steps(4), background-color .4s steps(4) } #e.o { translate: 160px 0; background: #ff0 } #w { width: 300px; height: 40px; overflow: hidden }</style>"
               "<div id=a>a<div id=b>b<i id=f style='position: absolute; left: 200px'>f</i></div></div><div id=c>c</div><div id=w><div id=e>e</div></div>");
    p.eval("var seen = []; new IntersectionObserver(l => l.forEach(x => seen.push(x.isIntersecting))).observe(b)");
    const std::string places = "[a, b, c, e, f].map(x => { const r = x.getBoundingClientRect(); return [r.left, r.top, r.width, r.height].map(Math.round) }).join(' ')"
                               " + ' ' + document.elementFromPoint(e.getBoundingClientRect().left + 5, e.getBoundingClientRect().top + 5).id";
    p.run(0.02);
    p.eval("e.className = 'o'");
    p.run(0.02);
    const LayoutBox* layout = p.b.layout_root();
    std::string last = p.eval(places);
    for (int i = 0; i < 4; ++i) {
        p.run(0.13);
        CHECK(p.b.layout_root() == layout);
        const std::string kept = p.eval(places);
        const float height = layout->scroll_h, bottom = layout->visual_bounds.h;
        CHECK(kept != last && height > 800.0f);
        last = kept;
        p.b.render_software();
        const auto& sw = p.b.software_renderer();
        const size_t bytes = static_cast<size_t>(sw.width()) * sw.height() * 4u;
        const std::vector<uint8_t> picture(sw.pixels(), sw.pixels() + bytes);
        const_cast<Document*>(p.b.document())->dirty_layout = true;
        p.b.update();
        layout = p.b.layout_root();
        CHECK(p.expect(p.eval(places), kept) && layout->scroll_h == height && layout->visual_bounds.h == bottom);
        p.b.render_software();
        CHECK(std::equal(picture.begin(), picture.end(), sw.pixels()));
    }
    p.run(0.7);
    CHECK(p.b.layout_root() == layout && p.expect(p.eval("seen.join()"), "true,false") && near(layout->scroll_h, 6520.0f, 10.0f));
}

// Heights and other sizes change over time, and menus wait for the end
void test_size_transitions() {
    Animated p("<style>#m { height: 0; overflow: hidden; transition: height .4s linear, margin-left .2s linear .1s; width: 100px } #m.o { height: 100px; margin-left: 50% }"
               "#k { max-height: 10px; transition: all .15s linear } #auto { height: auto; transition: height 1s }</style><div style='width: 200px'><div id=m>m</div></div><p id=k>k</p><p id=auto>x</p>");
    p.eval("m.className = 'o'; k.style.maxHeight = '30px'; document.getElementById('auto').style.height = '50px'");
    p.run(0.2);
    CHECK(near(static_cast<float>(std::atof(p.eval("m.getBoundingClientRect().height").c_str())), 50.0f, 3.0f));
    CHECK(p.b.active_transition_count() == 1 && near(p.number("k", "maxHeight"), 30.0f) && near(static_cast<float>(std::atof(p.eval("m.getBoundingClientRect().left - m.parentNode.getBoundingClientRect().left").c_str())), 50.0f, 6.0f));
    p.run(0.25);
    CHECK(p.expect(p.take(), "t-run m height 0, t-run m margin-left 0, t-run k max-height 0, t-start m height 0, t-start k max-height 0, t-start m margin-left 0, t-end k max-height 0.15, t-end m margin-left 0.2, t-end m height 0.4"));
    CHECK(p.expect(p.eval("m.offsetHeight"), "100") && p.b.active_transition_count() == 0);
    // Turned around on the way: back in the time that it took
    p.eval("m.className = ''");
    p.run(0.1);
    p.eval("m.className = 'o'");
    p.run(0.12);
    CHECK(p.expect(p.eval("m.offsetHeight + ' ' + log.filter(l => / height/.test(l)).join(', ')"),
                   "100 t-run m height 0, t-start m height 0, t-cancel m height 0.1, t-run m height 0, t-start m height 0, t-end m height 0.1"));
}

// Descendants see an animated value that they inherit
void test_inherited_effects() {
    Animated p("<style>@keyframes s { from { visibility: hidden; font-size: 10px } to { visibility: visible; font-size: 30px } } #o { animation: s 1s linear both } #t { visibility: hidden; transition: visibility 0s .3s }</style>"
               "<div id=o><p id=i style='font-size: 2em'>x</p></div><div id=t><b id=u>y</b></div>");
    CHECK(p.expect(p.css("i", "visibility"), "hidden") && near(p.number("i", "fontSize"), 20.0f, 0.5f));
    p.run(0.5);
    CHECK(p.expect(p.css("i", "visibility"), "visible") && near(p.number("i", "fontSize"), 40.0f, 1.5f));
    p.eval("t.style.visibility = 'visible'");
    p.run(0.2);
    CHECK(p.expect(p.css("u", "visibility"), "hidden"));
    p.run(0.2);
    CHECK(p.expect(p.css("u", "visibility"), "visible"));
}

// A page hides its loader when the fade-in is over
void test_loader_goes_away() {
    Animated p("<style>@keyframes fade { from { opacity: 1 } to { opacity: 0 } } #page[loaded] > * { animation: fade .5s ease-in-out .5s reverse both }</style>"
               "<div id=page><div id=first>x</div><div id=loader>l</div></div><script>first.addEventListener('animationend', () => { loader.style.visibility = 'hidden'; }); requestAnimationFrame(() => page.setAttribute('loaded', ''));</script>");
    p.run(0.8);
    CHECK(p.expect(p.css("loader", "visibility"), "visible"));
    p.run(0.4);
    CHECK(p.expect(p.css("loader", "visibility"), "hidden") && near(p.number("first", "opacity"), 1.0f));
}

// Web Animations 1: what animate() shows, its times, events and promises. The values are those of Chromium.
void test_script_animations() {
    Animated p("<style>body { margin: 0 } #d { width: 50px; height: 20px }</style><div id=d></div><div id=e></div><script>var ev = [];"
               "const op = () => (+getComputedStyle(d).opacity).toFixed(2), paused = (k, o) => { const a = d.animate(k, o); a.pause(); return a; }</script>");
    auto is = [&](const char* js, const char* want) { return p.expect(p.eval(js), want); };
    CHECK(is("a = d.animate({opacity: [0, 0]}, {duration: 0, fill: 'forwards'}); r = [op(), d.getAnimations().length, a.playState, a.currentTime, a.replaceState]; a.cancel(); r + ' ' + [op(), a.playState, a.currentTime, d.getAnimations().length]",
             "0.00,1,finished,0,active 1.00,idle,,0"));
    CHECK(is("a = paused([{opacity: 0}, {opacity: 1}], {duration: 1000}); a.currentTime = 250; r = [op(), a.playState, a.effect.getComputedTiming().progress, a.effect.getComputedTiming().endTime]; a.playbackRate = 2; r.push(a.currentTime);"
             "a.finish(); r.push(op(), a.playState, a.currentTime, d.getAnimations().length); r + ''", "0.25,paused,0.25,1000,250,1.00,finished,1000,0"));
    CHECK(is("a = paused([{opacity: 0}, {opacity: .5, offset: .25}, {opacity: 1}], {duration: 100, iterations: 3, direction: 'alternate', delay: 50, fill: 'both'});"
             "r = [0, 50, 75, 160, 175, 260, 350, 500].map(x => { a.currentTime = x; return op() + '/' + a.effect.getComputedTiming().currentIteration; }).join(' '); a.cancel(); r",
             "0.00/0 0.00/0 0.50/0 0.93/1 0.83/1 0.20/2 1.00/2 1.00/2"));
    CHECK(is("a = paused({opacity: [0, 1], easing: 'steps(2)'}, {duration: 100, easing: 'cubic-bezier(0, 0, 1, 1)'}); a.currentTime = 60; r = op(); a.cancel(); r", "0.50"));
    CHECK(is("a = paused({width: ['0px', '100px']}, {duration: 100, easing: 'cubic-bezier(.3, 2, .6, 2)'}); a.currentTime = 60; r = parseFloat(getComputedStyle(d).width).toFixed(0); a.cancel(); r", "165"));
    CHECK(is("['none', 'forwards', 'backwards', 'both'].map(fill => { a = paused({opacity: [.1, .7]}, {duration: 100, fill}); a.playbackRate = -1;"
             "r = [-10, 0, 50, 100, 110].map(t => { a.currentTime = t; return op() + '/' + a.effect.getComputedTiming().progress; }); a.cancel(); return r; }).join(' ')",
             "1.00/null,1.00/null,0.40/0.5,0.70/1,1.00/null 1.00/null,1.00/null,0.40/0.5,0.70/1,0.70/1 0.10/0,0.10/0,0.40/0.5,0.70/1,1.00/null 0.10/0,0.10/0,0.40/0.5,0.70/1,0.70/1"));
    CHECK(is("a = paused({opacity: 0}, 100); a.currentTime = 50; r = op() + a.effect.getKeyframes()[0].computedOffset; a.cancel(); r", "0.501"));
    CHECK(is("new KeyframeEffect(d, [{left: '1px'}, {left: '2px', marginTop: '3px'}, {left: '4px', offset: .9, easing: 'ease'}, {left: '5px'}], 5).getKeyframes().map(k => [k.offset, k.computedOffset, k.easing, k.left, k.marginTop]).join(' ')",
             ",0,linear,1px, ,0.45,linear,2px,3px 0.9,0.9,ease,4px, ,1,linear,5px,"));
    CHECK(is("new KeyframeEffect(d, {left: ['1px', '2px', '3px'], opacity: [0, 1], offset: [0, .2]}, 5).getKeyframes().map(k => [k.computedOffset, k.left, k.opacity]).join(' ')", "0,1px,0 0.2,2px, 1,3px,1"));
    CHECK(is("[() => d.animate([{offset: 2}], 1), () => d.animate([{offset: .5}, {offset: .2}], 1), () => d.animate(null, -1), () => d.animate(null, {iterations: -1}),"
             "() => { a = d.animate([], {duration: 1, iterations: Infinity}); try { a.finish(); } finally { a.cancel(); } }, () => d.animate(5), () => d.animate([], {fill: 'x'})].map(f => { try { f(); return 'ok'; } catch (e) { return e.name; } }).join()",
             "TypeError,TypeError,TypeError,TypeError,InvalidStateError,TypeError,TypeError"));
    CHECK(is("a = d.animate({opacity: [.2, .2]}, {duration: 0, fill: 'forwards'}); b = d.animate({opacity: [.4, .4]}, {duration: 0, fill: 'forwards'}); r = [op(), d.getAnimations().length]; b.cancel(); r.push(op(), d.getAnimations().length, a.replaceState);"
             "a.commitStyles(); a.cancel(); r.push(d.style.opacity); d.style.opacity = ''; r + ''", "0.40,2,0.20,1,active,0.2"));
    CHECK(is("a = paused({transform: ['translateX(0)', 'translateX(100px)'], backgroundColor: ['#000', '#fff']}, 100); a.currentTime = 50; r = [getComputedStyle(d).transform, getComputedStyle(d).backgroundColor, d.getBoundingClientRect().x].join(' '); a.cancel(); r",
             "matrix(1, 0, 0, 1, 50, 0) rgb(128, 128, 128) 50"));

    p.eval("x = d.animate({opacity: [1, 0]}, {duration: 4000, fill: 'forwards'}); x.onfinish = v => ev.push('on ' + v.constructor.name + v.currentTime); x.addEventListener('finish', () => ev.push('finish')); x.finished.then(a => ev.push('then ' + (a === x)));"
           "y = e.animate({opacity: [1, 0]}, 100000); y.finished.catch(v => ev.push(v.name)); y.oncancel = v => ev.push('cancel ' + v.currentTime); z = e.animate([], {duration: 3000}); z.onfinish = () => ev.push('empty')");
    p.run(2.0);
    CHECK(near(p.number("d", "opacity"), 0.5f, 0.06f) && is("[x.playState, document.getAnimations().length]", "running,3"));
    p.eval("y.cancel()");
    p.run(2.1);
    CHECK(is("ev.join()", "AbortError,cancel null,empty,then true,on AnimationPlaybackEvent4000,finish") && is("[op(), x.playState, d.getAnimations().length]", "0.00,finished,1"));
    // A later one that covers it takes its place
    p.eval("w = d.animate({opacity: [0, .7]}, {duration: 50, fill: 'forwards'}); x.onremove = () => ev.push('removed')");
    p.run(0.1);
    CHECK(is("[x.replaceState, w.replaceState, ev.pop(), d.getAnimations().length, op()]", "removed,active,removed,1,0.70"));
    // Backwards, and away from the page
    p.eval("ev = []; w.reverse(); w.onfinish = () => ev.push('back ' + w.currentTime); q = document.createElement('p'); q.animate([], 30).onfinish = () => ev.push('alone')");
    p.run(0.1);
    CHECK(is("[ev.sort().join(), op(), d.getAnimations().length]", "alone,back 0,1.00,0"));
}

// document.timeline is the clock of performance.now() and of animation frames, also when scripts took their time
void test_animation_timeline() {
    Animated p("<div id=d>x</div><div id=e>y</div><iframe id=f srcdoc='<p>z'></iframe><script>const wait = ms => { for (const t = performance.now(); performance.now() - t < ms;); };"
               "const op = (e) => getComputedStyle(e).opacity, T = () => document.timeline.currentTime;</script>");
    auto is = [&](const char* js, const char* want) { return p.expect(p.eval(js), want); };
    // One time for all of a frame: that of its callbacks, of the styles and of the timelines, however long a script runs
    p.eval("var o = [], c = d.animate({opacity: [0, 1]}, 4000), g = f.contentDocument.timeline; requestAnimationFrame(() => requestAnimationFrame((t) => { const n = T(), m = g.currentTime, s = op(d); o.push(t === n, Math.abs(c.currentTime / 4000 - s) < .001);"
           "wait(200); o.push(T() === n, g.currentTime === m, op(d) === s, performance.now() - n >= 200); requestAnimationFrame((u) => o.push(u === T(), u - t > 150, Math.abs(c.currentTime / 4000 - op(d)) < .001)); }))");
    p.run(0.1);
    CHECK(is("c.cancel(); o", "true,true,true,true,true,true,true,true,true"));
    // Without frames the next event has the time of its own
    CHECK(is("onclick = () => { o = performance.now() - T(); }; wait(300); performance.now() - T() >= 300", "true"));
    InputEvent ev{};
    ev.x = 200, ev.y = 280;
    for (const EventType type : {EventType::MouseDown, EventType::MouseUp}) ev.type = type, p.b.handle_event(ev);
    CHECK(is("o < 100", "true"));
    // As the logo of a page: shown at once after the delay, from the time of the page
    p.eval("a = d.animate({opacity: [0, 1]}, {delay: 100, duration: 1, fill: 'both'}); a.startTime = performance.now(); requestAnimationFrame(t => { b = e.animate({opacity: [0, 1]}, {duration: 1, fill: 'both'}); b.startTime = t; })");
    CHECK(p.expect(p.css("d", "opacity"), "0"));
    p.run(0.3);
    CHECK(is("[a.playState, b.playState]", "finished,finished") && p.expect(p.css("d", "opacity") + p.css("e", "opacity"), "11"));
    // An animation begins with the next frame, not while the script goes on that made it
    CHECK(is("a = d.animate({opacity: [0, 0]}, 1e6); wait(200); [a.currentTime, a.pending]", "0,true"));
}

// The name of an animation is that of a rule in the tree of the element, or in one around it (CSS Scoping 3.3)
void test_keyframes_in_shadow_trees() {
    Animated p("<style>@keyframes twice { from, to { opacity: .1 } } @keyframes outer { from, to { opacity: .2 } } x-a { animation: twice 9s }</style><x-a></x-a><x-b></x-b><script>"
               "const tree = (e, html) => { const s = e.attachShadow({mode: 'open'}); s.innerHTML = html; return s; }, all = '@keyframes twice { from, to { opacity: .3 } } @keyframes inner { from, to { opacity: .4 } }';"
               "const a = tree(document.querySelector('x-a'), `<style>${all} #p { animation: twice 9s } #q { animation: outer 9s } #r { animation: inner 9s }</style><p id=p></p><p id=q></p><p id=r></p><x-c id=s></x-c>`);"
               "const b = tree(document.querySelector('x-b'), `<style>${all} :host { animation: inner 9s }</style>`), c = tree(a.getElementById('s'), '<style>#t { animation: inner 9s }</style><p id=t></p>');</script>");
    p.run(0.05);
    CHECK(p.expect(p.eval("[a.host, ...['p', 'q', 'r'].map(i => a.getElementById(i)), b.host, c.getElementById('t')].map(e => getComputedStyle(e).opacity).join()"), "0.1,0.3,0.2,0.4,0.4,0.4"));
}

// Elements inside an <svg>: values as in Chromium, painted without a new layout, also where a <use> shows them
void test_svg_animations() {
    Animated p("<style>body { margin: 0 } svg { display: block; width: 100px; height: 20px } @keyframes dash { from { stroke-dashoffset: 0 } to { stroke-dashoffset: 100px } }"
               "@keyframes paint { from { stroke: #f00; stroke-width: 2px } to { stroke: #00f; stroke-width: 12px } } @keyframes move { from { transform: translate(0, 0) } to { transform: translate(40px, 20px) rotate(90deg) } }"
               "@keyframes fade { from { opacity: 0 } to { opacity: 1 } } @keyframes fillc { from { fill: #0f0 } to { fill: #f0f } } @keyframes late { 0% { stroke-dashoffset: 0 } 50% { stroke: #0f0 } 100% { stroke-dashoffset: 40px } }"
               "@keyframes arr { from { stroke-dasharray: 10px 5px } to { stroke-dasharray: 20px 10px 6px } } .a { animation: 1s linear -.5s both paused }"
               "#t { fill: #f00; transition: fill .2s linear, stroke-dashoffset .1s linear } #t.o { fill: #00f; stroke-dashoffset: 10px } @keyframes go { from { transform: translateX(0) } to { transform: translateX(80px) } }</style>"
               "<svg viewBox='0 0 100 20'><path id=p1 class=a style='animation-name: dash' d='M0 10H100' stroke='#000' stroke-width=10 stroke-dasharray=100 /></svg>"
               "<svg viewBox='0 0 100 20'><path id=p2 class=a style='animation-name: paint' d='M0 10H100'/></svg>"
               "<svg viewBox='0 0 100 20'><rect id=p3 class=a style='animation-name: move' width=20 height=10 transform='scale(9)'/></svg>"
               "<svg viewBox='0 0 100 20'><g id=p4 class=a style='animation-name: fade'><rect width=50 height=50 /></g></svg>"
               "<svg viewBox='0 0 100 20'><g id=p5 class=a style='animation-name: fillc'><rect id=p5b width=50 height=50 /></g></svg>"
               "<svg viewBox='0 0 100 20'><path id=p6 class=a style='animation-name: late' d='M0 10H100' stroke='#000' stroke-width=10 stroke-dasharray=40 /></svg>"
               "<svg viewBox='0 0 100 20'><path id=p7 class=a style='animation-name: arr' d='M0 10H100' stroke='#000' stroke-width=10 /></svg>"
               "<svg viewBox='0 0 100 20'><rect id=t width=50 height=20 /></svg>"
               "<svg viewBox='0 0 100 20'><g id=run><rect id=r width=20 height=20 fill='#00f'/></g></svg><svg viewBox='0 0 100 20'><use href='#run'/></svg>");
    const auto& sw = p.b.software_renderer();
    const auto at = [&](int x, int y) {
        const uint8_t* c = sw.pixels() + (static_cast<size_t>(y) * sw.width() + static_cast<size_t>(x)) * 4u;
        char buf[8];
        std::snprintf(buf, sizeof buf, "%02x%02x%02x", c[0], c[1], c[2]);
        return std::string(buf);
    };
    const auto css = [&](const char* id, const char* prop) { return p.eval("getComputedStyle(" + std::string(id) + ").getPropertyValue('" + prop + "')"); };
    CHECK(p.expect(css("p1", "stroke-dashoffset"), "50px") && p.expect(css("p2", "stroke") + " " + css("p2", "stroke-width"), "rgb(128, 0, 128) 7px"));
    CHECK(p.expect(css("p3", "transform"), "matrix(0.707107, 0.707107, -0.707107, 0.707107, 20, 10)") && p.expect(css("p4", "opacity"), "0.5"));
    CHECK(p.expect(css("p5", "fill") + " " + css("p5b", "fill"), "rgb(128, 128, 128) rgb(128, 128, 128)"));
    CHECK(p.expect(css("p6", "stroke") + " " + css("p6", "stroke-dashoffset"), "rgb(0, 255, 0) 20px"));
    CHECK(p.expect(css("p7", "stroke-dasharray"), "15px, 7.5px, 8px, 12.5px, 10px, 5.5px"));
    p.b.render_software();
    CHECK(p.expect(at(25, 10) + at(75, 10), "000000ffffff"));                     // half of the dash
    CHECK(p.expect(at(50, 30) + at(50, 34), "800080ffffff"));                     // 7 wide
    CHECK(p.expect(at(20, 54) + at(20, 59) + at(60, 50), "000000000000ffffff"));  // turned, and not scaled by the attribute
    CHECK(p.expect(at(20, 70) + at(20, 90), "808080808080") || p.expect(at(20, 70) + at(20, 90), "7f7f7f808080"));
    CHECK(p.expect(at(10, 110) + at(30, 110) + at(70, 110), "00ff00ffffff00ff00"));

    // It runs: the picture follows and the layout stays; the other <svg> too
    p.eval("r.style.animation = 'go 1s steps(8) both'; t.setAttribute('class', 'o')");
    p.run(0.02);
    const LayoutBox* layout = p.b.layout_root();
    for (const int step : {1, 3, 6}) {
        for (int n = 0; n < 200 && std::atof(p.eval("getComputedStyle(r).transform.split(',')[4]").c_str()) < step * 10.0 - 1.0; ++n) p.run(0.01);
        p.b.render_software();
        const int x = step * 10;
        CHECK(p.expect(at(x - 5, 170) + at(x + 5, 170) + at(x + 15, 170) + at(x + 25, 170), "ffffff0000ff0000ffffffff"));
        CHECK(p.expect(at(x - 5, 190) + at(x + 5, 190) + at(x + 15, 190) + at(x + 25, 190), "ffffff0000ff0000ffffffff"));
        const std::vector<uint8_t> picture(sw.pixels(), sw.pixels() + static_cast<size_t>(sw.width()) * sw.height() * 4u);
        CHECK(p.b.layout_root() == layout);
        const_cast<Document*>(p.b.document())->dirty_layout = true;
        p.b.update();
        layout = p.b.layout_root();
        p.b.render_software();
        CHECK(std::equal(picture.begin(), picture.end(), sw.pixels()));
    }
    CHECK(p.expect(p.eval("log.filter(l => / t /.test(l)).join()"), "t-run t fill 0,t-run t stroke-dashoffset 0,t-start t fill 0,t-start t stroke-dashoffset 0,t-end t stroke-dashoffset 0.1,t-end t fill 0.2"));
    CHECK(p.expect(at(25, 150), "0000ff"));
    // At the end the rules count again
    p.eval("r.style.animation = ''");
    p.b.render_software();
    CHECK(p.expect(at(10, 170) + at(70, 170) + at(10, 190) + at(70, 190), "0000ffffffff0000ffffffff"));
}

// What is far from the view waits, and is right once it gets there
void test_svg_animation_out_of_view() {
    Animated p("<style>body { margin: 0; height: 9000px } svg { position: absolute; top: 5000px; width: 100px; height: 20px } rect { transition: transform .1s linear } .o { transform: translateX(60px) }</style>"
               "<svg viewBox='0 0 100 20'><rect id=r width=20 height=20 fill='#00f'/></svg>");
    p.eval("r.setAttribute('class', 'o')");
    p.run(0.2);
    const LayoutBox* layout = p.b.layout_root();
    p.eval("scrollTo(0, 5000)");
    p.run(0.02);
    p.b.render_software();
    const auto& sw = p.b.software_renderer();
    const uint8_t* line = sw.pixels() + static_cast<size_t>(sw.width()) * 10u * 4u;
    CHECK(line[10 * 4] == 255 && line[70 * 4] == 0 && line[70 * 4 + 2] == 255 && p.b.layout_root() == layout);
}

// Values that join those below, and iterations that start in the middle (Web Animations 1, 4.5 and 5.5)
void test_animation_composition() {
    Animated p("<style>body { font-size: 16px } div { width: 100px; height: 20px; transform: translateX(10px); opacity: .4; color: rgb(100, 0, 0); box-shadow: 1px 1px red; margin-left: 5px; rotate: 10deg; translate: 5px 6px; scale: 2; filter: blur(1px) }"
               "@keyframes k { from { width: 10px; animation-composition: add } to { width: 30px; animation-composition: replace } } @keyframes m { to { transform: rotate(90deg); margin-left: 20px } }"
               "#c1 { animation: k 10s -5s linear paused } #c2 { animation: m 10s -5s linear paused; animation-composition: add }</style><div id=c1></div><div id=c2></div><div id=d></div>"
               "<script>const at = (frames, options, name, time = 500) => { const a = d.animate(frames, Object.assign({ duration: 1000, fill: 'both' }, options)); a.pause(); a.currentTime = time;"
               "const v = getComputedStyle(d).getPropertyValue(name); a.cancel(); return v; }</script>");
    const auto at = [&](const std::string& frames, const std::string& options, const std::string& name, const std::string& want, int time = 500) {
        return p.expect(p.eval("at(" + frames + ", " + options + ", '" + name + "', " + std::to_string(time) + ")"), want);
    };
    const std::string add = "{ composite: 'add' }", more = "{ composite: 'accumulate' }";
    for (const std::string& c : {add, more}) {
        CHECK(at("{ opacity: [.2, .4] }", c, "opacity", "0.7") && at("{ width: ['10px', '20px'] }", c, "width", "115px"));
        CHECK(at("{ transform: ['translateX(5px)', 'translateX(25px)'] }", c, "transform", "matrix(1, 0, 0, 1, 25, 0)"));
        CHECK(at("{ transform: ['rotate(0deg)', 'rotate(90deg)'] }", c, "transform", "matrix(0.707107, 0.707107, -0.707107, 0.707107, 10, 0)"));
        CHECK(at("{ transform: 'translateX(30px)' }", c, "transform", "matrix(1, 0, 0, 1, 25, 0)"));
        CHECK(at("{ rotate: ['0deg', '90deg'] }", c, "rotate", "55deg") && at("{ translate: ['0px 1px', '10px 3px'] }", c, "translate", "10px 8px"));
        CHECK(at("{ color: ['rgb(10, 10, 10)', 'rgb(200, 20, 20)'] }", c, "color", "rgb(205, 15, 15)") && at("{ marginLeft: ['0px', '10px'] }", c, "margin-left", "10px"));
        CHECK(at("{ visibility: ['hidden', 'hidden'] }", c, "visibility", "hidden"));
    }
    CHECK(at("{ scale: ['1', '3'] }", add, "scale", "4") && at("{ scale: ['1', '3'] }", more, "scale", "3"));
    CHECK(at("{ boxShadow: ['0 0 blue', '4px 4px blue'] }", add, "box-shadow", "rgb(255, 0, 0) 1px 1px 0px 0px, rgb(0, 0, 255) 2px 2px 0px 0px"));
    CHECK(at("{ boxShadow: ['0 0 blue', '4px 4px blue'] }", more, "box-shadow", "rgb(255, 0, 255) 3px 3px 0px 0px"));
    CHECK(at("{ filter: ['blur(2px)', 'blur(4px)'] }", add, "filter", "blur(1px) blur(3px)") && at("{ filter: ['blur(2px)', 'blur(4px)'] }", more, "filter", "blur(4px)"));
    CHECK(at("{ width: ['10px', '20px'], composite: ['add', 'replace'] }", "{}", "width", "65px") && at("[{ width: '10px', composite: 'add' }, { width: '20px' }]", "{}", "width", "65px"));
    CHECK(p.expect(p.css("c1", "width"), "70px") && p.expect(p.css("c2", "margin-left") + " " + p.css("c2", "transform"), "15px matrix(0.707107, 0.707107, -0.707107, 0.707107, 10, 0)"));

    const std::string wide = "{ width: ['0px', '100px'] }";
    CHECK(at(wide, "{ iterationStart: .5 }", "width", "0px") && at(wide, "{ iterationStart: .5 }", "width", "50px", 1000) && at(wide, "{ iterationStart: 1 }", "width", "100px", 1000));
    CHECK(at(wide, "{ iterationStart: .25, iterations: 2 }", "width", "25px", 1000) && at(wide, "{ iterationStart: .5, delay: 100 }", "width", "50px", 0));
    CHECK(at(wide, "{ iterationStart: 1.25, direction: 'alternate' }", "width", "50px", 250) && at(wide, "{ iterationStart: .3, iterations: 0 }", "width", "30px", 250));
    CHECK(at(wide, "{ iterationStart: .3, iterations: Infinity }", "width", "80px", 12500));
    CHECK(p.expect(p.eval("const r = []; for (const f of [() => d.animate({ width: ['1px', '2px'] }, { composite: 'x' }), () => d.animate({ width: ['1px', '2px'], composite: 'y' }, 1),"
                          "() => { const e = new KeyframeEffect(d, null, { composite: 'add' }); e.composite = 'accumulate'; e.composite = 'zz'; return e.composite + ' ' + new KeyframeEffect(e).composite }]) try { r.push(f()) } catch (e) { r.push(e.name) } r.join()"),
                   "TypeError,TypeError,accumulate accumulate"));
}

// Custom properties: with values in between if they are declared with a syntax (CSS Properties and Values 1, 2.4)
void test_custom_property_animations() {
    Animated p("<style>@property --a { syntax: '<angle>'; inherits: false; initial-value: 0deg } @property --c { syntax: '<color>'; inherits: true; initial-value: red } @property --n { syntax: '<integer>'; inherits: true; initial-value: 0 }"
               "@property --l { syntax: '<length>'; inherits: true; initial-value: 0px } @keyframes a { to { --a: 180deg } } @keyframes c { from { --c: #000 } to { --c: #fff } } @keyframes n { from { --n: 1 } to { --n: 4 } }"
               "@keyframes u { from { --u: 10px } to { --u: 30px } } @keyframes l { from { --l: 10px } to { --l: 30px } } @keyframes v { from { --l: var(--w) } to { --l: 50px } }"
               "body { margin: 0 } div { width: 100px; height: 20px; animation: 1s linear -.4s both paused } #p1 { animation-name: a; rotate: var(--a) } #p2 { animation-name: c; background: var(--c) } #p3 { animation-name: n; width: calc(var(--n) * 10px) }"
               "#p4 { animation-name: u; width: var(--u) } #p5 { animation-name: l } #p5 i { display: block; width: var(--l) } #p6 { --w: 20px; animation-name: v; width: var(--l) } #p7 { animation: none }"
               "#p7::before { content: ''; display: block; height: 5px; animation: l 1s linear -.5s both paused; width: var(--l) } #p8 { width: var(--l) }</style>"
               "<div id=p1></div><div id=p2></div><div id=p3></div><div id=p4></div><div id=p5><i id=i></i></div><div id=p6></div><div id=p7></div><div id=p8></div>");
    CHECK(p.expect(p.css("p1", "rotate") + " " + p.css("p2", "background-color") + " " + p.css("p3", "width"), "72deg rgb(102, 102, 102) 20px"));
    CHECK(p.expect(p.css("p4", "width") + " " + p.css("i", "width") + " " + p.css("p6", "width") + " " + p.eval("getComputedStyle(p7, '::before').width"), "10px 18px 32px 20px"));
    CHECK(p.expect(p.eval("getComputedStyle(p1).getPropertyValue('--a') + getComputedStyle(p2).getPropertyValue('--c') + getComputedStyle(i).getPropertyValue('--l')"), "72degrgb(102, 102, 102)18px"));
    // It goes on by itself and leaves nothing behind
    p.eval("var a = p8.animate({ '--l': ['10px', '20px'] }, { duration: 200 })");
    p.run(0.1);
    const float w = p.number("p8", "width");
    CHECK(w > 11.0f && w < 19.0f);
    p.run(0.2);
    CHECK(p.expect(p.css("p8", "width"), "0px"));
}

// The documents of frames have animations, too
void test_animations_in_frames() {
    Animated p("<body style='margin:0'><iframe id=f style='display:block;border:0;width:300px;height:200px' srcdoc=\"<style>body { margin: 0 } div { width: 100px; height: 40px; background: #f00 } @keyframes in { from { opacity: 0 } to { opacity: 1 } }"
               "@keyframes c { from { background: #00f } to { background: #0f0 } } @keyframes w { to { width: 200px } } @keyframes t { to { transform: translateX(100px) } } #a { animation: in .2s 1s both } #b { animation: c 10s -5s linear paused }"
               "#c { animation: w .1s 1s forwards } #d { animation: t .1s forwards } #e { transition: width .1s }</style><div id=a></div><div id=b></div><div id=c></div><div id=d></div><div id=e></div>"
               "<script>var l = []; for (const t of ['animationstart', 'animationend', 'transitionend']) document.addEventListener(t, ev => l.push(t + ' ' + ev.target.id))</script>\"></iframe>");
    const auto pixel = [&](int x, int y) {
        p.b.update();
        p.b.render_software();
        const uint8_t* c = p.b.software_renderer().pixels() + (static_cast<size_t>(y) * p.b.software_renderer().width() + static_cast<size_t>(x)) * 4u;
        return c[0] << 16 | c[1] << 8 | c[2];
    };
    CHECK(p.expect(std::to_string(pixel(10, 10)) + " " + std::to_string(pixel(150, 100)), "16777215 16777215"));
    p.eval("f.contentDocument.getElementById('e').style.width = '150px'");
    p.run(1.5);
    CHECK(p.expect(p.eval("['a', 'b', 'c', 'd', 'e'].map(i => { const s = f.contentWindow.getComputedStyle(f.contentDocument.getElementById(i)); return s.opacity + ' ' + s.backgroundColor + ' ' + s.width + ' ' + s.transform }).join()"),
                   "1 rgb(255, 0, 0) 100px none,1 rgb(0, 128, 128) 100px none,1 rgb(255, 0, 0) 200px none,1 rgb(255, 0, 0) 100px matrix(1, 0, 0, 1, 100, 0),1 rgb(255, 0, 0) 150px none"));
    CHECK(pixel(10, 10) == 0xFF0000 && pixel(10, 50) == 0x008080 && pixel(190, 100) == 0xFF0000 && pixel(50, 140) == 0xFFFFFF && pixel(150, 140) == 0xFF0000 && pixel(140, 180) == 0xFF0000);
    CHECK(p.expect(p.eval("f.contentWindow.l.sort().join()"), "animationend a,animationend c,animationend d,animationstart a,animationstart b,animationstart c,animationstart d,transitionend e"));
    p.eval("f.contentDocument.getElementById('e').animate({ width: ['10px', '30px'] }, { duration: 100, fill: 'both' })");
    p.run(0.3);
    CHECK(pixel(20, 180) == 0xFF0000 && pixel(40, 180) == 0xFFFFFF);
    // A frame that goes away takes them along
    p.eval("f.contentDocument.getElementById('c').style.animation = 'w 1s infinite'; f.remove()");
    p.run(0.1);
    CHECK(pixel(10, 10) == 0xFFFFFF);
}

// Also those of frames in frames, which are drawn in the frame around them
void test_animations_in_nested_frames() {
    Animated p("<body style='margin:0'><iframe id=f style='display:block;border:0;width:300px;height:200px' srcdoc='<body style=\"margin:0\"><p style=\"margin:0;height:20px\"></p>'></iframe><script>"
               "f.onload = () => { const o = f.contentDocument, g = o.createElement('iframe'); g.id = 'g'; g.style = 'display:block;border:0;width:200px;height:100px';"
               "g.srcdoc = '<style>@keyframes in { from { opacity: 0 } to { opacity: 1 } } body { margin: 0 } div { height: 20px; background: #f00 } #a { animation: in .2s 1s both } #b { width: 10px; transition: width .1s }</style><div id=a></div><div id=b></div>';"
               "o.body.append(g) }</script>");
    const auto pixel = [&](int x, int y) {
        p.b.update();
        p.b.render_software();
        const uint8_t* c = p.b.software_renderer().pixels() + (static_cast<size_t>(y) * p.b.software_renderer().width() + static_cast<size_t>(x)) * 4u;
        return c[0] << 16 | c[1] << 8 | c[2];
    };
    p.eval("var inner = f.contentDocument.getElementById('g')");
    CHECK(pixel(100, 30) == 0xFFFFFF && pixel(5, 50) == 0xFF0000 && pixel(100, 50) == 0xFFFFFF);
    p.eval("inner.contentDocument.getElementById('b').style.width = '150px'");
    p.run(1.5);
    CHECK(pixel(100, 30) == 0xFF0000 && pixel(100, 50) == 0xFF0000 && pixel(160, 50) == 0xFFFFFF);
    CHECK(p.expect(p.eval("inner.contentWindow.getComputedStyle(inner.contentDocument.getElementById('a')).opacity"), "1"));
    // They end with their frame, and with the one around it
    p.eval("var run = () => inner.contentDocument.getElementById('b').animate({ width: ['0px', '200px'] }, { duration: 1000, iterations: Infinity }); run(); 0");
    p.run(0.5);
    CHECK(pixel(50, 50) == 0xFF0000);
    p.eval("inner.remove()");
    p.run(0.2);
    CHECK(pixel(50, 50) == 0xFFFFFF && pixel(100, 30) == 0xFFFFFF);
    p.eval("f.contentDocument.body.append(inner)");
    p.run(0.2);
    p.eval("run(); f.remove()");
    p.run(0.2);
    CHECK(pixel(50, 50) == 0xFFFFFF);
}

// A frame of another origin has a script engine of its own; the text that it sends is that of Chromium
void test_animations_in_foreign_frames() {
    const FileServer other({{"/doc", {"text/html", "<!doctype html><style>@keyframes fadein { from { opacity: 0 } to { opacity: 1 } } body { margin: 0 } div { height: 20px; background: #f00 } .d { opacity: 0; animation: fadein .2s forwards }"
                                                   ".t { opacity: 0; transition: opacity .2s } .t.on { opacity: 1 }</style><div class=d id=d></div><div class=t id=t></div><script>const d = document.getElementById('d'), t = document.getElementById('t'), ev = [];"
                                                   "for (const n of ['animationstart', 'animationend', 'transitionend']) document.addEventListener(n, e => ev.push(n + e.target.id)); getComputedStyle(t).opacity; t.classList.add('on');"
                                                   "const an = d.animate([{ width: '10px' }, { width: '20px' }], { duration: 100, fill: 'forwards' });"
                                                   "onmessage = e => e.source.postMessage(getComputedStyle(d).opacity + getComputedStyle(t).opacity + ev.sort() + ' ' + getComputedStyle(d).width + an.playState, '*')</script>"}}});
    const FileServer server({{"/page", {"text/html", "<!doctype html><body style='margin:0'><script>var got = ''; onmessage = e => got = e.data</script><iframe id=f style='display:block;border:0;width:100px;height:60px' src='" + other.origin + "/doc'></iframe>"}}});
    Browser b(400, 300, true);
    b.navigate(server.origin + "/page");
    const auto js = [&](const std::string& code) {
        std::string res, err;
        return b.js_engine().eval(code, &res, &err) ? res : "error: " + err;
    };
    std::string got;
    const std::string want = "11animationendd,animationstartd,transitionendt 20pxfinished";
    for (int i = 0; i < 400 && got != want; ++i) {
        b.tick_frame(false, 0.016f);
        b.update();
        got = js("f.contentWindow.postMessage('', '*'); got");
        ::usleep(5000);
    }
    if (got != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", got.c_str(), want.c_str());
    CHECK(got == want);
    const auto red = [&](size_t x, size_t y) {
        b.update();
        b.render_software();
        const uint8_t* c = b.software_renderer().pixels() + (y * b.software_renderer().width() + x) * 4u;
        return c[0] == 255 && c[1] == 0;
    };
    CHECK(red(10, 10) && !red(30, 10) && red(90, 30));
}

// Answers of Chromium 140
void test_blend_modes_in_keyframes() {
    Animated p("<style>@keyframes a { from { mix-blend-mode: plus-lighter } to { mix-blend-mode: plus-lighter } } @keyframes b { from { mix-blend-mode: multiply } } #a { animation: a 10s } #b { animation: b 10s }</style><div id=a></div><div id=b></div>");
    const auto is = [&](const std::string& js, const std::string& want) { return p.expect(p.eval(js), want); };
    p.eval("var a = document.getElementById('a'), b = document.getElementById('b'), B = b.getAnimations()[0]");
    CHECK(is("getComputedStyle(a).mixBlendMode + getComputedStyle(b).mixBlendMode", "plus-lightermultiply"));
    CHECK(is("B.effect.getKeyframes().map(k => k.mixBlendMode).join()", "multiply,normal"));
    CHECK(is("B.pause(); B.currentTime = 6000; getComputedStyle(b).mixBlendMode", "normal"));
}

// Also in the frames of the loading an animation that comes and goes in one frame sends nothing, as in Chromium 140
void test_animation_of_no_frame() {
    Animated p("<style>@keyframes o { from { opacity: 0 } } .g { animation: o 9s }</style><div id=f></div><div id=g></div><script>"
               "requestAnimationFrame(() => { f.className = g.className = 'g'; getComputedStyle(f).opacity; f.className = ''; })</script>");
    p.run(0.1);
    CHECK(p.expect(p.take(), "a-start g o 0"));
}

// getAnimations() of a shadow root: its own elements only; the document has those outside (answers of Chromium 140)
void test_animations_of_shadow_roots() {
    Animated p("<style>@keyframes o { from { opacity: 0 } } #l, #h { animation: o 9s }</style><p id=l>l</p><div id=h></div>");
    const auto is = [&](const std::string& js, const std::string& want) { return p.expect(p.eval(js), want); };
    p.eval("var h = document.getElementById('h'), s = h.attachShadow({ mode: 'open' }); s.innerHTML = '<style>@keyframes o { from { opacity: 0 } } p { animation: o 9s } p::before { content: \"b\"; animation: o 9s }</style><p id=p></p><div id=n></div>';"
           "var i = s.getElementById('n').attachShadow({ mode: 'closed' }); i.innerHTML = '<b id=b>x</b>'; var b = i.firstChild, w = s.getElementById('p').animate({ opacity: [0, 1] }, 9000), y = b.animate({ opacity: [0, 1] }, 9000);"
           "var N = (r) => r.getAnimations().map((a) => a.effect.target.id + (a.effect.pseudoElement || '')).join()");
    CHECK(is("[N(s), N(i), N(document), s.getAnimations().includes(w)].join(' ')", "p,p::before,p b l,h true"));
    CHECK(is("y.cancel(); w.finish(); [N(s), N(i), N(document)].join(' ')", "p,p::before  l,h"));
    CHECK(is("h.remove(); [N(s), N(document)].join(' ')", " l"));
    CHECK(is("[[document, ShadowRoot], [s, Document], [document.createDocumentFragment(), ShadowRoot]].map(([o, C]) => { try { return String(C.prototype.getAnimations.call(o)); } catch (e) { return e.name; } }).join()", "TypeError,TypeError,TypeError"));
}

// Scripts see the animations and transitions that styles start, and steer them (CSS Animations 2, CSS Transitions 2)
void test_style_animations_in_scripts() {
    Animated p("<style>@keyframes w { from { width: 0px; animation-timing-function: ease-in } 50% { width: 20px } to { width: 100px } } @keyframes o { to { opacity: 0 } }"
               "#a { animation: w 1s linear 2 .1s alternate both, o 2s; height: 10px } #b { width: 10px; opacity: 1; transition: width .2s ease-out .05s, opacity 10s linear } #c::before { content: 'x'; animation: o 1s infinite }"
               "#d { animation: o .15s forwards } #e { animation: o 9s paused -3s linear } #g { animation: o .1s }</style>"
               "<div id=a></div><div id=b></div><div id=c></div><div id=d></div><div id=e></div><div id=g></div>");
    const auto is = [&](const std::string& js, const std::string& want) { return p.expect(p.eval(js), want); };
    CHECK(is("var A = a.getAnimations(); A.map(x => x.constructor.name + ' ' + x.animationName + ' ' + x.playState).join() + (A[0] instanceof Animation) + (a.getAnimations()[0] === A[0]) + (A[0].effect.target === a)",
             "CSSAnimation w running,CSSAnimation o runningtruetruetrue"));
    CHECK(is("const t = A[0].effect.getTiming(); [t.delay, t.direction, t.duration, t.easing, t.endDelay, t.fill, t.iterationStart, t.iterations].join()", "100,alternate,1000,linear,0,both,0,2"));
    CHECK(is("A[0].effect.getKeyframes().map(k => [k.offset, k.easing, k.composite, k.width].join(' ')).join()", "0 ease-in auto 0px,0.5 linear auto 20px,1 linear auto 100px"));
    CHECK(is("[c.getAnimations().length, c.getAnimations({ subtree: true }).map(x => x.effect.pseudoElement + x.animationName)].join()", "0,::beforeo"));
    CHECK(is("b.style.width = '50px'; b.style.opacity = '.5'; var B = b.getAnimations(); B.map(x => x.constructor.name + ' ' + x.transitionProperty + ' ' + x.playState + ' ' + x.effect.getTiming().duration).join()",
             "CSSTransition opacity running 10000,CSSTransition width running 200"));
    CHECK(is("B[0].cancel(); var done = ''; B[1].finished.then(() => done += 'width '); getComputedStyle(b).opacity + b.getAnimations().length", "0.51"));
    CHECK(is("var E = e.getAnimations()[0]; [E.playState, E.currentTime, E.startTime].join()", "paused,0,"));
    CHECK(is("E.currentTime = 3000; getComputedStyle(e).opacity", "0.333333"));
    CHECK(is("E.play(); E.playState + getComputedStyle(e).animationPlayState", "runningpaused"));
    p.eval("var D = d.getAnimations()[0], g1 = g.getAnimations()[0]; D.onfinish = () => done += 'finish '; Promise.all([D.finished, g1.finished]).then(() => done += 'both ')");
    p.run(0.4);
    CHECK(is("[D.playState, D.currentTime, d.getAnimations().length, g1.playState, g.getAnimations().length, b.getAnimations().length, getComputedStyle(b).width].join()", "finished,150,1,finished,0,0,50px"));
    CHECK(is("done.trim().split(' ').sort().join()", "both,finish,width"));
    CHECK(is("A[0].pause(); A[0].currentTime = 600; A[0].playState + getComputedStyle(a).width", "paused20px") && is("A[0].finish(); [A[0].playState, A[0].currentTime, getComputedStyle(a).width].join()", "finished,2100,0px"));
    p.eval("A[1].finished.catch(x => done = x.name); A[1].oncancel = () => done += ' event'; a.style.animation = 'none'");
    p.run(0.05);
    CHECK(is("[done, A[1].playState, a.getAnimations().length].join()", "AbortError event,idle,0"));
    CHECK(is("document.getAnimations().map(x => x.animationName + (x.effect.pseudoElement || '')).join()", "o::before,o,o"));
    CHECK(is("E.cancel(); [E.playState, e.getAnimations().length, getComputedStyle(e).opacity].join()", "idle,0,1"));
    CHECK(is("const r = []; for (const C of [CSSAnimation, CSSTransition]) try { new C() } catch (x) { r.push(x.name) } r.join()", "TypeError,TypeError"));
}

// Scroll-driven Animations 1: animations that go by the place of a scroller or of an element in it; the answers are those of Chromium
void test_scroll_timelines() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial}@keyframes k{from{width:0;opacity:0}to{width:100px;opacity:1}}@keyframes h{from{height:10px}}
.s{width:200px;height:100px;overflow:auto;position:relative;margin-bottom:5px;scrollbar-width:none}.c{height:500px;width:600px;position:relative}.b{width:7px;height:10px;animation:k linear both;background:red}.v{position:absolute;top:200px;left:300px;height:50px;animation:k linear both}</style>
<div class=s data-y=100><div class=c><div class=b style="animation-timeline:scroll()"></div></div></div>
<div class=s data-x=100><div class=c><div class=b style="animation-timeline:scroll(inline)"></div></div></div>
<div class=s data-x=100 data-y=200><div class=c><div class=b style="animation-timeline:scroll(x nearest)"></div><div class=b style="animation-timeline:scroll(y)"></div><div class=b style="animation-timeline:scroll(root)"></div><div class=b style="animation-timeline:scroll(self)"></div></div></div>
<div class=s data-y=120 style="animation:h linear both;animation-timeline:scroll(self)"><div class=c></div></div>
<div class=s data-y=120><div class=c><div class=v style="animation-timeline:view()"></div><div class=v style="animation-timeline:view(20px)"></div><div class=v style="animation-timeline:view(10% 20px)"></div><div class=v style="animation-timeline:view(x)"></div><div class=v style="animation-timeline:view(inline auto 30px)"></div></div></div>
<div class=s data-y=220><div class=c><div class=v style="animation-timeline:view();animation-range:entry"></div><div class=v style="animation-timeline:view();animation-range:exit"></div><div class=v style="animation-timeline:view();animation-range:contain"></div><div class=v style="animation-timeline:view();animation-range:cover 20% cover 80%"></div><div class=v style="animation-timeline:view();animation-range:entry 50% exit 50%"></div><div class=v style="animation-timeline:view();animation-range:entry-crossing exit-crossing"></div><div class=v style="animation-timeline:view();animation-range:10px 300px"></div><div class=v style="animation-timeline:view();animation-range-start:20%"></div></div></div>
<div class=s data-y=120><div class=c><div class=v style="height:150px;animation-timeline:view();animation-range:contain"></div><div class=v style="height:150px;animation-timeline:view();animation-range:entry"></div><div class=v style="height:150px;animation-timeline:view();animation-range:exit-crossing"></div></div></div>
<div class=s data-y=100 style="scroll-timeline:--t"><div class=c><div class=b style="animation-timeline:--t"></div><div class=b style="animation-timeline:--none"></div><div class=b style="animation-timeline:none"></div><div class=b style="animation-timeline:auto"></div></div></div>
<div class=s data-x=100 style="scroll-timeline:--t x"><div class=c><div class=b style="animation-timeline:--t"></div></div></div>
<div class=b style="animation-timeline:--t"></div>
<div style="timeline-scope:--u"><div class=s data-y=100 style="scroll-timeline-name:--u"><div class=c></div></div><div class=b style="animation-timeline:--u"></div></div>
<div class=s data-y=120><div class=c><div class=v style="view-timeline:--v;animation:none"><div class=b style="animation-timeline:--v"></div></div></div></div>
<div class=s data-y=120><div class=c><div class=v style="view-timeline:--v block;view-timeline-inset:20px;animation:none"><div class=b style="animation-timeline:--v"></div></div></div></div>
<div class=s data-y=100><div class=c><div class=b style="animation:k 2s 1s linear both;animation-timeline:scroll()"></div><div class=b style="animation:k 2s linear 2 both;animation-timeline:scroll()"></div><div class=b style="animation:k linear 2 alternate both;animation-timeline:scroll()"></div><div class=b style="animation:k 0s linear both;animation-timeline:scroll()"></div><div class=b style="animation:k linear reverse both;animation-timeline:scroll()"></div><div class=b style="animation:k 1s both;animation-timeline:scroll()"></div><div class=b style="animation:k linear both paused;animation-timeline:scroll()"></div><div class=b style="animation:k linear infinite both;animation-timeline:scroll()"></div></div></div>
<div class=s data-y=400><div class=c><div class=b style="animation-timeline:scroll();animation-fill-mode:none"></div><div class=b style="animation-timeline:scroll();animation-range:0% 50%;animation-fill-mode:none"></div><div class=b style="animation-timeline:scroll();animation-range:0% 50%"></div><div class=b style="animation-timeline:scroll();animation-range:100px 400px"></div><div class=b style="animation-timeline:scroll();animation-range:entry"></div></div></div>
<div class=s data-y=0><div class=c style="height:50px"><div class=b style="animation-timeline:scroll()"></div></div></div>
<div class=s style="overflow:hidden" data-y=100><div class=c><div class=b style="animation-timeline:scroll()"></div></div></div>
<div class=s style="overflow:clip"><div class=c><div class=b style="animation-timeline:scroll()"></div></div></div>
<div class=s data-y=100><div class=c><div class=b style="animation-timeline:scroll(),auto;animation-name:k,h;animation-duration:auto,1s"></div><div class=b style="animation-timeline:scroll();animation:k linear both"></div></div></div>
<div class=s data-y=200><div class=c><div style="position:sticky;top:0;height:10px"><div class=b style="animation-timeline:view()"></div></div><div class=v style="animation-timeline:view();transform:translateY(50px)"></div></div></div>
<div class=s data-x=-100 style="direction:rtl"><div class=c><div class=b style="animation-timeline:scroll(inline)"></div><div class=b style="animation-timeline:scroll(x)"></div></div></div>
<div class=b style="animation-timeline:scroll()"></div><div class=b style="animation-timeline:view()"></div><div style="height:900px"></div>
<script>for(const s of document.querySelectorAll('.s')){if(s.dataset.y)s.scrollTop=s.dataset.y;if(s.dataset.x)s.scrollLeft=s.dataset.x}scrollTo(0,300)</script>)_", Url::parse("https://anim.test/"));
    for (int i = 0; i < 10; ++i) b.update(), b.tick_frame(false, 0.01f); // the sizes depend on each other
    std::string out, err;
    CHECK(b.js_engine().eval(R"_([...document.querySelectorAll('.b,.v,.s[style*=animation]')].map((e,i)=>{const s=getComputedStyle(e);const r=v=>parseFloat(v).toFixed(0);return i+' '+[r(s.width),(+s.opacity).toFixed(3),r(s.height),s.animationTimeline,s.animationRangeStart,s.animationRangeEnd,s.animationDuration].join(' ; ')}).filter(s=>!s.startsWith('52 ')).join('\n'))_", &out, &err));
    const std::string want = R"_(0 25 ; 0.250 ; 10 ; scroll() ; normal ; normal ; auto
1 25 ; 0.250 ; 10 ; scroll(inline) ; normal ; normal ; auto
2 25 ; 0.250 ; 10 ; scroll(x) ; normal ; normal ; auto
3 50 ; 0.500 ; 10 ; scroll(y) ; normal ; normal ; auto
4 13 ; 0.135 ; 10 ; scroll(root) ; normal ; normal ; auto
5 7 ; 1.000 ; 10 ; scroll(self) ; normal ; normal ; auto
6 200 ; 1.000 ; 33 ; scroll(self) ; normal ; normal ; auto
7 13 ; 0.133 ; 50 ; view() ; normal ; normal ; auto
8 0 ; 0.000 ; 50 ; view(20px) ; normal ; normal ; auto
9 0 ; 0.000 ; 50 ; view(10% 20px) ; normal ; normal ; auto
10 0 ; 0.000 ; 50 ; view(x) ; normal ; normal ; auto
11 0 ; 0.000 ; 50 ; view(inline auto 30px) ; normal ; normal ; auto
12 100 ; 1.000 ; 50 ; view() ; entry ; entry ; auto
13 40 ; 0.400 ; 50 ; view() ; exit ; exit ; auto
14 100 ; 1.000 ; 50 ; view() ; contain ; contain ; auto
15 100 ; 1.000 ; 50 ; view() ; cover 20% ; cover 80% ; auto
16 95 ; 0.950 ; 50 ; view() ; entry 50% ; exit 50% ; auto
17 80 ; 0.800 ; 50 ; view() ; entry-crossing ; exit-crossing ; auto
18 38 ; 0.379 ; 50 ; view() ; 10px ; 300px ; auto
19 75 ; 0.750 ; 50 ; view() ; 20% ; normal ; auto
20 0 ; 0.000 ; 150 ; view() ; contain ; contain ; auto
21 20 ; 0.200 ; 150 ; view() ; entry ; entry ; auto
22 0 ; 0.000 ; 150 ; view() ; exit-crossing ; exit-crossing ; auto
23 25 ; 0.250 ; 10 ; --t ; normal ; normal ; auto
24 100 ; 1.000 ; 10 ; --none ; normal ; normal ; auto
25 100 ; 1.000 ; 10 ; none ; normal ; normal ; auto
26 100 ; 1.000 ; 10 ; auto ; normal ; normal ; 0s
27 25 ; 0.250 ; 10 ; --t ; normal ; normal ; auto
28 100 ; 1.000 ; 10 ; --t ; normal ; normal ; auto
29 25 ; 0.250 ; 10 ; --u ; normal ; normal ; auto
30 13 ; 1.000 ; 50 ; auto ; normal ; normal ; 0s
31 13 ; 0.133 ; 10 ; --v ; normal ; normal ; auto
32 0 ; 1.000 ; 50 ; auto ; normal ; normal ; 0s
33 0 ; 0.000 ; 10 ; --v ; normal ; normal ; auto
34 0 ; 0.000 ; 10 ; scroll() ; normal ; normal ; 2s
35 50 ; 0.500 ; 10 ; scroll() ; normal ; normal ; 2s
36 50 ; 0.500 ; 10 ; scroll() ; normal ; normal ; auto
37 100 ; 1.000 ; 10 ; scroll() ; normal ; normal ; 0s
38 75 ; 0.750 ; 10 ; scroll() ; normal ; normal ; auto
39 41 ; 0.409 ; 10 ; scroll() ; normal ; normal ; 1s
40 25 ; 0.250 ; 10 ; scroll() ; normal ; normal ; auto
41 100 ; 1.000 ; 10 ; scroll() ; normal ; normal ; auto
42 100 ; 1.000 ; 10 ; scroll() ; normal ; normal ; auto
43 7 ; 1.000 ; 10 ; scroll() ; 0% ; 50% ; auto
44 100 ; 1.000 ; 10 ; scroll() ; 0% ; 50% ; auto
45 100 ; 1.000 ; 10 ; scroll() ; 100px ; 400px ; auto
46 100 ; 1.000 ; 10 ; scroll() ; entry ; entry ; auto
47 7 ; 1.000 ; 10 ; scroll() ; normal ; normal ; auto
48 25 ; 0.250 ; 10 ; scroll() ; normal ; normal ; auto
49 13 ; 0.135 ; 10 ; scroll() ; normal ; normal ; auto
50 25 ; 0.250 ; 10 ; scroll(), auto ; normal ; normal ; auto, 1s
51 100 ; 1.000 ; 10 ; auto ; normal ; normal ; 0s
53 67 ; 0.667 ; 50 ; view() ; normal ; normal ; auto
54 25 ; 0.250 ; 10 ; scroll(inline) ; normal ; normal ; auto
55 25 ; 0.250 ; 10 ; scroll(x) ; normal ; normal ; auto
56 13 ; 0.135 ; 10 ; scroll() ; normal ; normal ; auto
57 0 ; 0.000 ; 10 ; view() ; normal ; normal ; auto)_";
    CHECK(out == want);
    if (out != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n%s\n", out.c_str(), want.c_str(), err.c_str());
}

// They follow scrolling, sizes and styles, and do not keep the page busy; the widths are those of Chromium
void test_scroll_timelines_follow() {
    Animated p(R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial}@keyframes k{from{width:0}to{width:100px}}
.s{width:200px;height:100px;overflow:auto;position:relative;margin-bottom:5px;scrollbar-width:none}.c{height:500px;width:600px;position:relative}.b{width:7px;height:10px;animation:k linear both;background:red;animation-timeline:scroll()}.v{position:absolute;top:200px;left:300px;height:50px;width:7px;animation:k linear both;animation-timeline:view()}</style>
<div class=s id=s1><div class=c id=c1><div class=b id=b1></div></div></div>
<div class=s id=s2><div class=c id=c2><div class=v id=v2></div></div></div>
<div class=s id=s3 style="scroll-timeline:--t"><div class=c></div></div>
<div class=b id=b3 style="animation-timeline:--t"></div>
<div style="height:3000px"></div>)_");
    const auto after = [&](const char* js, const char* want) {
        p.eval(js);
        p.run(0.03);
        return p.expect(p.eval("['b1', 'v2', 'b3'].map(i => Math.round(parseFloat(getComputedStyle(document.getElementById(i)).width))).join(' ')"), want);
    };
    CHECK(after("", "0 0 100"));
    CHECK(after("s1.scrollTop = 100; s2.scrollTop = 150", "25 33 100"));
    CHECK(after("s1.scrollTop = 400", "100 33 100"));
    CHECK(after("c1.style.height = '900px'", "50 33 100"));
    CHECK(after("v2.style.top = '120px'", "50 87 100"));
    CHECK(after("document.body.style.timelineScope = '--t'", "50 87 0"));
    CHECK(after("s3.scrollTop = 200", "50 87 50"));
    CHECK(after("b1.style.animationTimeline = 'auto'", "100 87 50"));
    CHECK(after("b1.style.animationTimeline = 'scroll()'; b1.style.animationRange = '100px 300px'; s1.scrollTop = 150", "25 87 50"));
    CHECK(after("b1.style.animationPlayState = 'paused'", "25 87 50"));
    CHECK(after("s1.scrollTop = 250", "25 87 50"));
    CHECK(after("b1.style.animationPlayState = 'running'", "75 87 50"));
    CHECK(after("b1.style.animationTimeline = 'none'", "100 87 50"));
    // At rest nothing is drawn or laid out again
    p.run(0.3);
    p.b.render_software();
    const uint64_t layouts = p.b.layout_stats().layouts;
    p.run(0.03);
    CHECK(!p.b.has_active_work() && p.b.layout_stats().layouts == layouts);
}

// CSS Animations 2, 4: keyframes of a script stay when the rule changes, and each timing option by itself
void test_changed_effects() {
    Animated p("<style id=s>@keyframes k{from{width:0px}to{width:100px}}.a{width:7px;animation:k 10s linear}</style><div id=d class=a></div><div id=e class=a></div>");
    const auto is = [&](const std::string& js, const std::string& want) { return p.expect(p.eval(js), want); };
    CHECK(is("var a = d.getAnimations()[0], b = e.getAnimations()[0]; for (const x of [a, b]) { x.pause(); x.currentTime = 5000; } const w = n => getComputedStyle(n).width; a.effect.setKeyframes({width: ['100px', '200px']}); w(d)", "150px"));
    CHECK(is("s.sheet.insertRule('@keyframes k{from{width:500px}to{width:600px}}', 2); w(d) + ' ' + w(e) + ' ' + b.effect.getKeyframes()[0].width", "150px 550px 500px"));
    CHECK(is("d.style.animationDuration = '20s'; w(d) + ' ' + a.effect.getTiming().duration", "125px 20000"));
    CHECK(is("b.effect.updateTiming({duration: 20000}); e.style.animationDuration = '5s'; e.style.animationDelay = '1s'; w(e) + ' ' + b.effect.getTiming().duration + ' ' + b.effect.getTiming().delay", "520px 20000 1000"));
    CHECK(is("d.className = ''; a.playState + ' ' + d.getAnimations().length + ' ' + w(d)", "idle 0 384px"));
}

// What only the box of ::before or ::after shows
void test_pseudo_effects_keep_layout() {
    Animated p("<style>#d{position:relative;height:50px}#d::before{content:'';position:absolute;width:20px;height:20px;background:#f00;transform:translate(0,0);transition:all 1s linear}"
               "#d.on::before{opacity:.5;background:#00f;transform:translate(100px,0)}</style><div id=d></div><p>text</p>");
    p.eval("getComputedStyle(d, '::before').opacity; d.className = 'on'; getComputedStyle(d, '::before').opacity");
    p.run(0.1);
    const uint64_t layouts = p.b.layout_stats().layouts;
    p.run(0.4);
    CHECK(p.b.layout_stats().layouts == layouts && p.b.active_transition_count() == 1);
    CHECK(near(static_cast<float>(std::atof(p.eval("getComputedStyle(d, '::before').opacity").c_str())), 0.75f, 0.02f));
    p.run(0.6);
    CHECK(p.b.layout_stats().layouts == layouts && p.b.active_transition_count() == 0);
}

} // namespace

void run_animation_tests() {
    test_changed_effects();
    test_pseudo_effects_keep_layout();
    test_animation_start_times();
    test_animation_properties();
    test_effects_keep_layout();
    test_moves_keep_layout();
    test_size_transitions();
    test_inherited_effects();
    test_loader_goes_away();
    test_script_animations();
    test_animation_timeline();
    test_keyframes_in_shadow_trees();
    test_svg_animations();
    test_svg_animation_out_of_view();
    test_animation_composition();
    test_custom_property_animations();
    test_animations_in_frames();
    test_animations_in_nested_frames();
    test_animations_in_foreign_frames();
    test_style_animations_in_scripts();
    test_blend_modes_in_keyframes();
    test_animation_of_no_frame();
    test_animations_of_shadow_roots();
    test_scroll_timelines();
    test_scroll_timelines_follow();
}
