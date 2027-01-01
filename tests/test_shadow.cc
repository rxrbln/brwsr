// Events and the focus across the borders of shadow trees (DOM 2.9, 4.8)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"

#include <cstdio>
#include <sstream>
#include <string>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_shadow_tests();

namespace {

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

using namespace brwsr;

// A listener notes: type, currentTarget, target, eventPhase, length of composedPath(), relatedTarget
const char* const kPage = R"HTML(<body><x-a id=host><b id=light>slotted</b></x-a><x-c id=cl></x-c>
<script>
var R=[];const nm=t=>t===null?'null':t===undefined?'undef':t===window?'window':t===document?'document':t instanceof ShadowRoot?'root('+t.host.id+')':t.id||t.nodeName;
const h=document.getElementById('host'),s=h.attachShadow({mode:'open'});s.innerHTML='<div id=outer><p id=p tabindex=0>in</p><slot id=sl></slot><x-b id=inner></x-b><input id=i></div>';
const k=s.getElementById('inner'),t=k.attachShadow({mode:'open'});t.innerHTML='<button id=btn>deep</button>';
const c=document.getElementById('cl').attachShadow({mode:'closed'});c.innerHTML='<i id=ci>c</i>';
const log=(T)=>e=>R.push([e.type,nm(e.currentTarget),nm(e.target),e.eventPhase,e.composedPath().length,e.relatedTarget===undefined?'':nm(e.relatedTarget)].join(','));
const all={window,document,body:document.body,h,light:document.getElementById('light'),s,outer:s.getElementById('outer'),sl:s.getElementById('sl'),p:s.getElementById('p'),k,t,btn:t.getElementById('btn'),cl:document.getElementById('cl'),c,ci:c.getElementById('ci')};
function on(types,nodes){for(const y of types)for(const n of nodes)for(const q of [true,false])all[n].addEventListener(y,log(),q)}
on(['x','click','mouseover','focus','focusin'],Object.keys(all));
const go=(l,f)=>{R.push('# '+l);const e=f();if(e)R.push('after '+nm(e.target)+' '+nm(e.currentTarget)+' '+e.composedPath().length)};
const ev=(n,o,C)=>()=>{const e=new (C||Event)(o&&o.type||'x',o);all[n].dispatchEvent(e);return e};
go('deep composed',ev('btn',{bubbles:true,composed:true}));go('deep composed nobubble',ev('btn',{composed:true}));go('deep not composed',ev('btn',{bubbles:true}));
go('light',ev('light',{bubbles:true}));go('light nobubble',ev('light',{}));go('host itself',ev('h',{bubbles:true}));
go('closed',ev('ci',{bubbles:true,composed:true}));
go('over in to in',ev('btn',{type:'mouseover',bubbles:true,composed:true,relatedTarget:all.p},MouseEvent));
go('over in to out',ev('p',{type:'mouseover',bubbles:true,composed:true,relatedTarget:document.body},MouseEvent));
go('over light to in',ev('light',{type:'mouseover',bubbles:true,composed:true,relatedTarget:all.p},MouseEvent));
go('click()',()=>{all.btn.click()});
go('focus()',()=>{all.p.focus()});R.push('active '+nm(document.activeElement)+' '+nm(s.activeElement)+' '+nm(t.activeElement)+' '+nm(c.activeElement));
go('focus deep',()=>{all.btn.focus()});R.push('active '+nm(document.activeElement)+' '+nm(s.activeElement)+' '+nm(t.activeElement));
</script>)HTML";

// What Chromium notes for it
const char* const kSeen = R"(# deep composed
x,window,host,1,10,
x,document,host,1,10,
x,BODY,host,1,10,
x,host,host,2,10,
x,root(host),inner,1,10,
x,outer,inner,1,10,
x,inner,inner,2,10,
x,root(inner),btn,1,10,
x,btn,btn,2,10,
x,btn,btn,2,10,
x,root(inner),btn,3,10,
x,inner,inner,2,10,
x,outer,inner,3,10,
x,root(host),inner,3,10,
x,host,host,2,10,
x,BODY,host,3,10,
x,document,host,3,10,
x,window,host,3,10,
after host null 0
# deep composed nobubble
x,window,host,1,10,
x,document,host,1,10,
x,BODY,host,1,10,
x,host,host,2,10,
x,root(host),inner,1,10,
x,outer,inner,1,10,
x,inner,inner,2,10,
x,root(inner),btn,1,10,
x,btn,btn,2,10,
x,btn,btn,2,10,
x,inner,inner,2,10,
x,host,host,2,10,
after host null 0
# deep not composed
x,root(inner),btn,1,2,
x,btn,btn,2,2,
x,btn,btn,2,2,
x,root(inner),btn,3,2,
after null null 0
# light
x,window,light,1,9,
x,document,light,1,9,
x,BODY,light,1,9,
x,host,light,1,9,
x,root(host),light,1,9,
x,outer,light,1,9,
x,sl,light,1,9,
x,light,light,2,9,
x,light,light,2,9,
x,sl,light,3,9,
x,outer,light,3,9,
x,root(host),light,3,9,
x,host,light,3,9,
x,BODY,light,3,9,
x,document,light,3,9,
x,window,light,3,9,
after light null 0
# light nobubble
x,window,light,1,9,
x,document,light,1,9,
x,BODY,light,1,9,
x,host,light,1,9,
x,root(host),light,1,9,
x,outer,light,1,9,
x,sl,light,1,9,
x,light,light,2,9,
x,light,light,2,9,
after light null 0
# host itself
x,window,host,1,5,
x,document,host,1,5,
x,BODY,host,1,5,
x,host,host,2,5,
x,host,host,2,5,
x,BODY,host,3,5,
x,document,host,3,5,
x,window,host,3,5,
after host null 0
# closed
x,window,cl,1,5,
x,document,cl,1,5,
x,BODY,cl,1,5,
x,cl,cl,2,5,
x,root(cl),ci,1,7,
x,ci,ci,2,7,
x,ci,ci,2,7,
x,root(cl),ci,3,7,
x,cl,cl,2,5,
x,BODY,cl,3,5,
x,document,cl,3,5,
x,window,cl,3,5,
after cl null 0
# over in to in
mouseover,root(host),inner,1,5,p
mouseover,outer,inner,1,5,p
mouseover,inner,inner,2,5,p
mouseover,root(inner),btn,1,5,p
mouseover,btn,btn,2,5,p
mouseover,btn,btn,2,5,p
mouseover,root(inner),btn,3,5,p
mouseover,inner,inner,2,5,p
mouseover,outer,inner,3,5,p
mouseover,root(host),inner,3,5,p
after null null 0
# over in to out
mouseover,window,host,1,8,BODY
mouseover,document,host,1,8,BODY
mouseover,BODY,host,1,8,BODY
mouseover,host,host,2,8,BODY
mouseover,root(host),p,1,8,BODY
mouseover,outer,p,1,8,BODY
mouseover,p,p,2,8,BODY
mouseover,p,p,2,8,BODY
mouseover,outer,p,3,8,BODY
mouseover,root(host),p,3,8,BODY
mouseover,host,host,2,8,BODY
mouseover,BODY,host,3,8,BODY
mouseover,document,host,3,8,BODY
mouseover,window,host,3,8,BODY
after host null 0
# over light to in
mouseover,window,light,1,9,host
mouseover,document,light,1,9,host
mouseover,BODY,light,1,9,host
mouseover,host,light,1,9,host
mouseover,root(host),light,1,9,p
mouseover,outer,light,1,9,p
mouseover,sl,light,1,9,p
mouseover,light,light,2,9,host
mouseover,light,light,2,9,host
mouseover,sl,light,3,9,p
mouseover,outer,light,3,9,p
mouseover,root(host),light,3,9,p
mouseover,host,light,3,9,host
mouseover,BODY,light,3,9,host
mouseover,document,light,3,9,host
mouseover,window,light,3,9,host
after light null 0
# click()
click,window,host,1,10,null
click,document,host,1,10,null
click,BODY,host,1,10,null
click,host,host,2,10,null
click,root(host),inner,1,10,null
click,outer,inner,1,10,null
click,inner,inner,2,10,null
click,root(inner),btn,1,10,null
click,btn,btn,2,10,null
click,btn,btn,2,10,null
click,root(inner),btn,3,10,null
click,inner,inner,2,10,null
click,outer,inner,3,10,null
click,root(host),inner,3,10,null
click,host,host,2,10,null
click,BODY,host,3,10,null
click,document,host,3,10,null
click,window,host,3,10,null
# focus()
focus,window,host,1,8,null
focus,document,host,1,8,null
focus,BODY,host,1,8,null
focus,host,host,2,8,null
focus,root(host),p,1,8,null
focus,outer,p,1,8,null
focus,p,p,2,8,null
focus,p,p,2,8,null
focus,host,host,2,8,null
focusin,window,host,1,8,null
focusin,document,host,1,8,null
focusin,BODY,host,1,8,null
focusin,host,host,2,8,null
focusin,root(host),p,1,8,null
focusin,outer,p,1,8,null
focusin,p,p,2,8,null
focusin,p,p,2,8,null
focusin,outer,p,3,8,null
focusin,root(host),p,3,8,null
focusin,host,host,2,8,null
focusin,BODY,host,3,8,null
focusin,document,host,3,8,null
focusin,window,host,3,8,null
active host p null null
# focus deep
focus,root(host),inner,1,5,p
focus,outer,inner,1,5,p
focus,inner,inner,2,5,p
focus,root(inner),btn,1,5,p
focus,btn,btn,2,5,p
focus,btn,btn,2,5,p
focus,inner,inner,2,5,p
focusin,root(host),inner,1,5,p
focusin,outer,inner,1,5,p
focusin,inner,inner,2,5,p
focusin,root(inner),btn,1,5,p
focusin,btn,btn,2,5,p
focusin,btn,btn,2,5,p
focusin,root(inner),btn,3,5,p
focusin,inner,inner,2,5,p
focusin,outer,inner,3,5,p
focusin,root(host),inner,3,5,p
active host inner btn)";

void test_event_paths() {
    Browser b(800, 600, true);
    b.load_html(kPage, Url::parse("http://127.0.0.1:1/page"));
    std::string got;
    CHECK(b.js_engine().eval("R.join('\\n')", &got));
    std::istringstream ours(got), wanted(kSeen);
    std::string a, w, part;
    while (std::getline(wanted, w)) {
        if (w.starts_with("# ")) part = w;
        const bool same = std::getline(ours, a) && a == w;
        if (!same) std::fprintf(stderr, "  %s\n    got:  %s\n    want: %s\n", part.c_str(), a.c_str(), w.c_str());
        CHECK(same);
    }
    CHECK(!std::getline(ours, a));
}

// <html> and <body> in a shadow tree are boxes like others: they set neither rem nor the scrolling of the page
void test_html_in_shadow_tree() {
    Browser b(800, 600, true);
    b.load_html("<!doctype html><x-a></x-a><script>const s = document.querySelector('x-a').attachShadow({mode: 'open'});"
                "s.append(document.createElement('html')); s.firstChild.append(document.createElement('body')); s.firstChild.style.fontSize = '40px';"
                "s.firstChild.firstChild.innerHTML = '<p style=\"width:2rem;margin:0\">x</p>';</script>", Url::parse("http://127.0.0.1:1/page"));
    std::string got;
    CHECK(b.js_engine().eval("s.querySelector('p').offsetWidth", &got) && got == "32");
}

// CSS Properties and Values 5.1: what CSS.registerProperty() takes, and what the values compute to; the results are Chromium's
void test_register_property() {
    Browser b(1280, 744, true);
    b.load_html(R"HTML(<!doctype html><style>@property --c{syntax:"<color>";inherits:true;initial-value:red}#a{--len:10px;--c:bad;--any:x}#b{width:var(--len2)}#a #k{--neg:5em}</style><div id=a style="font-size:20px"><p id=k>k</p></div><div id=b>b</div><script>var R=()=>{const out=[],t=(...d)=>{for(const x of d){let r;try{r=CSS.registerProperty(x);r=r===undefined?'ok':r}catch(e){r=e.name}out.push(r)}},g=(e,p)=>'['+getComputedStyle(e).getPropertyValue(p)+']';
t({name:'--len',syntax:'<length>',inherits:false,initialValue:'3px'},
{name:'--len',syntax:'*',inherits:false},
{name:'--len2',syntax:'<length>',inherits:false,initialValue:'33px'});
out.push(g(a,'--len'),g(k,'--len'),g(b,'--len2'),g(b,'width'));
t({name:'len3',inherits:true},
{name:'--x1'},
{inherits:true},
{name:'--x2',inherits:true},
{name:'--x3',syntax:'<length>',inherits:true},
{name:'--x4',syntax:'<length>',inherits:true,initialValue:'5em'},
{name:'--x5',syntax:'<length>',inherits:true,initialValue:'red'},
{name:'--x6',syntax:'<foo>',inherits:true,initialValue:'red'},
{name:'--x7',syntax:'',inherits:true,initialValue:'red'},
{name:'--x8',syntax:'<length> | auto',inherits:true,initialValue:'auto'},
{name:'--x9',syntax:'<length>+',inherits:true,initialValue:'1px 2px'},
{name:'--y1',syntax:'<color>#',inherits:true,initialValue:'red, blue'},
{name:'--y2',syntax:'*',inherits:true,initialValue:'var(--z)'},
{name:'--y3',syntax:'<transform-list>+',inherits:true,initialValue:'none'},
{name:'--y4',syntax:'<length> |',inherits:true,initialValue:'1px'},
{name:'--y5',syntax:'initial',inherits:true,initialValue:'initial'},
{name:'--y6',syntax:'<length>',inherits:true,initialValue:'5vw'},
{name:'--y7',syntax:'<length>',inherits:true,initialValue:'1rem'},
{name:'--y8',syntax:'big | bigger',inherits:true,initialValue:'BIG'},
{name:'--y9',syntax:'<length>+',inherits:true,initialValue:'1px, 2px'},
{name:'--z1',syntax:'<integer>',inherits:true,initialValue:'1.5'},
{name:'--z2',syntax:'*',inherits:true},
{name:'--z3',syntax:' <number> ',inherits:0,initialValue:' 4 '},
{name:'--neg',syntax:'<length>',inherits:true,initialValue:'0px'},
{name:'--z4',syntax:'<length>',inherits:true,initialValue:'calc(1px + 2em)'},
{name:'--',inherits:true});
t({name:'--c',syntax:'<color>',inherits:true,initialValue:'blue'});
out.push(g(a,'--c'),g(a,'--neg'),g(k,'--neg'),g(b,'--z3'),g(b,'--x9'));for(const v of [[],[1],[{name:'--q',inherits:true,syntax:null}]])try{CSS.registerProperty(...v);out.push('ok')}catch(e){out.push(e.name)}out.push(CSS.registerProperty.length,CSS.registerProperty.name);
return out.join(' ')}</script>)HTML", Url::parse("http://127.0.0.1:1/page"));
    std::string got;
    CHECK(b.js_engine().eval("R()", &got));
    std::istringstream ours(got), wanted("ok InvalidModificationError ok [10px] [3px] [33px] [33px] SyntaxError TypeError TypeError ok SyntaxError SyntaxError SyntaxError SyntaxError SyntaxError ok ok ok SyntaxError SyntaxError SyntaxError SyntaxError ok SyntaxError SyntaxError SyntaxError SyntaxError ok ok ok SyntaxError SyntaxError ok [rgb(0, 0, 255)] [0px] [100px] [4] [1px 2px] TypeError TypeError SyntaxError 1 registerProperty");
    std::string a, w;
    for (int n = 1; std::getline(wanted, w, ' '); ++n) {
        const bool same = std::getline(ours, a, ' ') && a == w;
        if (!same) std::fprintf(stderr, "  registerProperty, word %d: got %s, want %s\n", n, a.c_str(), w.c_str());
        CHECK(same);
    }
    CHECK(!std::getline(ours, a, ' '));
}

} // namespace

void run_shadow_tests() {
    test_register_property();
    test_event_paths();
    test_html_in_shadow_tree();
}
