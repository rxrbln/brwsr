// Interfaces compared with Chromium 140: each page writes lines, and these are its answers, except for what is named as different
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"

#include <cstdio>
#include <sstream>
#include <string>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_interface_tests();

using namespace brwsr;

namespace {

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

// Different: scripts see their changes at once (attributes, mutation records, xlink:href), lists keep the objects that they are given (SVG 2, 4.6.10),
// consolidate() writes the one matrix, numbers have no exponent; values that come from the size of the window or from rounding
constexpr const char* k_svg = R"_(<!doctype html><meta charset=utf-8><body style="font-size:20px"><svg id=s width="100" height="50%" viewBox="1 2 30 40"><g id=g transform="translate(3,4) rotate(30)"><rect id=r x="1" y="2" width="10%" height="4em"/><polyline id=p points="1,2 3,4"/><circle id=c cx=5 cy=6 r="10%" /><text id=tx x="1 2cm" rotate="1 2.5">ab</text><linearGradient id=lg x1="0" /><radialGradient id=rg /><mask id=m /><use id=u xlink:href="#r" x=3 /><marker id=mk orient="45" /><clipPath id=cp /><pattern id=pt /><stop id=st offset="40%" /><textPath id=tp /><a id=a href=x /><symbol id=sy /><path id=pa pathLength=7 /><filter id=fi /></g></svg><svg id=n></svg><script>var lines = [], said = l => lines.push(...String(l).split('\n'))</script>
<script>var o=[]; const $=i=>document.getElementById(i), N='http://www.w3.org/2000/svg', E=n=>document.createElementNS(N,n), t=(n,f)=>{let r; try{r=f()}catch(e){r='!'+e.name} o.push(n+'='+r)};
const L=l=>[l.unitType,l.value,l.valueInSpecifiedUnits,l.valueAsString].join(' '), T=x=>[x.type,x.angle,x.matrix.a,x.matrix.b,x.matrix.c,x.matrix.d,x.matrix.e,x.matrix.f].map(v=>+(+v).toFixed(3)).join(' ');
t('L1',()=>[L($('r').x.baseVal),L($('r').width.baseVal),L($('r').height.baseVal),L($('r').rx.baseVal),L($('c').r.baseVal)].join('|'));
t('Ldef',()=>[L($('n').width.baseVal),L($('n').height.baseVal),L($('lg').x2.baseVal),L($('rg').cx.baseVal),L($('rg').fx.baseVal),L($('rg').fr.baseVal),L($('m').x.baseVal),L($('m').width.baseVal),L($('mk').markerWidth.baseVal),L($('fi').height.baseVal),L($('tp').startOffset.baseVal),$('tx').textLength.baseVal.value===$('tx').getComputedTextLength()].join('|'));
t('detached',()=>{const e=E('rect');e.setAttribute('width','50%');e.setAttribute('height','2em');e.setAttribute('x','1in');return [()=>L(e.width.baseVal),()=>L(e.height.baseVal),()=>L(e.x.baseVal),()=>L(e.y.baseVal)].map(f=>{try{return f()}catch(x){return x.name}}).join('|')});
t('bad',()=>{const e=E('rect');$('s').append(e);const r=[];for(const v of ['abc','','12 px','1e2','5PX','-3','+.5','1.','2rem','3vw','0.1']){e.setAttribute('width',v);r.push(v+':'+L(e.width.baseVal))}e.remove();return r.join('|')});
t('same',()=>[$('r').x===$('r').x,$('r').x.baseVal===$('r').x.baseVal,$('r').x.baseVal===$('r').x.animVal,$('g').transform.baseVal.getItem(0)===$('g').transform.baseVal[0]]);
t('Lset',()=>{const e=E('rect'),l=e.width.baseVal,r=[];l.value=5;r.push(e.getAttribute('width'));l.valueAsString='2cm';r.push(e.getAttribute('width'));l.value=96;r.push(e.getAttribute('width'));l.valueInSpecifiedUnits=3;r.push(e.getAttribute('width'));l.newValueSpecifiedUnits(5,7);r.push(e.getAttribute('width'));l.convertToSpecifiedUnits(8);r.push(e.getAttribute('width'));l.newValueSpecifiedUnits(1,1/3);r.push(e.getAttribute('width'));l.newValueSpecifiedUnits(1,1234567.891);r.push(e.getAttribute('width'));return r});
t('Lerr',()=>{const l=E('rect').width.baseVal;return [()=>l.valueAsString='x',()=>l.newValueSpecifiedUnits(0,1),()=>l.newValueSpecifiedUnits(11,1),()=>l.value='x',()=>l.value=NaN,()=>{E('rect').width.animVal.value=1},()=>l.convertToSpecifiedUnits(0),()=>new SVGLength(),()=>{E('rect').width=5},()=>SVGRectElement.prototype.x].map(f=>{try{f();return 'ok'}catch(e){return e.name}}).join('|')});
t('T1',()=>Array.from($('g').transform.baseVal,T).join('|'));
t('Tparse',()=>{const e=E('g'),r=[];for(const v of ['matrix(1 2 3 4 5 6)','translate(5)','scale(2)','scale(2,3)','rotate(90 1 2)','skewX(45)skewY(45)','translate(1,2),scale(3)','translate(1 2) foo(3)','rotate(10deg)','translate(1px,2px)','translate(1,2','scale(1,2,3)','']){e.setAttribute('transform',v);r.push(v+':'+Array.from(e.transform.baseVal,T).join('/'))}return r.join('|')});
t('Tset',()=>{const e=E('g'),s=$('s'),l=e.transform.baseVal,r=[],A=()=>r.push(e.getAttribute('transform'));const x=s.createSVGTransform();r.push(T(x));l.appendItem(x);A();x.setTranslate(1,2);A();x.setScale(2,3);A();x.setRotate(30,0,0);A();x.setRotate(30,1,2);A();x.setSkewX(10);A();x.setSkewY(10);A();x.matrix.e=7;A();r.push(x.type);const y=l.createSVGTransformFromMatrix(s.createSVGMatrix().translate(3,4));r.push(T(y));l.appendItem(y);A();l.insertItemBefore(s.createSVGTransform(),0);A();r.push(l.numberOfItems,l.length);l.removeItem(0);A();const c=l.consolidate();A();r.push(l.length,T(c),l.getItem(0)===c);l.clear();A();r.push(l.consolidate());return r.join('|')});
t('Tmove',()=>{const a=E('g'),b=E('g');a.setAttribute('transform','scale(2)');const x=a.transform.baseVal.getItem(0),y=b.transform.baseVal.appendItem(x);return [x===y,a.getAttribute('transform'),b.getAttribute('transform')]});
t('Tstale',()=>{const a=E('g');a.setAttribute('transform','scale(2)');const x=a.transform.baseVal.getItem(0);a.setAttribute('transform','scale(3)');x.setScale(9,9);return [a.getAttribute('transform'),a.transform.baseVal.getItem(0)===x,T(x)]});
t('Terr',()=>{const l=E('g').transform.baseVal;return [()=>l.getItem(0),()=>l.appendItem({}),()=>l.appendItem(null),()=>l.removeItem(1),()=>l.appendItem(),()=>$('s').createSVGTransform().setTranslate(1),()=>$('g').transform.animVal.clear(),()=>$('g').transform.animVal.getItem(0).setScale(1,1),()=>l.replaceItem($('s').createSVGTransform(),0)].map(f=>{try{return 'ok '+f()}catch(e){return e.name}}).join('|')});
t('P',()=>{const p=$('p'),l=p.points,r=[];l[0].x=9;r.push(p.getAttribute('points'));const q=$('s').createSVGPoint();q.x=5;q.y=6.5;r.push(l.appendItem(q)===q);q.y=7;r.push(p.getAttribute('points'),l.numberOfItems,p.points===l,p.animatedPoints.length);l.removeItem(0);r.push(p.getAttribute('points'));l[0]=q;r.push(p.getAttribute('points'),Object.keys(l),0 in l,5 in l,l[9]);p.setAttribute('points','1 2 3');r.push(l.length);p.setAttribute('points','1,2,3,4 a');r.push(l.length);return r.join('|')});
t('Perr',()=>{const l=$('p').points;return [()=>l.appendItem(new DOMPoint(1,2)).x,()=>l.appendItem({x:1,y:2}).x].map(f=>{try{return 'ok '+f()}catch(e){return e.name}}).join('|')});
t('LL',()=>{const x=$('tx').x.baseVal,r=[Array.from(x,L).join('/')];x.getItem(0).value=5;r.push($('tx').getAttribute('x'));const l=$('s').createSVGLength();l.valueAsString='4px';x.appendItem(l);r.push($('tx').getAttribute('x'));r.push($('tx').rotate.baseVal.length,$('tx').rotate.baseVal.getItem(1).value,$('tx').y.baseVal.length);const n=$('s').createSVGNumber();n.value=3.25;$('tx').rotate.baseVal.initialize(n);r.push($('tx').getAttribute('rotate'));return r.join('|')});
t('V',()=>{const v=$('s').viewBox.baseVal,r=[[v.x,v.y,v.width,v.height]];v.x=5;v.width=31.5;r.push($('s').getAttribute('viewBox'));const w=$('n').viewBox.baseVal;r.push(w&&[w.x,w.y,w.width,w.height]);w.width=3;r.push($('n').getAttribute('viewBox'));$('n').removeAttribute('viewBox');$('s').setAttribute('viewBox','1 2 30 40');return r.join('|')});
t('PA',()=>{const e=E('svg'),p=e.preserveAspectRatio.baseVal,r=[[p.align,p.meetOrSlice]];for(const v of ['none','xMinYMax slice','xMidYMid meet','foo','xMaxYMid']){e.setAttribute('preserveAspectRatio',v);r.push([p.align,p.meetOrSlice])}p.align=2;r.push(e.getAttribute('preserveAspectRatio'));p.meetOrSlice=2;r.push(e.getAttribute('preserveAspectRatio'));try{p.align=0}catch(x){r.push(x.name)}try{p.meetOrSlice=3}catch(x){r.push(x.name)}return r.join('|')});
t('E',()=>{const r=[$('lg').gradientUnits.baseVal,$('lg').spreadMethod.baseVal,$('m').maskUnits.baseVal,$('m').maskContentUnits.baseVal,$('cp').clipPathUnits.baseVal,$('pt').patternUnits.baseVal,$('pt').patternContentUnits.baseVal,$('mk').markerUnits.baseVal,$('tx').lengthAdjust.baseVal,$('tp').method.baseVal,$('tp').spacing.baseVal,$('fi').filterUnits.baseVal,$('fi').primitiveUnits.baseVal,$('mk').orientType.baseVal];$('lg').gradientUnits.baseVal=1;r.push($('lg').getAttribute('gradientUnits'));for(const v of [0,3])try{$('lg').gradientUnits.baseVal=v}catch(x){r.push(x.name)}$('lg').setAttribute('spreadMethod','x');r.push($('lg').spreadMethod.baseVal);return r.join('|')});
t('N',()=>{const r=[$('st').offset.baseVal,$('pa').pathLength.baseVal];$('st').offset.baseVal=0.3;r.push($('st').getAttribute('offset'),$('st').offset.baseVal,$('st').offset.animVal);return r.join('|')});
t('mk',()=>{const m=$('mk'),a=m.orientAngle.baseVal,r=[a.value,a.unitType,a.valueAsString];m.setOrientToAuto();r.push(m.getAttribute('orient'),m.orientType.baseVal);const b=$('s').createSVGAngle();b.valueAsString='1rad';r.push(b.value,b.unitType,b.valueInSpecifiedUnits);m.setOrientToAngle(b);r.push(m.getAttribute('orient'));b.convertToSpecifiedUnits(2);r.push(b.valueAsString);return r.join('|')});
t('href',()=>{const u=$('u'),h=u.href,r=[h.baseVal,h.animVal,u.href===h];h.baseVal='#q';r.push(u.getAttribute('href'),u.getAttribute('xlink:href'));u.setAttribute('href','#z');r.push(h.baseVal);h.baseVal='#y';r.push(u.getAttribute('href'),u.getAttribute('xlink:href'),$('a').href.baseVal,String($('a').href));return r.join('|')});
t('class',()=>{const r=$('r'),c=r.className,q=[c===r.className,c.baseVal];c.baseVal='k l';q.push(r.getAttribute('class'),r.classList.length,c.animVal);r.className='zz';q.push(r.getAttribute('class'));return q.join('|')});
t('SL',()=>{const l=$('g').requiredExtensions,r=[l.numberOfItems];l.appendItem('a');l.appendItem('b');r.push($('g').getAttribute('requiredExtensions'));$('g').systemLanguage.appendItem('en');$('g').systemLanguage.appendItem('de');r.push($('g').getAttribute('systemLanguage'),$('g').systemLanguage[1]);$('g').removeAttribute('requiredExtensions');$('g').removeAttribute('systemLanguage');return r.join('|')});
t('svg',()=>{const s=$('s');return [s.currentScale,s.currentTranslate.x,s.suspendRedraw(1),s.unsuspendRedraw(1),s.forceRedraw(),L(s.createSVGLength()),s.createSVGNumber().value,s.createSVGAngle().unitType,s.createSVGRect() instanceof SVGRect,s.createSVGMatrix() instanceof SVGMatrix,String(s.viewBox),s.viewBox.baseVal instanceof SVGRect,s.createSVGPoint() instanceof SVGPoint].join('|')});
t('tags',()=>['a','marker','pattern','switch','title','desc','metadata','script','clipPath','defs','foo'].map(n=>E(n).constructor.name));
t('const',()=>[SVGLength.SVG_LENGTHTYPE_EMS,SVGTransform.SVG_TRANSFORM_ROTATE,SVGAngle.SVG_ANGLETYPE_GRAD,SVGPreserveAspectRatio.SVG_PRESERVEASPECTRATIO_XMIDYMID,SVGUnitTypes.SVG_UNIT_TYPE_OBJECTBOUNDINGBOX,SVGMarkerElement.SVG_MARKER_ORIENT_ANGLE,SVGGradientElement.SVG_SPREADMETHOD_REPEAT,SVGTextPathElement.TEXTPATH_SPACINGTYPE_EXACT]);
t('focus',()=>{const r=$('r');r.setAttribute('tabindex','0');r.focus();const q=[document.activeElement===r,r.tabIndex,$('c').tabIndex];r.blur();q.push(document.activeElement===r);return q});
t('mr',()=>{const m=new MutationObserver(()=>{});m.observe($('r'),{attributes:true});$('r').x.baseVal.value=1;$('r').y.baseVal.value=8;return m.takeRecords().map(x=>x.attributeName)});
t('matrix',()=>{const m=$('s').createSVGMatrix();m.a=2;const q=m.translate(1,2).rotate(90).scaleNonUniform(2,3).flipX().inverse();return [q.a,q.b,q.c,q.d,q.e,q.f].map(v=>Math.round(v*1000)/1000+0)});
said(o.join('\n'))</script>)_";
constexpr const char* k_svg_lines = R"_(L1=1 1 1 1|2 3 10 10%|3 80 4 4em|1 0 0 0|2 3.535533905029297 10 10%
Ldef=2 300 100 100%|2 150 100 100%|2 30 100 100%|2 15 50 50%|2 15 50 50%|2 0 0 0%|2 -3 -10 -10%|2 36 120 120%|1 3 3 3|2 48 120 120%|1 0 0 0|true
detached=NotSupportedError|NotSupportedError|8 96 1 1in|1 0 0 0
bad=abc:1 0 0 0|:1 0 0 0|12 px:1 0 0 0|1e2:1 100 100 100|5PX:5 5 5 5px|-3:1 -3 -3 -3|+.5:1 0.5 0.5 0.5|1.:1 0 0 0|2rem:0 32 2 2rem|3vw:0 24 3 3vw|0.1:1 0.10000000149011612 0.10000000149011612 0.1
same=true,true,false,true
Lset=5,2cm,2.54cm,3cm,7px,0.0729167in,0.333333,1234570
Lerr=SyntaxError|NotSupportedError|NotSupportedError|TypeError|TypeError|NoModificationAllowedError|NotSupportedError|TypeError|ok|TypeError
T1=2 0 1 0 0 1 3 4|4 30 0.866 0.5 -0.5 0.866 0 0
Tparse=matrix(1 2 3 4 5 6):1 0 1 2 3 4 5 6|translate(5):2 0 1 0 0 1 5 0|scale(2):3 0 2 0 0 2 0 0|scale(2,3):3 0 2 0 0 3 0 0|rotate(90 1 2):4 90 0 1 -1 0 3 1|skewX(45)skewY(45):5 45 1 0 1 1 0 0/6 45 1 1 0 1 0 0|translate(1,2),scale(3):2 0 1 0 0 1 1 2/3 0 3 0 0 3 0 0|translate(1 2) foo(3):|rotate(10deg):|translate(1px,2px):|translate(1,2:|scale(1,2,3):|:
Tset=1 0 1 0 0 1 0 0|matrix(1 0 0 1 0 0)|translate(1 2)|scale(2 3)|rotate(30)|rotate(30 1 2)|skewX(10)|skewY(10)|matrix(1 0.176327 0 1 7 0)|1|1 0 1 0 0 1 3 4|matrix(1 0.176327 0 1 7 0) matrix(1 0 0 1 3 4)|matrix(1 0 0 1 0 0) matrix(1 0.176327 0 1 7 0) matrix(1 0 0 1 3 4)|3|3|matrix(1 0.176327 0 1 7 0) matrix(1 0 0 1 3 4)|matrix(1 0.176327 0 1 10 4.52898)|1|1 0 1 0.176 0 1 10 4.529|true||
Tmove=false,scale(2),scale(2 2)
Tstale=scale(3),false,3 0 9 0 0 9 0 0
Terr=IndexSizeError|TypeError|TypeError|IndexSizeError|TypeError|TypeError|NoModificationAllowedError|NoModificationAllowedError|IndexSizeError
P=9 2 3 4|true|9 2 3 4 5 7|3|true|3|3 4 5 7|5 7 5 7|0,1|true|false||1|2
Perr=TypeError|TypeError
LL=1 1 1 1/6 75.5905532836914 2 2cm|5 2cm|5 2cm 4px|2|2.5|0|3.25
V=1,2,30,40|5 2 31.5 40|0,0,0,0|0 0 3 0
PA=6,1|1,1|8,2|6,1|6,1|7,1|xMinYMin meet|xMinYMin slice|NotSupportedError|NotSupportedError
E=2|1|2|1|1|2|1|2|1|1|2|2|1|2|userSpaceOnUse|TypeError|TypeError|1
N=0.4000000059604645|7|0.3|0.30000001192092896|0.30000001192092896
mk=45|1|45|auto|1|57.295780181884766|3|1|1rad|57.2958deg
href=#r|#r|true||#q|#z|#y|#q|x|[object SVGAnimatedString]
class=true||k l|2|k l|k l
SL=0|a b|en,de|de
svg=1|0|1|||1 0 0 0|0|1|true|true|[object SVGAnimatedRect]|true|true
tags=SVGAElement,SVGMarkerElement,SVGPatternElement,SVGSwitchElement,SVGTitleElement,SVGDescElement,SVGMetadataElement,SVGScriptElement,SVGClipPathElement,SVGDefsElement,SVGElement
const=3,4,4,6,2,2,3,2
focus=true,0,-1,false
mr=x,y
matrix=0,-0.167,-0.5,0,1,0.333
)_";

void compare_lines(const char* name, const char* page, const std::string& want) {
    Browser b(800, 600, true);
    b.load_html(page, Url::parse("https://interfaces.test/"));
    std::string got;
    for (int i = 0; i < 100 && got.size() < want.size(); ++i) {
        b.tick_frame(true, 0.016f);
        b.update();
        b.js_engine().eval("lines.join('\\n') + '\\n'", &got);
    }
    std::istringstream l(got), r(want);
    std::string a, w;
    while (std::getline(r, w)) {
        a.clear();
        std::getline(l, a);
        if (a != w) std::fprintf(stderr, "  %s\n  got:  %s\n  want: %s\n", name, a.c_str(), w.c_str());
        CHECK(a == w);
    }
}

} // namespace

void run_interface_tests() {
    compare_lines("svg", k_svg, k_svg_lines); // Objects of SVG 2, 4.5, for attributes
}
