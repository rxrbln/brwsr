// The geometry of SVG elements for scripts, all values are those of Chromium, except for lengths around circles, which it only estimates
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "file_server.h"
#include "gfx/paint.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <string>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_svg_dom_tests();

using namespace brwsr;

namespace {

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

// A font with only an A of 700 units, 600 wide and 800 high, in an em of 1000
constexpr const char* kFont = "data:font/ttf;base64,AAEAAAAKAAAAAAAAT1MvMgAAAAAAAACsAAAATmNtYXAAAAAAAAAA/AAAAChnbHlmAAAAAAAAASQAAAAiaGVhZAAAAAAAAAFIAAAANmhoZWEAAAAAAAABgAAAACRobXR4AAAAAAAAAaQAAAAIbG9jYQAAAAAAAAGsAAAADG1heHAAAAAAAAABuAAAACBuYW1lAAAAAAAAAdgAAAAGcG9zdAAAAAAAAAHgAAAAIAAAAfQBkAAFAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAEAAQQBBAyD/OAAAAyAAyAAAAAAAAQADAAoAAAAMAAwAAAAAABwAAAAAAAAAAQAAAEEAAABBAAAAAQABAAAAAAJYAyAAAwAAAQEBAQAAAlgAAP2oAAAAAAMgAAAAAAABAAAAAAAAAAAAAF8PPPUAAAPoAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAEAAAAAAAEAAAMg/zgAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAACAfQAAAK8AAAAAAAAAAAAAAAAACIAAQAAAAIAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAABgAAAAMAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=";
constexpr const char* kPage = R"_(<!doctype html><style>@font-face{font-family:F;src:url(FONT)} body{margin:0}svg{display:block}text{font:20px F}</style>
<svg id=s width=200 height=100 viewBox="0 0 100 50"><g id=g transform="translate(10 5)"><rect id=r x=5 y=5 width=20 height=10 stroke="red" stroke-width=4 /><circle id=c cx=40 cy=10 r=5 transform="rotate(90 40 10) scale(2)" /><path id=p d="M0 0H30V40"/></g>
<svg id=n x=50 y=10 width=40 height=20 viewBox="0 0 80 40"><rect id=nr width=8 height=8 /><use id=u href="#nr" x=4 y=6 /></svg><line id=l x1=1 y1=2 x2=4 y2=6 /><polyline id=pl points="0 0 3 4 3 10"/><ellipse id=el cx=10 cy=10 rx=8 ry=4 /><path id=arc pathLength=100 d="M0 0A10 10 0 0 1 20 0"/><defs id=d><rect id=dr width=7 height=9 /></defs><rect id=no display=none width=7 height=9 /></svg>
<svg id=t width=300 height=200><text id=a x=10 y=50>AA<tspan id=b dx=5 dy=-3>A</tspan> A</text><text id=m x=100 y=80 text-anchor=middle letter-spacing=2>AAA</text><text id=w x=10 y=100 textLength=100>AAA</text><path id=q d="M10 120V190"/><text id=tp><textPath id=tq href="#q" startOffset=10>AA</textPath></text><text id=e></text><text id=sp x=5 y=180>  A   A </text><text id=ro x=50 y=150 transform="scale(2)">A</text></svg>
<div style="margin:10px;transform:scale(2);transform-origin:0 0;width:60px;height:30px"><svg id=h width=60 height=30 style="padding:3px;border:2px solid"><rect id=hr x=1 y=2 width=3 height=4 /></svg></div>
<svg id=hid style="display:none"><rect id=hi width=5 height=5 /><text id=ht>A</text><path id=hp d="M0 0H9"/></svg>)_";
constexpr const char* kScript = R"_(const $=i=>document.getElementById(i),f=v=>typeof v==='number'?+v.toFixed(2):v,bb=i=>{const b=$(i).getBBox();return [b.x,b.y,b.width,b.height].map(f).join(' ')};
const mx=m=>m?[m.a,m.b,m.c,m.d,m.e,m.f].map(f).join(' '):String(m),br=i=>{const b=$(i).getBoundingClientRect();return [b.x,b.y,b.width,b.height].map(f).join(' ')},pt=p=>f(p.x)+' '+f(p.y);
const er=g=>{try{return f(g())}catch(e){return e.name}};
const tx=i=>{const t=$(i),n=t.getNumberOfChars(),o=[n,f(t.getComputedTextLength())];for(let k=0;k<n;k++){const e=t.getExtentOfChar(k);o.push([pt(t.getStartPositionOfChar(k)),pt(t.getEndPositionOfChar(k)),[e.x,e.y,e.width,e.height].map(f).join(' '),f(t.getRotationOfChar(k))].join('/'))}return o.join(' ; ')};
function R(){const o=[];
for(const i of ['r','c','p','g','n','nr','u','l','pl','el','arc','s','d','dr','no','a','b','m','w','tp','tq','e','sp','ro','hr','hi','ht'])o.push('bb '+i+': '+er(()=>bb(i)));
for(const i of ['r','c','g','n','nr','u','s','hr','h','hi','dr','tp'])o.push('ctm '+i+': '+er(()=>mx($(i).getCTM()))),o.push('scr '+i+': '+er(()=>mx($(i).getScreenCTM())));
for(const i of ['r','c','g','n','nr','u','s','a','b','tp','ro','hr','dr','no','l','d','hi'])o.push('rect '+i+': '+er(()=>br(i)));
for(const i of ['p','r','c','l','pl','el','arc','hp'])o.push('len '+i+': '+er(()=>$(i).getTotalLength())+' '+er(()=>pt($(i).getPointAtLength(7)))+' '+er(()=>pt($(i).getPointAtLength(1e4)))+' '+er(()=>pt($(i).getPointAtLength(-3))));
const x=document.createElementNS('http://www.w3.org/2000/svg','path');x.setAttribute('d','M0 0L3 4');o.push('new '+er(()=>x.getTotalLength())+' '+er(()=>{const b=x.getBBox();return b.width+' '+b.height})+' '+er(()=>mx(x.getCTM())));
for(const i of ['a','b','m','w','tp','tq','e','sp','ro','ht'])o.push('text '+i+': '+er(()=>tx(i)));
o.push('sub '+[er(()=>$('a').getSubStringLength(1,2)),er(()=>$('a').getSubStringLength(1,99)),er(()=>$('a').getSubStringLength(9,1)),er(()=>$('a').getSubStringLength(0,0)),er(()=>$('a').getStartPositionOfChar(5)),er(()=>$('e').getStartPositionOfChar(0)),er(()=>$('a').getSubStringLength(-1,1))].join());
o.push('at '+[[12,45],[26,45],[40,45],[0,0],[44,45],[22.5,45]].map(([X,Y])=>er(()=>$('a').getCharNumAtPosition({x:X,y:Y}))).join());
o.push('cls '+['a','b','tq','r','n','u'].map(i=>{const c=[];for(let p=Object.getPrototypeOf($(i));p&&p.constructor.name!=='SVGElement';p=Object.getPrototypeOf(p))c.push(p.constructor.name);return c.join('<')}).join());
o.push('own '+['r','n','nr','s','b'].map(i=>['ownerSVGElement','viewportElement','nearestViewportElement','farthestViewportElement'].map(k=>{const v=$(i)[k];return v===undefined?'u':v===null?'null':v.id}).join('/')).join());
o.push('typ '+[typeof $('a').selectSubString,er(()=>SVGTextContentElement.LENGTHADJUST_SPACING),er(()=>$('a').getBBox===SVGGraphicsElement.prototype.getBBox),er(()=>'getBBox' in $('d')),er(()=>'getBBox' in document.createElementNS('http://www.w3.org/2000/svg','stop')),typeof SVGMatrix,typeof SVGPoint,typeof SVGRect].join());
return o.join('\n')})_";
constexpr const char* kWant = R"_(bb r: 5 5 20 10
bb c: 35 5 10 10
bb p: 0 0 30 40
bb g: 0 0 40 60
bb n: 0 0 12 14
bb nr: 0 0 8 8
bb u: 4 6 8 8
bb l: 1 2 3 4
bb pl: 0 0 3 10
bb el: 2 6 16 8
bb arc: 0 -10 20 10
bb s: 0 -10 56 75
bb d: 0 0 7 9
bb dr: 0 0 7 9
bb no: 0 0 0 0
bb a: 10 31 67.36 23
bb b: 43 31 14 20
bb m: 76 64 48 20
bb w: 10 84 100 20
bb tp: 6 130 20 28
bb tq: 6 130 20 28
bb e: 0 0 0 0
bb sp: 5 164 34.36 20
bb ro: 50 134 14 20
bb hr: 1 2 3 4
bb hi: 0 0 0 0
bb ht: 0 0 0 0
ctm r: 2 0 0 2 20 10
scr r: 2 0 0 2 20 10
ctm c: 0 4 -4 0 120 -50
scr c: 0 4 -4 0 120 -50
ctm g: 2 0 0 2 20 10
scr g: 2 0 0 2 20 10
ctm n: 1 0 0 1 100 20
scr n: 1 0 0 1 100 20
ctm nr: 0.5 0 0 0.5 50 10
scr nr: 1 0 0 1 100 20
ctm u: 0.5 0 0 0.5 50 10
scr u: 1 0 0 1 100 20
ctm s: 2 0 0 2 0 0
scr s: 2 0 0 2 0 0
ctm hr: 1 0 0 1 0 0
scr hr: 2 0 0 2 20 320
ctm h: 1 0 0 1 0 0
scr h: 2 0 0 2 20 320
ctm hi: 1 0 0 1 0 0
scr hi: 1 0 0 1 0 0
ctm dr: 2 0 0 2 0 0
scr dr: 2 0 0 2 0 0
ctm tp: 1 0 0 1 0 0
scr tp: 1 0 0 1 0 100
rect r: 30 20 40 20
rect c: 60 90 40 40
rect g: 20 10 80 120
rect n: 100 20 12 14
rect nr: 100 20 8 8
rect u: 104 26 8 8
rect s: 0 0 200 100
rect a: 10 131 67.36 23
rect b: 43 131 14 20
rect tp: 6 230 20 28
rect ro: 100 368 28 40
rect hr: 22 324 6 8
rect dr: 0 0 0 0
rect no: 0 0 0 0
rect l: 2 4 6 8
rect d: 0 0 0 0
rect hi: 0 0 0 0
len p: 70 7 0 30 40 0 0
len r: 60 12 5 5 5 5 5
len c: 31.42 40.85 14.93 45 10 45 10
len l: 5 4 6 4 6 1 2
len pl: 11 3 6 3 10 0 0
len el: 38.75 12.67 13.77 18 10 18 10
len arc: 31.42 2.35 -6.44 20 0 0 0
len hp: 9 7 0 9 0 0 0
new 5 0 0 1 0 0 1 0 0
text a: 5 ; 62.36 ; 10 50/24 50/10 34 14 20/0 ; 23.98 50/38 50/23.98 34 14.02 20/0 ; 43 47/57 47/43 31 14 20/0 ; 57 47/63.36 47/57 31 6.36 20/0 ; 63.34 47/77.36 47/63.34 31 14.02 20/0
text b: 1 ; 14 ; 43 47/57 47/43 31 14 20/0
text m: 3 ; 48 ; 76 80/92 80/76 64 16 20/0 ; 91.98 80/108 80/91.98 64 16.02 20/0 ; 107.98 80/124 80/107.98 64 16.02 20/0
text w: 3 ; 42 ; 10 100/24 100/10 84 14 20/0 ; 53 100/67 100/53 84 14 20/0 ; 96 100/110 100/96 84 14 20/0
text tp: 2 ; 28 ; 10 130/10 144/6 130 20 14/90 ; 10 144/10 158/6 144 20 14/90
text tq: 2 ; 28 ; 10 130/10 144/6 130 20 14/90 ; 10 144/10 158/6 144 20 14/90
text e: 0 ; 0
text sp: 3 ; 34.36 ; 5 180/19 180/5 164 14 20/0 ; 18.98 180/25.36 180/18.98 164 6.38 20/0 ; 25.34 180/39.36 180/25.34 164 14.02 20/0
text ro: 1 ; 14 ; 50 150/64 150/50 134 14 20/0
text ht: 0 ; 0
sub 28.02,48.38,IndexSizeError,0,IndexSizeError,IndexSizeError,IndexSizeError
at 0,1,-1,-1,2,0
cls SVGTextElement<SVGTextPositioningElement<SVGTextContentElement<SVGGraphicsElement,SVGTSpanElement<SVGTextPositioningElement<SVGTextContentElement<SVGGraphicsElement,SVGTextPathElement<SVGTextContentElement<SVGGraphicsElement,SVGRectElement<SVGGeometryElement<SVGGraphicsElement,SVGSVGElement<SVGGraphicsElement,SVGUseElement<SVGGraphicsElement
own s/s/s/s,s/s/s/s,n/n/n/s,null/null/null/null,t/t/t/t
typ function,1,true,true,false,function,function,function
)_";

// The same words, and numbers that differ by less than a tenth
bool alike(const std::string& a, const std::string& b) {
    std::string x = a, y = b;
    for (std::string* s : {&x, &y}) for (char& c : *s) if (c == '/' || c == ',') c = ' ';
    std::istringstream l(x), r(y);
    std::string u, v;
    while (l >> u) {
        if (!(r >> v)) return false;
        if (u == v) continue;
        char *e = nullptr, *f = nullptr;
        const double m = std::strtod(u.c_str(), &e), n = std::strtod(v.c_str(), &f);
        if (*e || *f || std::fabs(m - n) > 0.1) return false;
    }
    return !(r >> v);
}

// <image> with a file of its own, and after a change; it also tells when the file is there
void test_remote_images() {
    const auto file = [](const char* color) { return File{"image/svg+xml", std::string("<svg xmlns='http://www.w3.org/2000/svg' width='10' height='10'><rect width='10' height='10' fill='") + color + "'/></svg>"}; };
    const FileServer server({{"/a.svg", file("#f00")}, {"/b.svg", file("#00f")},
                             {"/p", {"text/html", "<!doctype html><body style='margin:0'><script>var told = []</script><svg width=80 height=20 style='display:block'><defs><filter id=f x=0 y=0 width=1 height=1 color-interpolation-filters=sRGB><feImage id=e href=b.svg /></filter><image id=d href=b.svg width=20 height=20 /></defs>"
                                                  "<image id=i href=a.svg width=20 height=20 onload='told.push(1)' /><image x=20 xlink:href=none.svg width=20 height=20 onerror='told.push(2)' /><use href='#d' x=40 /><rect x=60 width=20 height=20 fill=lime filter='url(#f)'/></svg>"}}});
    Browser b(80, 20, true);
    b.navigate(server.origin + "/p");
    const auto colors = [&] {
        for (int i = 0; i < 3; ++i) b.update();
        b.render_software();
        std::string out;
        for (int x = 10; x < 80; x += 20) {
            const uint8_t* c = b.software_renderer().pixels() + (10 * 80 + x) * 4;
            out += c[0] && c[2] ? '-' : c[0] ? 'r' : 'b';
        }
        return out;
    };
    CHECK(colors() == "r-bb");
    std::string out, err;
    CHECK(b.js_engine().eval("i.setAttribute('href', 'b.svg'); e.setAttribute('href', 'a.svg'); told.sort().join()", &out, &err) && out == "1,2");
    CHECK(colors() == "b-br");
}

// The root element makes a file an SVG picture, whatever comes before it
void test_files_with_a_doctype() {
    const std::string head = "<?xml version=\"1.0\"?>\n<!--" + std::string(600, ' ') + "-->\n<!DOCTYPE svg PUBLIC \"-//W3C//DTD SVG 1.1//EN\" \"svg11.dtd\" [\n"
                             "<!ENTITY ns \"http://www.w3.org/2000/svg\"><!ENTITY st0 \"fill:#FF0000;\">]>\n";
    FileServer server({{"/a.svg", {"image/svg+xml", head + "<svg xmlns=\"&ns;\" width=\"20\" height=\"10\"><rect style=\"&st0;\" width=\"20\" height=\"10\"/></svg>"}},
                       {"/b.svg", {"image/svg+xml", "<x><svg width=\"20\" height=\"10\"/></x>"}}});
    Browser b(60, 20, true);
    b.load_html("<!doctype html><style>body{margin:0}img{display:block}</style><img src=a.svg><img src=b.svg>", Url::parse(server.origin + "/"));
    for (int i = 0; i < 3; ++i) { b.tick_frame(true, 0.016f); b.update(); }
    std::string out, err;
    CHECK(b.js_engine().eval("[...document.images].map(i => i.naturalWidth).join()", &out, &err) && out == "20,0");
    b.render_software();
    const uint8_t* c = b.software_renderer().pixels() + (5 * 60 + 10) * 4;
    CHECK(c[0] == 255 && c[1] == 0 && c[2] == 0);
}

// HTML in an <svg>: a box of the page with the matrix of the <foreignObject>, or a part of the picture below a clip or opacity
void test_foreign_objects() {
    Browser b(200, 300, true);
    b.load_html(R"_(<!doctype html><style>body{margin:0}svg{display:block}div{height:100%}</style>
<svg width=200 height=100 viewBox="0 0 100 50"><rect width=100 height=50 fill=blue /><g transform="translate(5 0)"><foreignObject x=5 y=10 width=40 height=20><div id=a style="background:red;position:relative"><i id=i style="position:absolute;right:0;top:0;width:5px;height:5px"></i><p style="margin:0;width:90px;height:5px;background:lime"></p></div></foreignObject></g></svg>
<svg width=200 height=100><clipPath id=c><circle cx=50 cy=50 r=30 /></clipPath><g clip-path="url(#c)"><foreignObject x=-500 y=-500 width=1000 height=1000 transform="matrix(0 .1 -.1 0 50 50)"><div style="background:linear-gradient(90deg,red 50%,blue 50%)"></div></foreignObject></g>
<g opacity=.5><foreignObject x=100 width=40 height=100><div style="background:red"></div></foreignObject></g><foreignObject x=150 width=50 height=50 style="display:none"><div style="background:red"></div></foreignObject><defs><foreignObject width=200 height=100><div style="background:red"></div></foreignObject></defs></svg>)_", Url::parse("https://svg.test/"));
    b.update();
    std::string out, err;
    b.js_engine().eval("[a, i].map(e => { const r = e.getBoundingClientRect(); return [r.x, r.y, r.width, r.height].join() }).join(' ') + ' ' + document.elementFromPoint(40, 50).id + getComputedStyle(a.parentNode).display", &out, &err);
    CHECK(out == "20,20,80,40 90,20,10,10 ablock");
    b.render_software();
    const auto color = [&](int x, int y) {
        const uint8_t* c = b.software_renderer().pixels() + (y * 200 + x) * 4;
        char hex[8];
        std::snprintf(hex, sizeof hex, "%02x%02x%02x", c[0], c[1], c[2]);
        return std::string(hex);
    };
    CHECK(color(50, 45) == "ff0000" && color(15, 45) == "0000ff" && color(50, 25) == "00ff00" && color(110, 25) == "0000ff"); // cut off at its box
    CHECK(color(50, 130) == "ff0000" && color(50, 170) == "0000ff" && color(22, 122) == "ffffff");
    const std::string half = color(120, 150);
    CHECK(half == "ff8080" || half == "ff7f7f");
    CHECK(color(170, 125) == "ffffff");
}

void test_geometry() {
    std::string page = kPage;
    page.replace(page.find("FONT"), 4, kFont);
    Browser b(1280, 744, true);
    b.load_html(page, Url::parse("https://svg.test/"));
    for (int i = 0; i < 3; ++i) {
        b.update();
        b.render_software();
    }
    std::string out, err;
    CHECK(b.js_engine().eval(std::string(kScript) + "R()", &out, &err));
    if (!err.empty()) std::fprintf(stderr, "  %s\n", err.c_str());
    std::istringstream got(out), want(kWant);
    std::string g, w;
    while (std::getline(want, w)) {
        g.clear();
        std::getline(got, g);
        const bool same = alike(g, w);
        if (!same) std::fprintf(stderr, "  got:  %s\n  want: %s\n", g.c_str(), w.c_str());
        CHECK(same);
    }
}

// Attributes take the variables of elements around the <svg>, also when these change
void test_variables_from_outside() {
    Browser b(300, 200, true);
    b.load_html(R"_(<!DOCTYPE html><style>.v { --c: lime }</style><div id=d style="--c:blue"><svg id=s width=50 height=50><g><rect width=50 height=50 fill="var(--c)"/></g></svg><svg id=u width=50 height=50><use href="#s"/></svg></div>)_", Url::parse("https://svg.test/"));
    const auto color = [&](const char* js, const char* id) {
        std::string out, err;
        CHECK(b.js_engine().eval(js, &out, &err));
        b.update();
        b.render_software();
        const LayoutBox* const box = b.layout_root()->find_box(b.document()->get_element_by_id(id));
        const uint8_t* const p = b.software_renderer().pixels() + (static_cast<size_t>(box->padding_box().y + 25) * static_cast<size_t>(b.software_renderer().width()) + static_cast<size_t>(box->padding_box().x + 25)) * 4u;
        return (p[0] > 127 ? 4 : 0) | (p[1] > 127 ? 2 : 0) | (p[2] > 127 ? 1 : 0);
    };
    for (const char* id : {"s", "u"}) {
        const int blue = color("d.style = '--c:blue'; d.className = ''", id), red = color("d.style.setProperty('--c', 'red')", id), lime = color("d.removeAttribute('style'); d.className = 'v'", id);
        CHECK(blue == 1 || blue == 4); // by the order of the bytes
        CHECK(red == 5 - blue);
        CHECK(lime == 2);
    }
}

// A script that moves, turns or fades an <svg> leaves its picture as it is; what the picture takes from the style draws it again
void test_style_of_the_outer_svg() {
    Browser b(300, 200, true);
    b.load_html(R"_(<!DOCTYPE html><svg id=s width=100 height=50 style="color:red;--c:blue"><rect width=40 height=40 fill=currentColor /><rect x=40 width=20 height=40 fill="var(--c)"/><rect id=r x=60 width=20 height=40 /><text y=45>x</text></svg>
<svg width=100 height=50><use href="#s"/></svg>)_", Url::parse("https://svg.test/"));
    const Node* const svg = b.document()->get_element_by_id("s");
    const auto shown = [&](const std::string& js) {
        std::string out, err;
        CHECK(b.js_engine().eval(js, &out, &err));
        b.update();
        b.render_software();
        DisplayList dl;
        build_display_list(b.layout_root(), dl, false);
        const LayoutBox* box = b.layout_root()->find_box(svg);
        return box ? box->image : nullptr;
    };
    auto now = shown("0");
    CHECK(now && now->has_content());
    for (const char* js : {"s.style.transform='rotate(20deg)'", "s.style.opacity='.5'", "s.style.position='relative';s.style.left='5px'", "s.style.margin='3px'", "s.style.zIndex=2", "s.style.willChange='transform'", "document.body.style.cssText='cursor:pointer;pointer-events:none'",
                           "s.setAttribute('style','color:red;--c:blue;translate:4px;mask:none')"}) {
        const auto next = shown(js);
        if (next != now) std::fprintf(stderr, "  drawn again: %s\n", js);
        CHECK(next == now);
    }
    for (const char* js : {"s.style.color='lime'", "s.style.setProperty('--c','aqua')", "s.style.fill='teal'", "s.style.stroke='black'", "s.style.fontSize='30px'", "r.style.opacity='.5'", "s.setAttribute('viewBox','0 0 50 25')"}) {
        const auto next = shown(js);
        if (!next || next == now || next->rgba == now->rgba) std::fprintf(stderr, "  not drawn again: %s\n", js);
        CHECK(next && next != now && next->rgba != now->rgba);
        now = next;
    }
}

// After a change somewhere in the page all its pictures look as on a page that had it from the start
void test_pictures_after_changes() {
    Browser live(400, 200, true), fresh(400, 200, true);
    live.load_html("<!DOCTYPE html><style>@font-face { font-family: F; src: url(" + std::string(kFont) + R"_() } svg { width: 50px; height: 50px } text { font-family: F } .on rect { fill: lime } .v { --c: blue }</style>
<svg id=a><rect id=r width=20 height=20 /></svg><svg id=b><g><svg id=n><circle id=c cx=20 cy=20 r=9 /></svg></g></svg><svg id=u><use href="#r"/><use href="#late"/></svg><svg id=p><defs><linearGradient id=g><stop id=st stop-color=red /></linearGradient></defs>
<rect width=40 height=40 fill="url(#g)"/></svg><div id=d style="font-size:20px"><svg id=t><text y=30>AA</text></svg><svg id=v><rect width=30 height=30 fill="var(--c)"/></svg></div>)_", Url::parse("https://svg.test/"));
    const auto picture = [](Browser& b) {
        b.update();
        b.render_software();
        const uint8_t* const from = b.software_renderer().pixels();
        return std::string(from, from + static_cast<size_t>(b.software_renderer().width()) * static_cast<size_t>(b.software_renderer().height()) * 4u);
    };
    std::string was = picture(live);
    for (const char* js : {"r.setAttribute('width', 30)", "c.setAttribute('r', 15)", "c.style.fill = 'red'", "b.classList.add('on'); n.append(r.cloneNode())", "st.setAttribute('stop-color', 'blue')", "d.style.fontSize = '30px'", "d.style.letterSpacing = '5px'",
                           "d.className = 'v'", "d.style.setProperty('--c', 'red')", "a.classList.add('on')", "a.append(Object.assign(c.cloneNode(), {id: 'late'}))", "late.id = 'other'", "document.getElementById('r').remove()", "window.kept = b; b.remove()", "d.prepend(kept); c.setAttribute('cx', 30)", "g.id = 'h'",
                           "document.querySelector('style').append('rect { fill: aqua }')", "t.firstChild.textContent = 'A'"}) {
        std::string html, err;
        CHECK(live.js_engine().eval(std::string("{") + js + "} '<!DOCTYPE html>' + document.documentElement.outerHTML", &html, &err));
        const std::string now = picture(live);
        fresh.load_html(html, Url::parse("https://svg.test/"));
        const bool same = now == picture(fresh);
        if (!same || now == was) std::fprintf(stderr, "  %s after: %s %s\n", same ? "as before" : "other picture", js, err.c_str());
        CHECK(same && now != was);
        was = now;
    }
}

// A picture far below waits until it is shown; another layout has the same one wait, as long as it does not change
void test_waiting_pictures() {
    Browser b(300, 200, true);
    b.load_html("<!DOCTYPE html><p id=x>x</p><div style='height:3000px'></div><svg id=s width=50 height=50><rect id=r width=40 height=40 /></svg>", Url::parse("https://svg.test/"));
    const auto after = [&](const char* js) {
        std::string out, err;
        CHECK(b.js_engine().eval(js, &out, &err));
        b.update();
        const LayoutBox* const box = b.layout_root()->find_box(b.document()->get_element_by_id("s"));
        return box ? box->image : nullptr;
    };
    const auto was = after("0");
    CHECK(was && was->has_deferred_svg);
    CHECK(after("x.style.height = '90px'") == was && after("document.body.style.width = '200px'") == was);
    const auto now = after("r.setAttribute('width', 10)");
    CHECK(now && now != was && now->has_deferred_svg);
}

} // namespace

void run_svg_dom_tests() {
    test_waiting_pictures();
    test_pictures_after_changes();
    test_variables_from_outside();
    test_style_of_the_outer_svg();
    test_geometry();
    test_remote_images();
    test_files_with_a_doctype();
    test_foreign_objects();
}
