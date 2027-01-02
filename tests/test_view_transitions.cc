// CSS View Transitions. What the pages say is what Chromium 140 says, other than after the end: by the standard the
// pseudo-elements are gone before `finished` is resolved, and those that go in the frame in which they came have sent no
// animationstart (Chromium 140 sends 30 more)
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "html/dom.h"
#include "js/js_engine.h"

#include <cstdio>
#include <string>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_view_transition_tests();

namespace {

using namespace brwsr;

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

std::string eval(Browser& b, const char* code) {
    std::string got, err;
    b.js_engine().eval(code, &got, &err);
    return err.empty() ? got : got + "! " + err;
}

// Line by line, until the page says END
void compare(const char* html, std::string_view want) {
    Browser b(400, 300, true);
    b.load_html(html, Url::parse("http://x.test/"));
    for (int i = 0; i < 1000 && !eval(b, "R").ends_with("END"); ++i) b.tick_frame(true, 0.016f);
    const std::string got = eval(b, "R") + "\n";
    size_t at = 0, from = 0;
    while (from < want.size()) {
        const size_t end = want.find('\n', from), stop = std::min(got.find('\n', at), got.size());
        const std::string_view line = want.substr(from, end - from), here = std::string_view(got).substr(std::min(at, got.size()), stop - std::min(at, got.size()));
        if (here != line) std::fprintf(stderr, "  got:  %.*s\n  want: %.*s\n", static_cast<int>(here.size()), here.data(), static_cast<int>(line.size()), line.data());
        CHECK(here == line);
        from = end + 1;
        at = stop + 1;
    }
}

constexpr const char* kInterface = R"HTML(<!doctype html><html><head><style>
body{margin:0;background:#fff} #a{width:100px;height:50px;background:#f00;view-transition-name:box;view-transition-class:one two;margin:20px}
#a.b{width:200px;height:80px;background:#00f;margin:60px}
::view-transition-group(*){animation-duration:10s;animation-timing-function:linear}
</style></head><body><div id=a></div><script>
const out=[]; window.R=''; const log=(...x)=>{out.push(x.join(' '));R=out.join('\n')};
const d=document, cs=(p,...n)=>{const s=getComputedStyle(d.documentElement,p);return n.map(k=>s.getPropertyValue(k)).join(' | ')};
const err=f=>{try{return f()}catch(e){return e.name+': '+e.message}};
const V=window.ViewTransition;
log('proto',Object.getOwnPropertyNames(V.prototype).sort().join());
log('types proto',typeof ViewTransitionTypeSet, window.ViewTransitionTypeSet&&Object.getOwnPropertyNames(ViewTransitionTypeSet.prototype).sort().join());
log('new',err(()=>new V));
log('len',d.startViewTransition.length, d.startViewTransition.name);
log('arg',err(()=>d.startViewTransition(5)));
(async()=>{
 await new Promise(r=>onload=r); await new Promise(r=>setTimeout(r,200));
 const order=[];
 const t=d.startViewTransition(()=>{order.push('callback');d.getElementById('a').className='b';});
 order.push('sync');
 log('tag',Object.prototype.toString.call(t), t.types&&t.types.size);
 t.updateCallbackDone.then(v=>order.push('updated '+v)); t.ready.then(v=>order.push('ready '+v)); t.finished.then(v=>order.push('finished '+v));
 await t.ready;
 log('order',order.join());
 log('group',cs('::view-transition-group(box)','width','height','transform','animation-name','animation-duration','position','display'));
 log('old',cs('::view-transition-old(box)','width','height','animation-name','mix-blend-mode','opacity','position','display'));
 log('new',cs('::view-transition-new(box)','width','height','animation-name','mix-blend-mode','opacity'));
 log('pair',cs('::view-transition-image-pair(box)','width','height','isolation','animation-name'));
 log('vt',cs('::view-transition','width','height','position','inset'));
 log('rootg',cs('::view-transition-group(root)','width','height','transform','animation-name','animation-duration'));
 log('el',cs(null,'view-transition-name'),getComputedStyle(a,null).viewTransitionName,getComputedStyle(a).viewTransitionClass);
 const an=d.getAnimations(); log('anims',an.length,an.map(x=>x.animationName+'@'+x.effect.pseudoElement+'@'+(x.effect.target===d.documentElement)).sort().join(' '));
 an.forEach(x=>{x.pause();x.currentTime=5000});
 await new Promise(r=>requestAnimationFrame(()=>setTimeout(r,50)));
 log('half',cs('::view-transition-group(box)','width','height','transform'));
 log('halfold',cs('::view-transition-old(box)','opacity'),cs('::view-transition-new(box)','opacity'));
 const f=d.documentElement.animate({opacity:[0,1]},{duration:1000,pseudoElement:'::view-transition-new(box)'}); f.pause(); f.currentTime=250;
 log('script',cs('::view-transition-new(box)','opacity'),f.effect.pseudoElement);
 log('hit',d.elementFromPoint(70,70).tagName);
 log('match',d.documentElement.matches(':active-view-transition'),err(()=>d.querySelector(':active-view-transition-type(x)')));
 an.forEach(x=>x.finish()); f.finish();
 await t.finished; log('order',order.join());
 log('after',cs('::view-transition-group(box)','width'),d.documentElement.matches(':active-view-transition'),d.elementFromPoint(70,70).id);
 const t2=d.startViewTransition(()=>{order.push('cb2')}); t2.skipTransition();
 log('skip ready',await t2.ready.catch(e=>e.name+': '+e.message)); log('fin',await t2.finished, await t2.updateCallbackDone);
 const t3=d.startViewTransition(()=>{order.push('cb3')}), t4=d.startViewTransition(()=>{order.push('cb4');return Promise.reject(new Error('x'))});
 log('t3',await t3.ready.catch(e=>e.name+': '+e.message));
 log('t4',await t4.ready.catch(e=>e.name+': '+e.message),await t4.updateCallbackDone.catch(e=>e.message),await t4.finished.catch(e=>e.message));
 const x=d.createElement('div');x.style='view-transition-name:box;height:5px';d.body.append(x);
 const t5=d.startViewTransition(()=>{order.push('cb5')}); log('dup',await t5.ready.catch(e=>e.name+': '+e.message),await t5.finished);
 x.remove();
 const t6=d.startViewTransition({update(){d.body.append(x);x.style='view-transition-name:late;height:5px'},types:['aa','bb']});
 log('types',[...t6.types].join(),d.documentElement.matches(':active-view-transition-type(aa)'),d.documentElement.matches(':active-view-transition-type(cc)'));
 await t6.ready; log('late',cs('::view-transition-new(late)','animation-name','width'),cs('::view-transition-old(late)','animation-name'),cs('::view-transition-group(late)','animation-name','width','transform'));
 log('names',d.getAnimations().map(x=>x.effect.pseudoElement).sort().join(' '));
 t6.skipTransition(); await t6.finished; log('null',await d.startViewTransition().finished,order.join());
 const t7=d.startViewTransition(()=>new Promise(r=>{})); log('time',await t7.ready.catch(e=>e.name+': '+e.message));
 log('END');
})();
</script></body></html>
)HTML";

constexpr std::string_view kInterfaceSays = R"(proto constructor,finished,ready,skipTransition,types,updateCallbackDone
types proto function add,clear,constructor,delete,entries,forEach,has,keys,size,values
new TypeError: Failed to construct 'ViewTransition': Illegal constructor
len 0 startViewTransition
arg TypeError: Failed to execute 'startViewTransition' on 'Document': Overload resolution failed.
tag [object ViewTransition] 0
order sync,callback,updated undefined,ready undefined
group 100px | 50px | matrix(1, 0, 0, 1, 20, 20) | -ua-view-transition-group-anim-box | 10s | absolute | block
old 100px | 50px | -ua-view-transition-fade-out, -ua-mix-blend-mode-plus-lighter | plus-lighter | 1 | absolute | block
new 100px | 40px | -ua-view-transition-fade-in, -ua-mix-blend-mode-plus-lighter | plus-lighter | 0
pair 100px | 50px | isolate | none
vt 400px | 300px | fixed | 0px
rootg 400px | 300px | matrix(1, 0, 0, 1, 0, 0) | -ua-view-transition-group-anim-root | 10s
el root box one two
anims 10 -ua-mix-blend-mode-plus-lighter@::view-transition-new(box)@true -ua-mix-blend-mode-plus-lighter@::view-transition-new(root)@true -ua-mix-blend-mode-plus-lighter@::view-transition-old(box)@true -ua-mix-blend-mode-plus-lighter@::view-transition-old(root)@true -ua-view-transition-fade-in@::view-transition-new(box)@true -ua-view-transition-fade-in@::view-transition-new(root)@true -ua-view-transition-fade-out@::view-transition-old(box)@true -ua-view-transition-fade-out@::view-transition-old(root)@true -ua-view-transition-group-anim-box@::view-transition-group(box)@true -ua-view-transition-group-anim-root@::view-transition-group(root)@true
half 150px | 65px | matrix(1, 0, 0, 1, 40, 40)
halfold 0.5 0.5
script 0.25 ::view-transition-new(box)
hit HTML
match true 
order sync,callback,updated undefined,ready undefined,finished undefined
after auto false a
skip ready AbortError: Transition was skipped
fin  
t3 AbortError: Transition was skipped
t4 Error: x x x
dup InvalidStateError: Transition was aborted because of invalid state 
types aa,bb true false
late -ua-view-transition-fade-in | 400px none none | 400px | matrix(1, 0, 0, 1, 0, 200)
names ::view-transition-group(box) ::view-transition-group(root) ::view-transition-new(box) ::view-transition-new(box) ::view-transition-new(late) ::view-transition-new(root) ::view-transition-new(root) ::view-transition-old(box) ::view-transition-old(box) ::view-transition-old(root) ::view-transition-old(root)
null  sync,callback,updated undefined,ready undefined,finished undefined,cb2,cb3,cb4,cb5
time TimeoutError: Transition was aborted because of timeout in DOM update
END
)";

constexpr const char* kTree = R"HTML(<!doctype html><html><head><style>
body{margin:0;background:#fff} 
#p{transform:rotate(90deg) scale(2);width:40px;height:20px;position:absolute;left:100px;top:100px} #k{width:40px;height:20px;background:#0a0;view-transition-name:k}
#o{position:absolute;left:10px;top:200px;width:50px;height:50px;background:#f00;opacity:.5;view-transition-name:o} #oi{width:20px;height:20px;background:#00f;view-transition-name:oi}
::view-transition-group(*),::view-transition-old(*),::view-transition-new(*){animation-play-state:paused}
::view-transition-group(k){animation-delay:-.125s;animation-timing-function:linear}
html:active-view-transition-type(slide) #t{color:rgb(1,2,3)} html:active-view-transition #t{background:rgb(4,5,6)}
::view-transition-group(.cc){z-index:7} #c{view-transition-class:cc;view-transition-name:c;width:10px;height:10px}
#m{view-transition-name:match-element;width:9px;height:9px}
</style></head><body><div id=p><div id=k></div></div><div id=o><div id=oi></div></div><div id=t>t</div><div id=c></div><div id=m></div><div id=n style="display:none;view-transition-name:n">x</div><div style="view-transition-name:w;width:5px" id=w></div><script>
const out=[]; window.R=''; const log=(...x)=>{out.push(x.join(' '));R=out.join('\n')};
const d=document, cs=(p,...n)=>{const s=getComputedStyle(d.documentElement,p);return n.map(k=>s.getPropertyValue(k)).join(' | ')};
const names=()=>d.getAnimations().map(x=>x.effect.pseudoElement).filter((v,i,a)=>a.indexOf(v)===i).sort().join(' ');
const ev=[]; for(const t of ['animationstart','animationend','animationcancel']) d.addEventListener(t,e=>ev.push(t.slice(9)+e.pseudoElement.replace('::view-transition-','')+(e.target===d.documentElement)));
(async()=>{
 await new Promise(r=>onload=r); await new Promise(r=>setTimeout(r,200));
 const t=d.startViewTransition({types:['slide'],update(){w.remove();k.style.width='80px';o.style.left='110px'}});
 log('types',getComputedStyle(d.getElementById('t')).color,getComputedStyle(d.getElementById('t')).backgroundColor);
 t.types.delete('slide'); log('types',getComputedStyle(d.getElementById('t')).color); t.types.add('slide');
 await t.ready; 
 log(names());
 log('k',cs('::view-transition-group(k)','transform','width','height'));
 log('o',cs('::view-transition-group(o)','transform','width'),cs('::view-transition-group(oi)','transform','opacity'));
 log('c',cs('::view-transition-group(c)','z-index'),cs('::view-transition-group(k)','z-index'));
 log('w',cs('::view-transition-group(w)','width','transform'),cs('::view-transition-old(w)','animation-name'));
 log('scroll',d.elementsFromPoint(20,210).map(e=>e.tagName).join());
 o.style.width='70px'; await new Promise(r=>requestAnimationFrame(()=>setTimeout(r,60)));
 log('live',cs('::view-transition-group(o)','width'),cs('::view-transition-new(o)','width'));
 d.getAnimations().forEach(x=>x.finish()); await t.finished; log('ev',ev.length,[...new Set(ev)].sort().join());
 log('end',getComputedStyle(d.getElementById('t')).color,d.getAnimations().length);
 const u=d.startViewTransition(()=>{}); await u.ready; u.skipTransition(); await u.finished; await new Promise(r=>setTimeout(r,60)); log('cancel',ev.filter(x=>x.startsWith('cancel')).slice(0,3).join(),ev.length);
 const v=d.startViewTransition(()=>{ o.remove(); }); await v.ready; k.remove(); log('gone',await v.finished.then(()=>'ok',e=>e.name));
 const x=d.startViewTransition(()=>{throw new TypeError('bad')}); log('throw',await x.ready.catch(e=>e.message),await x.updateCallbackDone.catch(e=>e.message));
 d.documentElement.style.viewTransitionName='none'; const y=d.startViewTransition(()=>{}); await y.ready; log('noroot',names()); y.skipTransition();
 log('END');
})();
</script></body></html>
)HTML";

constexpr std::string_view kTreeSays = R"(types rgb(1, 2, 3) rgb(4, 5, 6)
types rgb(0, 0, 0)
::view-transition-group(c) ::view-transition-group(k) ::view-transition-group(match-element) ::view-transition-group(o) ::view-transition-group(oi) ::view-transition-group(root) ::view-transition-new(c) ::view-transition-new(k) ::view-transition-new(match-element) ::view-transition-new(o) ::view-transition-new(oi) ::view-transition-new(root) ::view-transition-old(c) ::view-transition-old(k) ::view-transition-old(match-element) ::view-transition-old(o) ::view-transition-old(oi) ::view-transition-old(root) ::view-transition-old(w)
k matrix(0, 2, -2, 0, 90, 120) | 60px | 20px
o matrix(1, 0, 0, 1, 10, 200) | 50px matrix(1, 0, 0, 1, 10, 200) | 1
c 7 auto
w 5px | matrix(1, 0, 0, 1, 0, 38) -ua-view-transition-fade-out
scroll HTML
live 50px 50px
ev 62 endgroup(c)true,endgroup(k)true,endgroup(match-element)true,endgroup(o)true,endgroup(oi)true,endgroup(root)true,endnew(c)true,endnew(k)true,endnew(match-element)true,endnew(o)true,endnew(oi)true,endnew(root)true,endold(c)true,endold(k)true,endold(match-element)true,endold(o)true,endold(oi)true,endold(root)true,endold(w)true,startgroup(c)true,startgroup(k)true,startgroup(match-element)true,startgroup(o)true,startgroup(oi)true,startgroup(root)true,startnew(c)true,startnew(k)true,startnew(match-element)true,startnew(o)true,startnew(oi)true,startnew(root)true,startold(c)true,startold(k)true,startold(match-element)true,startold(o)true,startold(oi)true,startold(root)true,startold(w)true
end rgb(0, 0, 0) 0
cancel  62
gone ok
throw bad bad
noroot ::view-transition-group(c) ::view-transition-group(match-element) ::view-transition-new(c) ::view-transition-new(match-element) ::view-transition-old(c) ::view-transition-old(match-element)
END
)";

// The style of one that is not there; (*) and classes name none
void test_absent_parts() {
    Browser b(100, 100, true);
    b.load_html("<style>#a { color: red }</style><div id=a>x</div>", Url::parse("http://x.test/"));
    eval(b, "var look = (e, p) => { const s = getComputedStyle(e, p); return [s.length > 0, s.width, s.display, s.color, s.animationName].join() }, a = document.getElementById('a'), d = document.documentElement");
    CHECK(eval(b, "look(d, '::view-transition-group(x)')") == "true,auto,inline,rgb(0, 0, 0),none");
    CHECK(eval(b, "look(a, '::view-transition')") == "true,auto,inline,rgb(255, 0, 0),none");
    CHECK(eval(b, "look(d, '::view-transition-group(*)') + look(d, '::view-transition-old')") == "false,,,,false,,,,");
}

// Pictures: the old one stays until the new state is there, then both are mixed
void test_pictures() {
    Browser b(100, 100, true);
    b.load_html("<style>body { margin: 0; background: #fff } #a { width: 50px; height: 50px; background: #f00; view-transition-name: a } ::view-transition-group(*), ::view-transition-old(*), ::view-transition-new(*) {"
                "animation-timing-function: linear; animation-play-state: paused; animation-delay: -.125s }</style><div id=a></div>", Url::parse("http://x.test/"));
    const auto color = [&](int x, int y) {
        b.tick_frame(true, 0.016f);
        b.render_software();
        const uint8_t* c = b.software_renderer().pixels() + (static_cast<size_t>(y) * b.software_renderer().width() + static_cast<size_t>(x)) * 4u;
        char text[32];
        std::snprintf(text, sizeof text, "%d,%d,%d", c[0], c[1], c[2]);
        return std::string(text);
    };
    CHECK(color(25, 25) == "255,0,0" && color(75, 75) == "255,255,255");
    eval(b, "var go, t = document.startViewTransition(() => { a.style = 'background: #00f; margin: 50px 0 0 50px'; return new Promise(r => go = r); }); 1");
    for (int i = 0; i < 5; ++i) b.tick_frame(true, 0.016f);
    CHECK(eval(b, "typeof go") == "function" && color(25, 25) == "255,0,0" && color(75, 75) == "255,255,255");
    eval(b, "go()");
    for (int i = 0; i < 5; ++i) b.tick_frame(true, 0.016f);
    const std::string middle = color(50, 50), corner = color(5, 5);
    CHECK((middle == "128,0,128" || middle == "127,0,128" || middle == "128,0,127" || middle == "127,0,127") && corner == "255,255,255");
    eval(b, "t.skipTransition()");
    CHECK(color(75, 75) == "0,0,255" && color(25, 25) == "255,255,255");
}

} // namespace

void run_view_transition_tests() {
    compare(kInterface, kInterfaceSays);
    compare(kTree, kTreeSays);
    test_absent_parts();
    test_pictures();
}
